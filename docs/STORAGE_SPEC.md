# rgdb Storage Engine Specification

Status: Step 1 contract for the storage-engine reliability program.
Normative words: **MUST**, **MUST NOT**, **SHOULD**, and **MAY** as in RFC 2119.

This document defines the on-disk and in-memory contracts of the storage layer
(`src/storage`, headers in `src/include/storage`) built on the `os_vfs` layer
(`src/include/os/os.h`). Crash tests and review checklists are written against
this document. Where the current implementation does not yet satisfy a clause,
the gap is listed in §11.

---

## 1. Scope and component boundaries

- `os/` provides the only I/O path: positional `read`/`write`, `truncate`,
  `sync` (`OS_SYNC_DATAONLY` / `OS_SYNC_FULL`), advisory byte-range locks,
  path operations, randomness, time, and sleep. Storage code **MUST NOT** call
  OS/CRT file APIs directly.
- `mwal` is the VFS-backed single-writer ring-log substrate:
  `<dir>/<prefix>.mwal.meta` plus `<dir>/<prefix>.mwal.log`.
- `wal` stores typed, self-contained full-page after-image transaction records
  on top of `mwal`.
- `clock_lru` is the page cache and data-file writeback layer.
- `pager` implements the database file, transactions, metadata/page
  allocation, checkpoints, and recovery. It owns the WAL and LRU handles.
- `bptree_disk` is the sole B-tree; it stores fixed-layout nodes in pager
  pages and performs every mutation inside one pager transaction.

Out of scope (see §10): MVCC, concurrent writers, SQL/catalog/record
integration, secondary indexes, online backup, replication, and multi-threaded
B-tree latching.

---

## 2. Files and on-disk layout

All multi-byte integers on disk are fixed-width little-endian (two's-complement
for signed values). No file format may depend on native struct layout, padding,
endianness, or unaligned casts. Readers and writers **MUST** encode/decode
fields explicitly.

### 2.1 Database file (`db_path`)

- A sequence of fixed-size pages of `page_size` bytes. `page_size` MUST be at
  least large enough for a superblock and the format's headers, and MUST be a
  power of two `>= 512` (the API rejects invalid sizes with `OS_INVAL`).
- **Reserved pages:** pages 0 and 1 are the two superblock slots (§2.2);
  page 2 is the fixed generic **object metadata page** (§2.2.1), which keeps
  B-tree-specific fields out of the generic pager superblock. The first
  allocatable data page ID is `RGDB_FIRST_DATA_PAGE_ID = 3`. Pages 0, 1, and 2
  are never returned by `pager_txn_alloc_page` and cannot be freed or modified
  through data-page transaction calls (page 0 may be read as a generic pager
  metadata snapshot).
- **Data pages:** page `id` begins at file offset `id * page_size`. Every data
  page (B-tree node page, free page, and object metadata page) begins with the
  48-byte **common page envelope** below. The envelope is a fixed offset table,
  not a C struct; fields are serialized explicitly little-endian with no
  implicit padding. A page whose magic, version, type, page-id check, checksum,
  or bounds check fails is corruption, never valid data.

**Common page envelope (48 bytes at page offset 0):**

| Offset | Size | Field | Meaning |
|---:|---:|---|---|
| 0 | 4 | `page_magic` | `0x45474150` ("PAGE" in little-endian bytes) |
| 4 | 2 | `format_version` | Page format version (1) |
| 6 | 2 | `page_type` | 1 = B-tree node, 2 = free page, 3 = object metadata |
| 8 | 4 | `flags` | Must be 0 in version 1 |
| 12 | 4 | `reserved0` | Must be 0 |
| 16 | 8 | `page_id` | Must equal the physical page ID `id` |
| 24 | 8 | `lsn` | Last modifying transaction LSN; 0 only for pages never modified by a transaction (including initial free pages). A transaction-freed page carries the freeing transaction's LSN. |
| 32 | 4 | `reserved1` | Must be 0 |
| 36 | 4 | `reserved2` | Must be 0 |
| 40 | 4 | `checksum` | CRC32C (Castagnoli) over the entire page with bytes `[40,44)` set to zero |
| 44 | 4 | `reserved3` | Must be 0 |

The checksum covers all `page_size` bytes, including unused tail bytes, with
the checksum field zeroed during computation. Readers **MUST** validate magic,
version, type, reserved-zero rules, `page_id == physical page id`, and checksum
before interpreting any payload.

- **Free page (`page_type = 2`):** after the 48-byte envelope, payload offset
  48 stores the next free page ID as a little-endian `u64` (0 = end of list);
  the rest of the page is zero. `free_head == 0` in the superblock means the
  free list is empty. A page ID is either allocated, on the free list, or
  reserved; allocation pops `free_head` before extending `next_page_id`.
- **B-tree node page (`page_type = 1`):** after the common envelope, a 32-byte
  node header starts at page offset 48, then the key/value or key/child arrays.
  All fields below are explicit little-endian fixed-width; arrays start at
  offset 80 and there is no implicit alignment padding.

**Node header (32 bytes at page offset 48):**

