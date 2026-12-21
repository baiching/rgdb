# Storage test support (fault injection / crash / corruption harness)

New test-only infrastructure. No production code or CMake files are modified
by these files.

## Files

| File | Purpose |
|---|---|
| `fault_vfs.h/.c` | In-memory persistent-file `os_vfs` mock (`FaultVfs` + `FaultStore`). Full current `os_vfs` vtable: open/remove/rename/access/full_pathname/path_info/mkdir/rmdir/sync_dir/sync_parent_dir/randomness/sleep/current_time_ms and file close/read/write/truncate/sync/file_size/file_info/lock/unlock/preallocate. |
| `corruption.h/.c` | Deterministic bit flips, fills, u32/u64 field patches, truncation, file removal/copy on a `FaultStore`; WAL v2 record scanner and header/payload/checksum/trailer/LSN/count/page-size/page-id corruptions. |
| `ref_model.h/.c` | Ordered `int64_t -> uint64_t` reference map used to compare recovered database contents. |
| `crash_harness.h/.c` | B+tree crash harness: run workload through storage APIs, capture persisted store bytes, abandon tree/VFS without close, reopen from a fresh VFS, verify against `RefModel`. |
| `../storage/test_harness.c` | Self-tests for all of the above. **PASS now.** |
| `../storage/test_reliability_regressions.c` | Regression tests asserting desired durability/recovery semantics. **Separate executable**; may fail before fixes and turns green afterwards. |

## Harness API overview

### Fault VFS (`fault_vfs.h`)

- `FaultStore`: named files holding persisted bytes. Every mock write/truncate
  updates the store synchronously. `fault_store_clone` / `fault_vfs_snapshot`
  produce a byte-exact "power cut" image; `fault_vfs_init_from_store` builds a
  fresh VFS over a clone, simulating process restart with no carried pager/WAL
  memory.
- Store helpers: `fault_store_exists`, `fault_store_file_size`,
  `fault_store_reserved_size` (max of explicit reservation and logical size),
  `fault_store_reserve_file` (reserves capacity without changing logical size),
  `fault_store_read_file`, `fault_store_write_file`, `fault_store_read_at`,
  `fault_store_patch`, `fault_store_truncate_file`, `fault_store_remove_file`,
  `fault_store_list`. Snapshots/clones preserve reservations.
- Counters: `fault_vfs_op_calls(v, op)` and `fault_vfs_op_success(v, op)` for
  `FAULT_OP_OPEN/READ/WRITE/TRUNCATE/SYNC/LOCK/UNLOCK/REMOVE/DIRSYNC/RENAME/
  SYNC_PARENT_DIR/PREALLOCATE`. `fault_vfs_open_files(v)` reports currently
  open mock handles (successful opens minus non-idempotent closes) for
  resource-leak assertions.
- Operation log: `fault_vfs_log_count`, `fault_vfs_log_at`,
  `fault_vfs_log_has(v, op, path, offset, size, result)`,
  `fault_vfs_clear_log`, `fault_vfs_dump_log`. Every fault-injectable storage
  operation (`OPEN/READ/WRITE/TRUNCATE/SYNC/LOCK/UNLOCK/REMOVE/DIRSYNC/RENAME/
  SYNC_PARENT_DIR/PREALLOCATE`) is logged with op, call number, path, offset,
  size, flags, fault mode and result. `RENAME` entries also store destination
  path in `FaultOpLogEntry.path2`. Non-faultable metadata/utility methods
  (`close`, `file_size`, `file_info`, `full_pathname`, `access`, `path_info`,
  `mkdir`, `rmdir`, `randomness`, `sleep`, `current_time_ms`) are intentionally
  not logged.
  - `remove(path, sync_dir=1)` emits a `REMOVE` entry followed by a parent-dir
    `DIRSYNC` entry (which can fail via a scheduled `FAULT_OP_DIRSYNC` rule).
  - `rename(old, new, OS_RENAME_SYNC_DIR)` emits the `RENAME` entry followed by
    `DIRSYNC` entries for the affected parent dirs, deduplicated when identical
    (mirrors real backend order; a failed parent sync is returned after the
    move).
  - `sync_parent_dir(path)` validates root/NULL/empty (`OS_INVAL`), missing or
    non-directory parent (`OS_NOTFOUND`/`OS_NOTDIR`), and accepts a missing
    target with an existing parent; it emits `FAULT_OP_SYNC_PARENT_DIR`.
  - `preallocate(f, size)` reserves capacity without changing logical size
    (`size <= current size` is a no-op `OS_OK`); readonly handle returns
    `OS_READONLY`; NULL/negative/closed follow `OS_INVAL`/`OS_ERROR`. Faults do
    not change size, data, or reserved capacity.