| Offset | Size | Field | Meaning |
|---:|---:|---|---|
| 48 | 4 | `node_magic` | `0x4E4F4445` ("NODE") |
| 52 | 2 | `node_type` | 1 = leaf, 2 = internal |
| 54 | 2 | `nkeys` | Key count, `<= max_keys` |
| 56 | 4 | `reserved32` | Must be 0 |
| 60 | 4 | `reserved32b` | Must be 0 |
| 64 | 8 | `next_page` | Leaf right sibling page ID (0 at end of chain) |
| 72 | 8 | `reserved64` | Must be 0 |

**Node payload (starts at page offset 80):**

- `max_keys + 1` little-endian `i64` keys (strictly increasing).
- Immediately after the keys, either `max_keys + 1` little-endian `u64` values
  (leaf) or `max_keys + 2` little-endian `u64` child page IDs (internal).
- `max_keys` is derived from `page_size` and stored in the object metadata
  page (§2.2.1); it MUST satisfy both leaf and internal size checks:
  - leaf: `80 + (max_keys + 1) * 16 <= page_size`
  - internal: `80 + (max_keys + 1) * 8 + (max_keys + 2) * 8 <= page_size`
  - and `max_keys >= 3`. For `page_size = 512` this yields `max_keys = 25`.
- Child page IDs and `next_page` must be 0 or a valid allocated page ID; no
  self/cycle/out-of-range references. Unused payload bytes are zero.

- **Extension / zero-fill semantics:** allocation initializes a complete
  zero-filled page image with a valid envelope in the transaction/WAL; the
  data file is extended only when a dirty page is written back (at offset
  `page_id * page_size`, extending/zero-filling any hole VFS semantics
  require). Reading a page beyond file EOF is an error, never an implicit
  zero-filled page. On open, the database file size MUST be a non-zero
  multiple of `page_size` and at least 3 pages (superblocks + object metadata);
  otherwise open fails with corruption.
- **Temporary baseline layout (pre-Step-5):** the old 32-byte native
  `NodeHeader` at page offset 0 with no common envelope/checksum is retired and
  MUST NOT be read as the versioned format above; the format version rejects it
  rather than reinterpreting its pages.
- File extension/truncation MUST happen at transaction commit through the
  pager; a crash may leave the file with trailing old pages, which recovery
  ignores.

### 2.2 Dual superblock (pages 0 and 1)

Each superblock is one full `page_size` page whose first 128 bytes are:

| Offset | Size | Field | Meaning |
|---:|---:|---|---|
| 0 | 8 | `magic` | `0x5247444250474D31` ("RGDBPGM1") |
| 8 | 4 | `version` | Format version (`RGDB_PAGER_VERSION`, currently 1) |
| 12 | 4 | `page_size` | Page size in bytes |
| 16 | 8 | `generation` | Strictly increasing superblock write counter |
| 24 | 8 | `checkpoint_lsn` | Last checkpointed LSN (0 if none/WAL truncated) |
| 32 | 8 | `next_lsn` | Next transaction LSN |
| 40 | 8 | `next_page_id` | Next never-used page ID |
| 48 | 8 | `free_head` | Head of free-page list (0 = empty) |
| 56 | 8 | `object_meta_page` | Fixed object metadata page ID (2) |
| 64 | 56 | `reserved` | Zero bytes |
| 120 | 4 | `checksum` | CRC32C over bytes `[0,120)` |
| 124 | 4 | `trailer` | `0x53424752` ("RGBS") |

Bytes `[128, page_size)` are zero. The generic pager superblock carries only
database/config/allocation/checkpoint metadata; B-tree fields live in the
separate object metadata page (§2.2.1). Rules:

- Every superblock write goes to the slot whose `generation` is not the
  current valid generation (alternating slots), after the new generation is
  computed as `max(valid generations) + 1`. The write MUST be completed with a
  full sync before it is considered durable.
- A slot is valid iff magic, version, page_size, trailer, and checksum match
  and the page is the expected size.
- On open, select the valid slot with the higher generation. If generations
  are equal, both slots MUST be byte-identical; if not, report corruption.
  If only one slot is valid, use it (the invalid slot is ignored and
  rewritten only by a subsequent checkpoint). If neither is valid, report
  corruption. Never silently choose defaults or truncate the database.
- A torn superblock write can damage only the slot being written; the other
  slot remains a valid previous committed checkpoint.

### 2.2.1 Object metadata page (fixed page ID 2)

The object metadata page uses the common 48-byte page envelope with
`page_type = 3` (object metadata) and page ID 2. Its object record starts at
offset 48:

| Offset | Size | Type | Field | Meaning |
|---:|---:|---|---|---|
| 48 | 4 | `u32` | `object_magic` | `0x4F424A4D` ("OBJM") |
| 52 | 2 | `u16` | `format_version` | 1 |
| 54 | 2 | `u16` | `object_type` | 1 = B-tree |
| 56 | 4 | `u32` | `payload_length` | 32 |
| 60 | 4 | `u32` | `reserved` | Must be 0 |
| 64 | 8 | `u64` | `root_page` | Root page ID (0 if none; otherwise >= 3) |
| 72 | 8 | `u64` | `height` | B-tree height |
| 80 | 8 | `u64` | `count` | Number of keys in the tree |
| 88 | 8 | `u64` | `max_keys` | Maximum keys per B-tree node |

The rest of the page is zero. The page envelope CRC32C covers the whole page.
Pager commits update this page through the transaction/WAL full-page image; the
page is never rewritten except as part of a committed transaction/checkpoint
writeback, and the pager stores/retrieves generic object metadata fields
without embedding them in the superblock. Single-tree databases use object
type 1; adding another object type requires a new object type/version.

### 2.3 WAL files

A logical WAL path `wal_path` maps to the underlying `mwal` files
`<wal_path>.mwal.meta` and `<wal_path>.mwal.log` in the same directory (or
`<dir>/mwal.meta` / `<dir>/mwal.log` when no prefix is given).

- **`*.mwal.meta`:** at least 1024 bytes: a fixed-width little-endian header
  followed by the optional user-metadata area. Header fields (canonical order:
  `magic`, `version`, `log_start_offset`, `log_end_offset`, `log_file_pos`,
  `log_file_size`, `cksm_base_offset`, `cksm_seed`, `cksm`, `cksm_meta`) are
  all 64-bit LE; `magic = 0x4D57414C4D455441` ("MWALMETA"), format version 2.
  `cksm_meta` is the checksum of the header with `cksm_meta` zeroed. A bad
  magic, unknown version, or checksum mismatch is corruption
  (`MWAL_ERR_CORRUPT_META` / `MWAL_ERR_UNSUPPORTED_VER`).
- **`*.mwal.log`:** a preallocated fixed-size ring (`max_file_size`, the
  storage wrapper uses 16 MiB). Logical byte offsets increase monotonically
  as data is appended; physical offset wraps modulo the ring size. The
  metadata file records the readable logical window `[log_start_offset,
  log_end_offset)` and the write head. The log MUST be `max_file_size` bytes;
  external truncation is detected as `MWAL_ERR_MISMATCH_LOG_SIZE`.
- **Checksums:** metadata and retained log data are checksummed. A checksum
  mismatch on open/replay is corruption (`MWAL_ERR_CORRUPT_LOG`), never a
  silent reset. The checksum algorithm must be CRC32C or an equivalent
  error-detecting checksum; changing it requires bumping the format version.
- **WAL full:** appending a record that would overwrite bytes that recovery
  still needs (records at or after the last durable/checkpointed boundary)
  MUST fail with a no-space/WAL-full error (`OS_NOSPC`) and MUST NOT advance
  offsets or corrupt existing records. A checkpoint is what reclaims space.
- **Temporary/rewrite:** `mwal` may use `<wal_path>.tmp`-style staging only if
  the staged file is fully written and synced before becoming authoritative;
  a leftover staging file is ignored/removed on open under the exclusive lock.

### 2.4 WAL record format (`wal`, format version 2)

Every transaction is one self-contained full-page after-image record appended
to the WAL. All fields are little-endian fixed width with explicit offsets;
the record is not a native C struct and has no implicit padding. Constants are
declared in `src/include/storage/wal.h`:
`WAL_FORMAT_VERSION = 2`, `WAL_RECORD_MAGIC = 0x57414C32` ("WAL2"),
`WAL_RECORD_TYPE_COMMIT = 1`, `WAL_TRAILER_MAGIC = 0x57414C45` ("WALE"),
`WAL_RECORD_HEADER_SIZE = 48`, `WAL_RECORD_TRAILER_SIZE = 8`.

**Record header (48 bytes):**

| Offset | Size | Type | Field | Meaning |
|---:|---:|---|---|---|
| 0 | 4 | `u32` | `magic` | Must equal `WAL_RECORD_MAGIC` (`0x57414C32`) |
| 4 | 2 | `u16` | `format_version` | Must equal `WAL_FORMAT_VERSION` (2) |
| 6 | 2 | `u16` | `record_type` | Must equal `WAL_RECORD_TYPE_COMMIT` (1) |
| 8 | 8 | `u64` | `transaction_id` | Must be non-zero; currently equal to `lsn` |
| 16 | 8 | `u64` | `lsn` | Must be non-zero; strictly increasing across records in the WAL |
| 24 | 4 | `u32` | `page_count` | Must be `>= 1` |
| 28 | 4 | `u32` | `page_size` | Must match the WAL/pager `page_size` |
| 32 | 8 | `u64` | `payload_length` | Must equal `page_count * (8 + page_size)` |
| 40 | 8 | `u64` | `record_length` | Must equal `48 + payload_length + 8` |

**Payload (`payload_length` bytes, starting at offset 48):** `page_count`
entries, each `u64 page_id` followed by `page_size` bytes of the complete
after-image of that page. Page IDs must be unique within the record, addressable
under the page-size geometry as non-negative `int64_t` VFS offsets
(`page_id <= floor(INT64_MAX / page_size)`, matching `wal_max_page_id()` in
`wal.c`), and `page_id = 0` is the pager metadata page. Ordering of entries
within a record is not significant.

**Trailer (8 bytes, at offset `record_length - 8`):**

- `u32 crc32c` at `record_length - 8`: CRC32C (Castagnoli, reflected
  polynomial `0x82F63B78`, initial `0xFFFFFFFF`, final XOR `0xFFFFFFFF`) over
  header bytes `[0,48)` plus payload bytes `[48, record_length - 8)` — i.e.
  every byte of the record before the trailer.