- Fault decisions:
  - `FAULT_MODE_ERROR`, `FAULT_MODE_ENOSPC`, `FAULT_MODE_SHORT` (short read/write
    returning fewer bytes), `FAULT_MODE_ZERO` (zero-progress read/write),
    `FAULT_MODE_TORN_PREFIX` (writes only a prefix, reports full amount),
    `FAULT_MODE_TORN_SUFFIX` (writes valid prefix, corrupts suffix, reports
    full amount).
  - Supported modes per op: `WRITE` supports all modes; `READ` supports
    `ERROR/ENOSPC/SHORT/ZERO`; `OPEN/TRUNCATE/SYNC/LOCK/UNLOCK/REMOVE/DIRSYNC/
    RENAME/SYNC_PARENT_DIR/PREALLOCATE` support only `ERROR/ENOSPC` (`NONE`
    always accepted). Unsupported modes are rejected by `fault_vfs_add_rule`
    with `OS_INVAL`; a hook returning an unsupported mode for those ops causes
    a hard `OS_IOERR` with no mutation.
  - Scheduled rules: `fault_vfs_add_rule(vfs, op, path_or_null, call_no,
    persistent, mode, err, param, crash)` where `call_no` is the 1-based
    attempt number for that op; optional exact-path filter. For `RENAME`, the
    path filter matches either old source path or new destination path.
  - Convenience: `fault_vfs_fail_after(vfs, op, n_success, err)` fails once
    `n_success` *successful* operations have occurred since arming (failed
    attempts do not consume the allowance), `fault_vfs_fail_once`,
    `fault_vfs_fail_once_path`, `fault_vfs_torn_write_once`,
    `fault_vfs_crash_at`, `fault_vfs_crash_at_path`, `fault_vfs_set_hook`,
    `fault_vfs_clear_faults`, `fault_vfs_crashed`.
  - Hook: `void hook(FaultVfs*, FaultOp, const char* path, int64_t offset,
    int64_t size, uint64_t call_no, void* ctx, FaultDecision* out)` allows
    arbitrary per-call decisions (e.g. fail only DB writes after WAL sync).
    Set `out->crash = 1` to mark a crash point; it is normalised to a hard
    `OS_IOERR` error before the operation executes even if `out->mode` stays
    `FAULT_MODE_NONE`.

### Corruption (`corruption.h`)

`corruption_flip_bit`, `corruption_flip_bits` (deterministic seed),
`corruption_xor_const`, `corruption_fill`, `corruption_zero`,
`corruption_patch_u32/u64`, `corruption_truncate`, `corruption_remove`,
`corruption_copy_file`.

WAL helpers follow the public v2 record layout in
`src/include/storage/wal.h` (48-byte explicit LE header, payload of
`u64 page_id + page_size bytes`, 8-byte CRC32C + trailer):
`corruption_scan_wal_records`, `corruption_wal_corrupt_header`,
`corruption_wal_corrupt_payload`, `corruption_wal_corrupt_checksum`,
`corruption_wal_corrupt_trailer`, `corruption_wal_set_lsn`,
`corruption_wal_set_count`, `corruption_wal_set_page_size`,
`corruption_wal_set_page_id`.

### Crash harness (`crash_harness.h`)

Typical flow:

```c
CrashHarness h;
FaultStore snap;
crash_harness_create(&h, "tag", 512, 3);   /* creates BTree + FaultVfs */
crash_harness_run_puts(&h, 0, 50);         /* updates h.model on OS_OK */
fault_vfs_set_hook(&h.vfs, my_crash_hook, &ctx); /* arm a crash point */
crash_harness_put(&h, 51, 1234);           /* stop when crashed/error */
crash_harness_capture(&h, &snap);          /* clone persisted bytes */
/* optional: apply corruption_* to snap */
crash_harness_abandon(&h);                 /* lose tree/cache memory */
crash_harness_restart(&h, &snap);          /* fresh VFS + btree_open recovery */
int bad = crash_harness_verify(&h, &h.model, "label");
crash_harness_close(&h);
```

## Running the tests without CMake edits (Windows, clang-cl)

Run from the repository root:

```powershell
$tmp = "C:\Users\bachm\AppData\Local\Temp\opencode\rgdb_w3"
New-Item -ItemType Directory -Force -Path $tmp | Out-Null

# Harness self-tests (must PASS)
clang-cl /nologo /std:c11 /W4 /D_CRT_SECURE_NO_WARNINGS `
  /I src/include /I test/support /Fo"$tmp\\" /Fe"$tmp\test_harness.exe" `
  test/storage/test_harness.c `
  test/support/fault_vfs.c test/support/corruption.c `
  test/support/ref_model.c test/support/crash_harness.c `
  src/storage/format.c src/storage/clock_lru.c src/storage/mwal.c `
  src/storage/wal.c src/storage/pager.c src/storage/bptree_disk.c `
  src/os/os_default.c src/os/os_win.c bcrypt.lib
& "$tmp\test_harness.exe"