- `u32 trailer_magic` at `record_length - 4`: must equal `WAL_TRAILER_MAGIC`
  (`0x57414C45`).

**Validation and length checks:**

- `payload_length == page_count * (8 + page_size)` and
  `record_length == 48 + payload_length + 8`, with overflow-checked
  arithmetic; `record_length` must fit in the configured ring/WAL capacity and
  in memory (`SIZE_MAX`/`INT_MAX` where applicable).
- A record is valid only if every header field, the computed lengths, payload
  page IDs (unique/addressable), trailer magic, and CRC32C all validate. Magic,
  version, type, page size, count, payload/record length, trailer, or checksum
  mismatch is corruption (`WAL_ERR_CORRUPT`), not a silent skip. A final
  fragment is a **torn tail** only when either (a) fewer than 48 bytes remain
  (`avail < 48`, so a complete header cannot be read), or (b) all 48 header
  bytes are present and validate (magic/version/type, non-zero txn id/LSN,
  page size, page count, overflow/length consistency) and the validated
  header's declared `record_length > avail` (record payload/trailer extends
  past the logical WAL end). A final fragment with `avail >= 48` whose header
  fails validation (bad magic/version/type/LSN/length fields, etc.) is
  corruption even if the fragment is shorter than the `record_length` it
  declares; a complete-length final record with bad trailer/checksum/page IDs
  is also corruption, not a torn tail.
- Records are appended in strictly increasing LSN order; duplicate or
  decreasing LSNs are corruption on open/replay and rejected on append.
- Changing any header/trailer field layout, meaning, or checksum algorithm MUST
  bump `WAL_FORMAT_VERSION`; old versions are rejected as unsupported/corrupt
  rather than reinterpreted.

### 2.5 Lock file (`<db_path>.lock`)

- Created on demand (create-if-missing) and changed only by the `os_vfs`
  locking API. It is never deleted while a handle can open the database,
  because unlinking an in-use lock file creates a second inode and breaks
  exclusion.
- Byte ranges follow `os.h`: PENDING `0x40000000`, RESERVED `0x40000001`,
  SHARED region `0x40000002..2 GiB`. Storage acquires and releases locks only
  through `os_file::methods->lock`/`unlock`, never platform calls.

### 2.6 Temporary files

Any temporary file created by the storage layer MUST use a distinct path
(`<db_path>.tmp`, `<wal_path>.tmp`, or a similarly named test/rebuild file)
and MUST NOT be treated as committed state. Leftover temp files are ignored
or removed only after the exclusive lock is held. They are never read during
recovery as if they were the database or WAL.

---

## 3. Transaction lifecycle

The public API is `pager_create`, `pager_open`, `pager_close`,
`pager_checkpoint`, `pager_page_size`, `pager_meta`, `pager_read_page`,
`pager_txn_begin`, `pager_txn_meta`, `pager_txn_read_page`,
`pager_txn_modify_page`, `pager_txn_alloc_page`, `pager_txn_free_page`,
`pager_txn_commit`, and `pager_txn_abort`.

### 3.1 Handle creation / open and close

- `pager_create`: creates a fresh database, superblocks, and WAL. MUST fail
  (`OS_EXISTS`/`OS_CANTOPEN`) rather than overwrite an existing database.
- `pager_open`: validates superblocks, recovers WAL, then makes the handle
  usable. Any corruption encountered is returned as an error and the handle is
  not opened.
- Both acquire the exclusive lock (§7) for the lifetime of the `Pager`. On
  failure, all partially opened resources, including the lock, are released.
- `pager_close`: rejects/aborts the handle if in recovery-required state;
  otherwise syncs the WAL through the latest LSN, flushes and syncs dirty data
  pages, releases the lock, and frees resources. A checkpoint is **not**
  required for correctness: the WAL must retain everything not yet in the data
  file. `pager_close` returns an error if the final sync/flush fails; callers
  must not assume the database is cleanly closed on error.

### 3.2 Begin, read, modify, allocate, free

- `pager_txn_begin` snapshots the current committed `PagerMeta` into the
  transaction and returns a `PagerTxn`. Only one write transaction may be
  active per `Pager` at a time; a second `begin` while one is active MUST
  return `OS_BUSY`. (Read-only calls outside a transaction are allowed and
  read committed cache/data pages.)
- `pager_txn_meta(txn)` returns the transaction-private metadata and marks it
  dirty. Metadata changes (root, height, count, free list, next IDs/LSN) are
  visible only on commit.
- `pager_txn_read_page(txn, id, &data)` returns a transaction-private page
  image. It MUST NOT expose pages mutated by an uncommitted transaction to
  other readers; `PagerTxn` owns private copies of its touched pages.
- `pager_txn_modify_page(txn, id, &data)` marks the page dirty and returns its
  writable image. Reading/modifying a never-allocated page ID is an error;
  page 0/1 metadata is not addressable through data-page calls.
- `pager_txn_alloc_page(txn, &id, &data)` pops `free_head` if non-zero (reading
  the free-page link before zeroing), else checks out `next_page_id` and
  increments it. The returned page is zeroed and dirty. Exhaustion of the ID
  space returns `OS_NOMEM`/no-space. The allocation is private until commit.
- `pager_txn_free_page(txn, id)` rejects page 0 (and reserved superblock pages),
  zeroes the page, writes the old `free_head` into it, and pushes `id` onto
  the transaction's free list. Freeing an already-free or unallocated page is
  an error.
- A transaction that made no dirty page and no metadata change commits as a
  no-op (`OS_OK`) without writing a WAL record.

### 3.3 Commit — definition of a committed transaction

A transaction is **committed** iff its complete WAL record is durable on
stable storage (the WAL sync through its LSN succeeded) and `pager_txn_commit`
returned `OS_OK`. Data-file pages MAY still be dirty in the cache at that
point; durability comes from the WAL, and recovery/replay reconstructs those
pages after a crash.

Commit algorithm (normative order):

1. Validate the transaction. Precondition failures (invalid arguments,
   contention, allocation failure) return an error before any WAL append and
   leave no durable effect.
2. Assign `lsn = txn.meta.next_lsn` (never 0; increment for the next
   transaction), update metadata (`checkpoint_lsn` unchanged), serialize the
   metadata's superblock image and all dirty pages as full-page images into
   the WAL record format (§2.4). An LSN is consumed permanently once its append
   begins: it MUST never be reused, even if commit/sync later fails. `next_lsn`
   MUST always advance past every attempted/consumed LSN.
3. Append the record to the WAL. On append failure, return the error; the
   transaction is **not committed**. Because partial bytes may have reached
   the log and the attempted LSN is consumed, the pager MUST enter the
   recovery-required state (§3.5).
4. Sync the WAL durably (`OS_SYNC_FULL`/equivalent through `mwal_sync`; data
   plus WAL metadata). Only after this sync returns success is the transaction
   committed.
5. Install the committed images in the page cache marked dirty at `lsn`,
   publish the new in-memory metadata, and release the transaction. If the
   cache installation fails after step 4, the transaction is still committed;
   the pager MUST enter recovery-required state and return an error so the
   caller reopens and recovers rather than continuing with inconsistent state.

If step 4 fails (I/O error/no-space/anything), the transaction is **not**
committed from the API's point of view, but its record may be partially or
fully present on disk after a crash/reopen. The pager MUST enter
recovery-required state; it MUST NOT report success and MUST NOT allow further
transactions on that handle. On reopen, a complete valid record is replayed
(effectively committed) and an incomplete final record is ignored as a torn
tail without rewriting the WAL (§6).

### 3.4 Abort

`pager_txn_abort(txn)` discards all transaction-private page copies and
metadata changes without touching the WAL or data file. It is safe to call on
a transaction whose operation returned an error, and after a successful
no-op. It MUST NOT change the last committed state or roll back/allow reuse of
any LSN already attempted/consumed by the WAL. After abort, the pager remains
usable unless it is already in recovery-required state.

### 3.5 Fatal / recovery-required state

The pager enters a sticky **recovery-required** state when correctness of
in-memory state can no longer be guaranteed, including:

- WAL append error once any bytes may have been written, WAL sync error, or
  WAL metadata sync error;
- failure to flush/sync a dirty page during checkpoint or close;
- a writeback-gate violation (a page with `lsn > durable_lsn` attempted to
  reach the data file);
- corruption/checksum/invariant failure detected at open or during recovery;
- lock loss or any I/O error during recovery;
- cache installation failure after WAL durability (commit already durable).

In this state all operations except `pager_txn_abort` (on the active txn, if
any) and `pager_close`/`btree_close` MUST fail without modifying disk or
returning cached data as authoritative. Close in this state MUST NOT flush
unverified dirty pages as committed state; it releases resources as safely as
possible. The only supported way to continue is to close and reopen the
database, running recovery to a consistent committed state.

---

## 4. WAL append and sync-failure behavior

- **LSN high-water rule:** the WAL tracks the highest attempted/seen LSN
  (`highest_lsn_seen`). `wal_append_txn` MUST reject `lsn == 0` or
  `lsn <= highest_lsn_seen` with `OS_INVAL`. The high-water mark is updated
  as soon as an append begins writing/committing room for the record (before
  sync, and it is never cleared by `wal_truncate_empty`, abort, or error
  recovery). Attempted, pending, failed-sync, and torn-tail LSNs are therefore
  never reused. Clean pre-I/O refusals (`OS_BUSY` because a pending record
  exists, `WAL_ERR_FULL` before any bytes are written, `OS_INVAL`) leave the
  high-water unchanged, but the next accepted LSN must still be strictly
  greater than every LSN ever accepted/attempted.
- `wal_append_txn` buffers one record in the WAL substrate and returns only
  after `mwal_append` accepts it. At most one pending (not-yet-synced) record
  exists; a second append returns `OS_BUSY`. Once `mwal_append` is entered,
  the record's LSN is consumed even if the append fails after possibly
  writing bytes; the WAL becomes fatal (`WAL_ERR_FATAL`) and the pager enters
  recovery-required state.