# Regression tests (desired semantics; separate executable)
clang-cl /nologo /std:c11 /W4 /D_CRT_SECURE_NO_WARNINGS `
  /I src/include /I test/support /Fo"$tmp\\" `
  /Fe"$tmp\test_reliability_regressions.exe" `
  test/storage/test_reliability_regressions.c `
  test/support/fault_vfs.c test/support/corruption.c `
  test/support/ref_model.c test/support/crash_harness.c `
  src/storage/format.c src/storage/clock_lru.c src/storage/mwal.c `
  src/storage/wal.c src/storage/pager.c src/storage/bptree_disk.c `
  src/os/os_default.c src/os/os_win.c bcrypt.lib
& "$tmp\test_reliability_regressions.exe"
```

## Suggested CMake registration (for Worker 1 / orchestrator; do NOT apply from test files)

Add under the existing `if(RGDB_BUILD_TESTS)` block in top-level `CMakeLists.txt`
(subject to each target using the same C11/W4/MSVC or clang-cl options as the
existing test targets):

```cmake
  add_library(rgdb_test_support STATIC
    test/support/fault_vfs.c
    test/support/corruption.c
    test/support/ref_model.c
    test/support/crash_harness.c)
  target_include_directories(rgdb_test_support PUBLIC
    "${CMAKE_SOURCE_DIR}/test/support")
  target_link_libraries(rgdb_test_support PUBLIC storage os rgdb_headers)
  set_target_properties(rgdb_test_support PROPERTIES
    C_STANDARD 11
    C_STANDARD_REQUIRED ON
    C_EXTENSIONS OFF)

  add_executable(test_harness test/storage/test_harness.c)
  target_link_libraries(test_harness PRIVATE rgdb_test_support storage os rgdb_headers)
  set_target_properties(test_harness PROPERTIES
    C_STANDARD 11
    C_STANDARD_REQUIRED ON
    C_EXTENSIONS OFF)

  add_executable(test_reliability_regressions
    test/storage/test_reliability_regressions.c)
  target_link_libraries(test_reliability_regressions
    PRIVATE rgdb_test_support storage os rgdb_headers)
  set_target_properties(test_reliability_regressions PROPERTIES
    C_STANDARD 11
    C_STANDARD_REQUIRED ON
    C_EXTENSIONS OFF)
```

Apply the same per-compiler flags used by `test_pager_btree` (MSVC `/W4
/std:c11` and `_CRT_SECURE_NO_WARNINGS`; clang-cl `-fno-ms-compatibility
-std=c11`; GCC/Clang `-Wall -Wextra -Wpedantic`) to `rgdb_test_support` and both
new executables.

## Regression tests covered

`test_reliability_regressions.c` asserts desired semantics for:

1. Middle-of-WAL corruption (`corruption_wal_corrupt_payload`) must not be
   silently truncated to the valid prefix (later committed record survives or
   open/replay reports corruption).
2. WAL ring wrap with no checkpoint must not silently lose acknowledged
   commits (either appends fail cleanly with WAL full before overwriting, or
   all acknowledged LSNs replay); oversize record (> 16 MiB ring) must be
   rejected or replayable without destroying existing records.
3. Post-durable `pager_txn_commit` cache-install failure must return an error,
   enter recovery-required state (next `pager_txn_begin` fails), and recover
   as committed from the durable WAL on reopen (SPEC 3.3 step 5 / 3.5).
4. Crash injected at every storage mutation during `pager_checkpoint` must
   reopen to the same committed meta/pages.
5. Failed partial replay (`pager_open` error) must leave the data file
   byte-for-byte unchanged.
6. A torn final WAL record (logical window ending mid-record) is ignored
   safely and appends work afterward.
7. Wave 2 Step 4 fatal/cleanup semantics (all using `FaultVfs`):
   - `wal_sync_to` with LSN beyond latest/pending returns `OS_INVAL` with no
     sync I/O, no durable/latest/size change, and pending preserved.
   - Torn final header LSN 3 raises high-water: reopening WAL rejects append
     LSN 3, accepts 4; pager `next_lsn` advances above the torn high-water and
     the next committed transaction uses LSN >= 4.
   - `wal_create` side-file remove failure returns the error, leaves no open
     handles, and preserves the old meta/log files byte-for-byte (reopenable).
   - `pager_close` data-flush failure returns the first error and closes all
     mock handles (`open_files == 0`); fatal close returns `WAL_ERR_FATAL` and
     releases handles.
   - An active transaction rejects read/modify/alloc/free with `WAL_ERR_FATAL`
     and `pager_txn_meta`/`pager_meta` return `NULL` after another transaction
     induces fatal state; `pager_txn_abort` succeeds; new transactions are
     refused; fatal `pager_close` returns `WAL_ERR_FATAL`.
   - Fault-injected WAL log fsync failure makes the WAL fatal (pending cleared,
     committed LSNs unchanged, attempted high-water retained); append/sync/
     replay/truncate all return `WAL_ERR_FATAL`; reopen plays only the durable
     committed record.