- `wal_sync_to(lsn)` flushes the pending record and WAL metadata. Success
  advances `latest_lsn` and `durable_lsn` to the record's LSN and only then
  returns `OS_OK`. If sync fails, the pending record's LSN and logical tail
  space remain permanently consumed: the implementation MUST NOT roll back
  the LSN high-water or any bookkeeping/offset in a way that permits a later
  append on that handle to reuse the uncommitted record's LSN or logical byte
  space. The WAL is marked fatal, the pending state is cleared only so the
  handle refuses further appends, and it returns `WAL_ERR_FATAL`
  (`OS_IOERR`/`OS_NOSPC` may be reported at the layer that maps it); the pager
  transitions to recovery-required. The only supported continuation is close
  and reopen, where recovery scans the log; a torn tail is logically ignored
  but its recoverable attempted LSN (if the header bytes through the LSN field
  are present and parse as a record header) still advances the recovered
  high-water mark, and `next_lsn` is chosen strictly above it.
- **WAL writeback gate:** a dirty page with LSN `L` MUST NOT be written to the
  data file until `wal_durable_lsn() >= L`. If the gate returns `OS_BUSY`, the
  page stays dirty in cache and the write does not occur. A failed data-file
  write leaves the frame dirty and its data intact; a failed read leaves the
  frame invalid and not resident.
- **Crash outcomes:** a record that was fully appended and synced is replayed
  on recovery; a final record that was not fully written/synced is ignored as
  a torn tail. A crash during a data-page write cannot corrupt committed state
  because the WAL retains the full-page image; replay overwrites the torn page
  with the committed image.

---

## 5. Checksums, page validation, and versioning

- Fixed-width little-endian encoding everywhere; no `memcpy` of native structs
  to disk and no unaligned pointer casts. Readers construct values with
  explicit byte shifting/`memcpy` into properly aligned locals.
- Every WAL record, mwal metadata header, superblock, and data page carries a
  checksum (CRC32C or documented equivalent 32-bit error-detecting checksum)
  computed over the bytes preceding the checksum field (or the exact range
  documented for that format). Checksum mismatch is corruption, not a reason
  to zero-fill, truncate silently, or return data.
- Magic values and format versions are validated before interpreting fields.
  Unknown versions are an unsupported-format/corruption error. Any layout or
  checksum change MUST bump the relevant version and must not reinterpret old
  files as the new version.
- Bounds checks precede indexing/size arithmetic: page IDs, counts, lengths,
  `page_size`, `max_keys`, node key counts, and WAL record lengths are checked
  against the page/record geometry before use. Overflow calculations use
  checked arithmetic.

---

## 6. Recovery rules

Recovery runs during `pager_open` (and `btree_open`) under the exclusive lock
before any user operation is allowed. Recovery proceeds in two strictly
separated phases: **(A) read-only validation of everything, then (B) apply,
with no WAL mutation and no superblock writes**. Validation MUST complete
successfully over the entire retained WAL window before any page is applied,
and before any byte is written to the database, WAL, or superblock files.

### Phase A — read-only validation (no writes of any kind)

1. Validate/acquire the exclusive lock and open the database file read-only
   during validation. Validate both superblock slots; choose the
   highest-generation valid slot (§2.2). Both invalid or conflicting
   equal-generation slots => corruption error. Load metadata and validate
   `page_size`/`max_keys`/geometry and page-ID bounds.
2. Open the WAL read-only (`wal_open` must not create, truncate, reset, or
   rewrite WAL files or metadata). A missing WAL where one is required, corrupt
   WAL metadata header, wrong log size, or failed retained-log checksum is
   corruption; opening fails without modifying anything.
3. Read the entire retained WAL window and validate it end-to-end before any
   apply callback:
   - Every record header (magic, format version, record type), non-zero
     transaction ID, non-zero strictly increasing LSN, page count/page size,
     `payload_length` and `record_length` formulas, overflow bounds, payload
     page IDs (unique and addressable for the geometry; page 0 metadata page
     allowed), trailer magic, and CRC32C over header+payload must validate.
   - Validate page images that will be applied: at least metadata page images
     must decode as valid `PagerMeta` (magic, version, page size) and every
     target page ID must be within the configured page-ID address range.
   - **Torn tail:** only the final record may be incomplete: fewer than 48
     bytes remain for the header, or the remaining bytes are fewer than a
     valid header's declared `record_length` (record extends past the logical
     WAL end). That entire trailing record is treated as a torn tail and
     logically ignored (last committed state is the last complete valid
     record). Any header/magic/version/type/length/trailer/CRC/page-ID failure
     in a complete-length record, including the final record, is corruption,
     not a torn tail.
   - **Invalid interior record:** if a record fails validation anywhere other
     than a pure final incomplete tail (e.g. corrupt inside the window, bytes
     after a valid record do not form a valid header, non-record garbage
     before the valid end, LSN ordering/geometry violation), recovery MUST
     fail with a corruption error (`WAL_ERR_CORRUPT`). It MUST NEVER silently
     truncate at an interior bad record or discard/ignore valid later records.
   - If the WAL's committed/retained LSN state is lower than a superblock's
     `checkpoint_lsn` or contradicts LSNs reflected in the superblock,
     report corruption (the WAL was lost or truncated incorrectly); never
     continue with an inconsistent combination.
   - Compute the recovered LSN high-water from every LSN recoverable from the
     WAL and superblock metadata: all valid records, any recoverable torn-tail
     header LSN (when the header bytes through the LSN field are present and
     parse as a record header), and `next_lsn`/checkpoint metadata.
4. A failed Phase A validation MUST leave data, WAL, and superblock files
   byte-for-byte unchanged (apart from lock file byte locks) and release
   resources; the pager is not handed to the caller and a later open retries
   the same deterministic validation.

### Phase B — apply (retryable and idempotent)

5. Only after Phase A succeeds, apply validated records in LSN order as
   full-page after-images into the page cache (including the metadata page so
   in-memory `PagerMeta` reflects the latest committed record). The WAL is
   **never rewritten, trimmed, truncated, or reset during open or replay**.
   A torn tail is ignored logically (its bytes remain in the log file and are
   never replayed); it is only overwritten by a later append, which starts at
   the logical end of the last valid record and never includes torn-tail bytes
   in a new record.
6. Recovery MUST NOT write a superblock outside the explicit checkpoint
   sequence (§7); open/replay never advances `checkpoint_lsn` or generation.
   Persisting recovered full-page images to the data file (optional; making
   them durable before user writes) is allowed only after Phase A validation,
   and any such data-page write/flush is retried/re-run idempotently on the
   next open if it fails. If any Phase B I/O fails, fail open/release
   resources without touching WAL or superblocks; reopening replays the same
   committed state.
7. Recovery is **idempotent**: running recovery repeatedly, or crashing at
   any point during recovery and reopening, reaches the same committed state.
   Replaying already-applied full-page images is harmless; replaying an
   empty/partial WAL after a completed checkpoint is harmless. Recovery never
   invents an LSN or turns an uncommitted/torn tail into a committed record.

After recovery, new records append only after the last valid record's logical
offset (overwriting any torn tail only at append time), with an LSN strictly
greater than every attempted/consumed LSN recoverable from WAL/superblock
metadata: `next_lsn > max(valid record LSNs, recoverable torn-tail attempted
LSN, superblock next_lsn - 1)`. A torn tail's recoverable attempted LSN is
consumed/advanced past even though the torn record is ignored, so its LSN is
never reused; if fewer than the bytes through the LSN field exist, no LSN is
recoverable from that tail, but the high-water from valid records and
superblock metadata still applies.

---

## 7. Checkpoints and crash behavior

`pager_checkpoint` in the single-writer model (no active transaction; if one
is active return `OS_BUSY`) runs:

1. Capture `L = latest committed/durable LSN` and verify the WAL is synced
   through `L`.
2. Flush every dirty cache page (including metadata) to the data file and
   sync the data file fully. (Writeback is gated by `lsn <= durable_lsn`; all
   committed records through `L` are durable.)
3. Write a new superblock generation with `checkpoint_lsn = L` into the
   inactive superblock slot and sync the database file. The superblock update
   is atomicity-safe via dual slots + checksum.
4. Only after the new superblock is durable, reset the WAL
   (`wal_truncate_empty` / `mwal_reset` to an empty window, syncing WAL
   metadata) to reclaim space.
5. Return `OS_OK` only after step 4 succeeds; any failure transitions the
   pager to recovery-required state.

Crash behavior at each point:

| Crash point | State on disk | Recovery result |
|---|---|---|
| Before step 2 completes | Data file has some old, some new pages; WAL retains all committed records <= L | Replay restores all committed after-images; consistent. |
| During step 2 flush/sync | Same as above; torn page possible | WAL replay overwrites every committed page; consistent. |
| After step 2, before new superblock | Data file has all state through L, old superblock still valid | WAL still contains records through L; replay is idempotent; consistent. |
| During superblock write | One old valid slot, one torn/invalid slot | Choose old valid slot; WAL still retained; replay idempotent; consistent. |
| After new superblock durable, before WAL reset | New superblock points at checkpoint L; WAL still has old records | Replaying old records is idempotent; consistent. |
| During WAL reset/meta sync | WAL metadata is either old (points at old log) or new (empty window) if atomic, or torn checksum rejected as corruption? See below | If old metadata survives, old records replay idempotently. A torn WAL meta header is detected; reset writes the header+sync in an ordering that preserves at least the previous valid header (dual/atomic update required by mwal metadata checksum). Never expose a state where data file lacks committed pages and WAL is also empty. |
| After step 4, before return | New superblock through L, WAL empty | Data file alone holds committed state through L; consistent. |
| Close/checkpoint I/O failure (no crash) | Partial flush/sync error | Pager reports error and enters recovery-required; reopen recovers from WAL. |

A checkpoint MUST NOT reset/truncate the WAL before the data-file pages and
the superblock reflecting `checkpoint_lsn` are durable. Conversely, recovery
MUST tolerate a WAL that still contains records already checkpointed.

---

## 8. Locking and thread-safety guarantees

- **Single writer:** `pager_create` and `pager_open` acquire an exclusive lock
  on `<db_path>.lock` (via `os_vfs` lock bytes) and hold it until
  `pager_close`. A second create/open of the same database while the lock is
  held returns `OS_BUSY`; it MUST NOT touch database/WAL files or perform
  recovery. The lock file is not created/removed in a way that breaks
  exclusion; it may persist after close.
- **Readers:** the initial reliability version allows at most one handle per
  database (exclusive even for reads). Shared-reader concurrency is out of
  scope.
- **In-process handles:** storage objects (`Pager`, `PagerTxn`, `Lru`, `Wal`,
  `BTree`) are NOT internally synchronized and are not safe for concurrent
  calls on the same handle (except that `pager_txn_abort` releases ownership
  of the txn). Callers must serialize calls. `PagerTxn` is single-threaded.
- **Multiple handles/files:** separate `os_file` handles on different files
  through the same `const os_vfs*` are safe concurrently because the VFS
  vtable is immutable and backends have no global mutable state; concurrent
  calls on the same `os_file` are the caller's responsibility.
- **Locks are advisory** at the OS level; all rgdb processes must use the same
  lock protocol. Durability requirements assume `sync` flags are honored by
  the VFS backend.

---

## 9. Error categories

Every public storage API returns `OS_OK` (0) or a negative error code from
`os.h` (or a component-specific negative code where documented, e.g.
`MWAL_ERR_*`). Callers/tests can rely on these categories:

| Category | Examples / where detected | Typical code |
|---|---|---|
| Invalid input | NULL arguments, invalid `page_size`/`slot_count`, bad page ID, freeing page 0, range start > end, unknown format version | `OS_INVAL`, `OS_ERROR` (NULL handle), `MWAL_ERR_INVALID_ARG`/`INVALID_OFFSET` |
| Contention / busy | Second `pager_open`/`create` on locked DB, second active txn, all frames pinned, pending WAL append while unsynced | `OS_BUSY` |
| No space / WAL full | Device full, page ID exhaustion, WAL append would overwrite required records | `OS_NOSPC` (or `OS_IOERR` if VFS cannot distinguish; must not silently truncate) |
| Existence/state | Duplicate key, missing key, create on existing DB, missing file | `OS_EXISTS`, `OS_NOTFOUND`, `OS_CANTOPEN` |
| I/O / OS failure | Short read/write, sync failure, open/close error, permission/read-only | `OS_IOERR`, `OS_ERROR`, `OS_PERM`, `OS_READONLY`, `OS_CANTOPEN` |
| Corruption | Bad superblock/WAL/page magic/version/checksum, invalid node layout, invalid interior WAL record, conflicting superblocks | `OS_IOERR` / `MWAL_ERR_CORRUPT_META`/`CORRUPT_LOG`; must be distinguishable from success and never silently repaired by truncation |
| Fatal recovery-required | Sticky pager state after sync/append/writeback/corruption failure | Handle refuses further operations with an error (`OS_ERROR`); reopen required. See §3.5 |

Errors from multi-step operations leave the documented state: abortable txn
errors before commit are not durable; errors during/after WAL durability or
sync put the pager into recovery-required state.

---

## 10. Out of scope

- MVCC, snapshot isolation, and concurrent writers / reader-writer
  transaction concurrency.
- SQL execution/catalog/record-layer integration, query planner hooks, and
  secondary/index structures beyond the primary disk B-tree.
- Online backup, replication, WAL shipping, point-in-time restore, and remote
  storage.
- Multi-threaded B-tree latching or intra-page concurrency.
- Encryption, compression, checksums beyond the specified 32-bit error
  detection, and automated corrupt-page salvage/repair (corruption is reported,
  not guessed).
- Page size changes on an existing database, cross-endian on-disk formats,
  and format migration tooling.

---

## 11. Baseline gaps to close (tracked by implementation workers)

As of this Step 5 revision, the on-disk format contract above is implemented
by `format.c`, `pager.c`, and `bptree_disk.c`, with tests in
`test/storage/test_format.c` and `test/storage/test_pager_btree.c`. Remaining
gaps outside Step 5 (tracked by other workers / later waves):

- **WAL record format:** `wal.h`/`wal.c` implement the v2 48-byte header,
  CRC32C (Castagnoli) over header+payload, header/trailer validation,
  strictly increasing LSN rejection, torn-tail attempted-LSN high-water, and
  `WAL_ERR_CORRUPT` vs torn-tail classification. `wal_open` uses the
  non-persistent in-memory `mwal_trim_tail` helper to exclude a torn tail
  logically without writing/truncating/syncing the WAL files; this is an
  in-memory-state cleanup rather than a disk-mutation bug.
- **mwal metadata:** `mwal.c` still stores its metadata as a native-layout
  struct with CRC-32 (IEEE) rather than canonical explicit-LE fields with
  CRC32C; update both sides together and bump `MWAL_FORMAT_VER`.
- **Pager/superblock:** dual superblock slots, generation selection, CRC32C,
  object metadata page, explicit LE encoding, page envelope/checksum
  validation, and checkpoint superblock writes are implemented. Still open:
  `<db_path>.lock` acquisition / `OS_BUSY` exclusion, full enforcement of the
  recovery-required state across all APIs, and read-only replay validation
  semantics beyond what `wal_replay_from` provides.
- **B-tree pages:** `bptree_disk.c` now uses the 48-byte common envelope,
  fixed 32-byte node header at offset 48, payload at offset 80, explicit LE
  accessors, and page CRC32C via pager validation/finalization.
- **WAL-full/temp files:** `mwal.c`/`wal.c` implement `disallow_overwrite`
  and `WAL_ERR_FULL` refusals; end-to-end checkpoint-reclamation and crash
  tests are still needed. Temporary-file handling/staging rules (§2.6) are not
  implemented yet.
