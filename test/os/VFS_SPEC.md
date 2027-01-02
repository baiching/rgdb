# rgdb OS VFS API Specification

Public interface: `src/include/os/os.h`.

This document describes the caller-visible contract of the OS/VFS layer. It
does not describe how any platform backend implements the interface.

---

## 1. Threading and handle lifecycle

- Calls on a single `os_file` are **not** thread-safe. Callers must serialize
  all operations on the same handle.
- The `os_vfs` interface is read-only after creation. Concurrent operations on
  **different** file handles through the same `const os_vfs*` are safe.
- File handles are caller-allocated buffers:
  1. Allocate with `os_alloc_file(vfs)`.
  2. Open with `vfs->open(...)`.
  3. Use through `file->methods`.
  4. Close with `file->methods->close(file)`.
  5. Release the buffer with `os_free_file(file)`.
- A freshly allocated handle starts in a safe closed state. An operation other
  than `close` on a closed or never-opened handle returns `OS_ERROR`.
- `close()` releases the handle's resources and held locks. It is idempotent:
  closing an already-closed handle returns `OS_OK`. It does not free the
  caller's buffer.
- `close(NULL)` returns `OS_INVAL`.

---

## 2. Return codes

All VFS and file methods return an `int` status code. `open`, path operations,
and metadata/utility methods return `OS_OK` on success or a negative `OS_*`
code. `read` and `write` return a non-negative byte count on success.

| Code | Value | Meaning |
|---|---:|---|
| `OS_OK` | `0` | Success |
| `OS_ERROR` | `-1` | Generic I/O failure or invalid handle state |
| `OS_BUSY` | `-2` | Lock is held by another handle/process |
| `OS_CANTOPEN` | `-3` | Path could not be opened or created |
| `OS_NOMEM` | `-4` | Allocation failed |
| `OS_NOTFOUND` | `-5` | Path does not exist |
| `OS_PERM` | `-6` | Permission denied |
| `OS_READONLY` | `-7` | Write attempted on a read-only handle |
| `OS_IOERR` | `-8` | Short read/write or low-level disk error |
| `OS_EXISTS` | `-9` | Exclusive create, but path already exists |
| `OS_NOTDIR` | `-10` | A path component is not a directory |
| `OS_ISDIR` | `-11` | Tried to open a directory as a file |
| `OS_NOSPC` | `-12` | No space left on device |
| `OS_INVAL` | `-13` | Invalid argument or invalid flag combination |

Invalid argument values (for example null pointers, negative lengths, or
invalid flag bits) return `OS_INVAL`. State errors such as using a closed
handle, or violating the lock-level ladder, return `OS_ERROR`.

---

## 3. Constants and flags

### 3.1 Open flags

Passed to `vfs->open`. Exactly one of `OS_OPEN_READONLY` or
`OS_OPEN_READWRITE` is required. `OS_OPEN_EXCLUSIVE` requires `OS_OPEN_CREATE`.
Invalid combinations return `OS_INVAL`.

| Constant | Value | Meaning |
|---|---:|---|
| `OS_OPEN_READONLY` | `0x01` | Open for reading only; write/truncate/sync/preallocate fail with `OS_READONLY` |
| `OS_OPEN_READWRITE` | `0x02` | Open for reading and writing |
| `OS_OPEN_CREATE` | `0x04` | Create the file if it does not exist |
| `OS_OPEN_EXCLUSIVE` | `0x08` | With `CREATE`, fail with `OS_EXISTS` if the file already exists |

### 3.2 Sync flags

Passed to `file->methods->sync`.

| Constant | Value | Meaning |
|---|---:|---|
| `0` | `0` | Same as `OS_SYNC_FULL` |
| `OS_SYNC_DATAONLY` | `0x01` | Flush file data, plus metadata only where required for correctness |
| `OS_SYNC_FULL` | `0x02` | Flush data and metadata; strongest durability |

Rules:

- Flags are validated before the writable-handle check. Bits outside
  `OS_SYNC_DATAONLY | OS_SYNC_FULL` return `OS_INVAL`.
- `OS_SYNC_DATAONLY | OS_SYNC_FULL` is valid and behaves as `OS_SYNC_FULL`.
- If both are requested, `OS_SYNC_FULL` dominates.
- Sync on a read-only handle returns `OS_READONLY`.
- Where the platform cannot perform a data-only flush, `OS_SYNC_DATAONLY` may
  be upgraded to a full flush.

### 3.3 Rename flags

Passed to `vfs->rename`.

| Constant | Value | Meaning |
|---|---:|---|
| `0` | `0` | Do not replace an existing destination; return `OS_EXISTS` |
| `OS_RENAME_REPLACE` | `0x01` | Atomically replace an existing destination |
| `OS_RENAME_SYNC_DIR` | `0x02` | Flush the affected parent directories after a successful rename |

Unknown flag bits return `OS_INVAL`.

### 3.4 Access check flags

Passed to `vfs->access`.

| Constant | Value | Meaning |
|---|---:|---|
| `OS_ACCESS_EXISTS` | `100` | Test whether the path exists |
| `OS_ACCESS_READWRITE` | `101` | Test whether the current user can read and write the path |
| `OS_ACCESS_READ` | `102` | Test whether the current user can read the path |

### 3.5 Lock levels

Passed to `file->methods->lock` and `unlock`. Levels form a strict ladder:

```text
NONE < SHARED < RESERVED < PENDING < EXCLUSIVE
```

| Constant | Value | Meaning |
|---|---:|---|
| `OS_LOCK_NONE` | `103` | No lock held; valid only for `unlock` |
| `OS_LOCK_SHARED` | `104` | Shared reader lock |
| `OS_LOCK_RESERVED` | `105` | Announces intent to write; other readers may still hold `SHARED` |
| `OS_LOCK_PENDING` | `106` | Blocks new `SHARED` locks while waiting to upgrade |
| `OS_LOCK_EXCLUSIVE` | `107` | Exclusive lock; conflicts with all other lock holders |

### 3.6 Portable lock byte layout

These offsets define the cross-platform lock convention. Lock ranges are
advisory byte-range locks; locking does not change the file size, including on
an empty lock file.

| Constant | Value | Meaning |
|---|---|---|
| `OS_LOCK_PENDING_BYTE` | `0x40000000` | PENDING byte |
| `OS_LOCK_RESERVED_BYTE` | `0x40000001` | RESERVED byte |
| `OS_LOCK_SHARED_FIRST` | `0x40000002` | First byte of the SHARED region |
| `OS_LOCK_SHARED_SIZE` | `0x3FFFFFFF` | Size of the SHARED region |

---

## 4. Public types

### 4.1 `os_file_info`

Metadata snapshot returned by `file->methods->file_info` and `vfs->path_info`.
Both calls follow symbolic links.

| Field | Type | Meaning |
|---|---|---|
| `size` | `int64_t` | File size in bytes; always `0` for directories |
| `mtime_ms` | `int64_t` | Last modification time in Unix-epoch milliseconds |
| `is_dir` | `int` | Non-zero if the entry is a directory |
| `is_readonly` | `int` | Non-zero if the current user cannot write the entry |

### 4.2 `os_file`

```c
struct os_file {
    const os_io_methods* methods;
};
```

`methods` points to the immutable method table for the open file.

### 4.3 `os_vfs`

Public VFS descriptor. Callers treat the function pointers as read-only.

| Field | Type | Meaning |
|---|---|---|
| `name` | `const char*` | Backend name: `"win32"`, `"unix-linux"`, or `"unix-mac"` |
| `os_file_size` | `uint64_t` | Size in bytes of a concrete file handle buffer |
| `max_pathname` | `int` | Advisory maximum pathname size |
| `app_data` | `void*` | Opaque instance pointer; not interpreted by the API |

---

## 5. File methods (`os_io_methods`)

All methods receive the `os_file*` handle returned/opened through the VFS.
`read` and `write` use absolute byte offsets (positional I/O); they do not use
or modify a shared stream position.

### `close`

```c
int (*close)(os_file* file);
```

Releases resources and locks held by the open handle. Does not free `file`.
Returns `OS_OK` on success and on an already-closed handle. `NULL` returns
`OS_INVAL`.

### `read`

```c
int (*read)(os_file* file, void* buf, int amount, int64_t offset);
```

Reads up to `amount` bytes from `offset` into `buf`. Returns the number of bytes
read on success, `0` when reading at or beyond end-of-file, or a negative `OS_*`
code. A zero-length read returns `0`. A null buffer, negative `amount`,
negative `offset`, or overflowing offset/size range returns `OS_INVAL`. Reading
through a handle is allowed regardless of read/write open mode; a closed handle
returns `OS_ERROR`.

### `write`

```c
int (*write)(os_file* file, const void* buf, int amount, int64_t offset);
```

Writes `amount` bytes from `buf` at `offset`. Returns the number of bytes
written on success or a negative `OS_*` code. A zero-length write returns `0`.
Writing through a read-only handle returns `OS_READONLY`. Null buffer, negative
`amount`, negative `offset`, or overflowing offset/size range returns
`OS_INVAL`. A closed handle returns `OS_ERROR`.

### `truncate`

```c
int (*truncate)(os_file* file, int64_t size);
```

Sets the logical file length to `size`. Returns `OS_OK` or a negative `OS_*`
code. Negative size returns `OS_INVAL`; a read-only handle returns
`OS_READONLY`; a closed handle returns `OS_ERROR`.

### `sync`

```c
int (*sync)(os_file* file, int flags);
```

Flushes the file according to the sync flags in §3.2. Returns `OS_OK` or a
negative `OS_*` code. Invalid flags return `OS_INVAL`; a read-only handle
returns `OS_READONLY`; a closed handle returns `OS_ERROR`.

### `file_size`

```c
int (*file_size)(os_file* file, int64_t* out_size);
```

Stores the current logical file size in bytes in `*out_size`. Returns `OS_OK`
or a negative `OS_*` code. `out_size == NULL` returns `OS_INVAL`; a closed
handle returns `OS_ERROR`.

### `file_info`

```c
int (*file_info)(os_file* file, os_file_info* out_info);
```

Fills `*out_info` with a metadata snapshot for the open file. Follows symbolic
links. Returns `OS_OK` or a negative `OS_*` code. `out_info == NULL` returns
`OS_INVAL`; a closed handle returns `OS_ERROR`.

### `lock`

```c
int (*lock)(os_file* file, int lock_type);
```

Acquires or upgrades a lock on the file. `lock_type` must be one of `SHARED`,
`RESERVED`, `PENDING`, or `EXCLUSIVE`; `OS_LOCK_NONE` and out-of-range values
return `OS_INVAL`.

- Locks are acquired one ladder step at a time:
  `NONE -> SHARED -> RESERVED -> PENDING -> EXCLUSIVE`.
- Requesting a level already held or a lower level is a no-op returning
  `OS_OK`.
- Skipping a level or otherwise violating the ladder returns `OS_ERROR` and
  leaves the held lock state unchanged.
- If another handle/process holds a conflicting lock, the call returns
  `OS_BUSY`.
- Locking past end-of-file, including on an empty file, succeeds without
  changing file size.
- A closed handle returns `OS_ERROR`.

### `unlock`

```c
int (*unlock)(os_file* file, int lock_type);
```

Downgrades or releases the held lock to `lock_type`, releasing all levels above
`lock_type`. `lock_type` must be `NONE`, `SHARED`, `RESERVED`, `PENDING`, or
`EXCLUSIVE`; out-of-range values return `OS_INVAL`.

- `unlock(OS_LOCK_NONE)` releases all held lock levels.
- Requesting a level at or above the currently held level is a no-op returning
  `OS_OK`.
- Repeating an unlock is idempotent and returns `OS_OK` while the handle is
  open.
- A closed handle returns `OS_ERROR`.

### `preallocate`

```c
int (*preallocate)(os_file* file, int64_t size);
```

Reserves capacity for at least `size` total bytes of file data without changing
the logical file size on success. Reserves blocks only; it does not write data.
Returns `OS_OK` or a negative `OS_*` code.

- If `size` is less than or equal to the current logical size, the call is a
  successful no-op.
- Negative or overflowing sizes return `OS_INVAL`.
- A read-only handle returns `OS_READONLY`.
- A closed handle returns `OS_ERROR`.
- If the underlying platform/filesystem cannot reserve capacity, the call may
  return `OS_ERROR`; on failure, file data and logical size remain valid and
  usable.
- Platform divergence: where reservation without size change is unavailable,
  the operation may fall back to extending the logical size to `size`.

---

## 6. VFS methods (`os_vfs`)

All VFS methods take `const os_vfs* vfs` as their first argument. Unless stated
otherwise, invalid arguments (including `NULL` paths or output pointers where
required) return `OS_INVAL`.

### Path and encoding contract

- On POSIX platforms, pathnames are opaque byte strings passed through without
  UTF-8 validation.
- On Windows, paths must be valid UTF-8; malformed input returns `OS_INVAL`.
  Callers needing paths longer than `max_pathname` must use an extended-length
  prefix.
- `max_pathname` is advisory.

### `open`

```c
int (*open)(const os_vfs* vfs, const char* path, os_file* out_file,
            int flags, int* out_flags);
```

Opens or creates `path` and initializes the caller-allocated `out_file` handle.
`flags` follows §3.1. Returns `OS_OK` on success with `*out_flags` set to the
effective open flags.

Errors include: invalid/null arguments or invalid flag combination
(`OS_INVAL`), missing file without `CREATE` (`OS_NOTFOUND`), existing file with
`CREATE | EXCLUSIVE` (`OS_EXISTS`), directory path (`OS_ISDIR`), and non-directory
path component (`OS_NOTDIR`). A failed open leaves the handle in a safe closed
state.

### `remove`

```c
int (*remove)(const os_vfs* vfs, const char* path, int sync_dir);
```

Removes a file. Removing a directory returns `OS_ISDIR`. Missing paths return
`OS_NOTFOUND`. Read-only files/directories can still be removed when parent
directory permissions allow it. When `sync_dir` is non-zero, the parent
directory is flushed after removal.

### `rename`

```c
int (*rename)(const os_vfs* vfs, const char* old_path,
              const char* new_path, int flags);
```

Renames a file or directory from `old_path` to `new_path`. `flags` follows
§3.3. The rename is atomic on success.

- With flags `0`, an existing destination returns `OS_EXISTS` and neither path
  changes.
- With `OS_RENAME_REPLACE`, an existing destination is replaced atomically.
- `OS_RENAME_SYNC_DIR` flushes the parent directories of the affected paths
  after a successful rename.
- A missing source or missing destination parent returns `OS_NOTFOUND` without
  moving the source or touching an existing destination.
- Unknown flag bits return `OS_INVAL`.

### `access`

```c
int (*access)(const os_vfs* vfs, const char* path, int flags, int* out_res);
```

Checks existence or user access for `path`. `flags` follows §3.4. Returns
`OS_OK` for a well-formed query and stores `1` in `*out_res` when the condition
is true, `0` when it is false (including when the path is absent or not
accessible). Invalid flags, null path, or null `out_res` return `OS_INVAL`.
Read/write checks on directories reflect actual directory read/write access.

### `full_pathname`

```c
int (*full_pathname)(const os_vfs* vfs, const char* path,
                     int n_out, char* z_out);
```

Writes a NUL-terminated absolute path for `path` into `z_out` of capacity
`n_out`. For existing targets, symbolic links are resolved. If the target does
not exist, the path is normalized lexically and may be returned as an absolute
path. Absolute paths are not prefixed with the current directory.

Returns `OS_INVAL` if the path is null, `z_out` is null or `n_out <= 0`, or the
result does not fit in `n_out` bytes.

### `path_info`

```c
int (*path_info)(const os_vfs* vfs, const char* path,
                 os_file_info* out_info);
```

Fills `*out_info` with metadata for `path`. Follows symbolic links. Directory
entries report `size == 0`. `is_readonly` reflects effective write access where
supported by the platform. Missing paths return `OS_NOTFOUND`; non-directory
path components return `OS_NOTDIR`; null arguments return `OS_INVAL`.

### `mkdir`

```c
int (*mkdir)(const os_vfs* vfs, const char* path);
```

Creates a single directory at `path`. Does not create missing parents. Existing
paths return `OS_EXISTS`; missing parents return `OS_NOTFOUND`; non-directory
components return `OS_NOTDIR`; null path returns `OS_INVAL`.

### `rmdir`

```c
int (*rmdir)(const os_vfs* vfs, const char* path);
```

Removes an empty directory. Non-empty directories are refused. Missing paths
return `OS_NOTFOUND`. Read-only directories can be removed when parent
permissions allow it.

### `sync_dir`

```c
int (*sync_dir)(const os_vfs* vfs, const char* path);
```

Flushes directory entries/metadata for the existing directory `path`. Works on
read-only directories. Returns `OS_NOTFOUND` for missing paths and `OS_NOTDIR`
for regular files. Reports failure rather than claiming durability. Null path
returns `OS_INVAL`.

### `sync_parent_dir`

```c
int (*sync_parent_dir)(const os_vfs* vfs, const char* path);
```

Flushes the directory containing `path`. Suitable after create, `mkdir`,
`remove`, and `rename`. The parent path is resolved safely, including symbolic
links and `..` components.

- A missing target with an existing parent directory succeeds (useful after
  removal).
- A missing parent returns `OS_NOTFOUND`.
- A non-directory parent returns `OS_NOTDIR`.
- `NULL`, empty, or root paths return `OS_INVAL`.

### `randomness`

```c
int (*randomness)(const os_vfs* vfs, int n_byte, char* z_out);
```

Fills `z_out` with `n_byte` cryptographically random bytes. `n_byte == 0`
returns `OS_OK` without requiring `z_out`. Negative `n_byte`, or positive
`n_byte` with `z_out == NULL`, returns `OS_INVAL`. Failure returns `OS_ERROR`.

### `sleep`

```c
int (*sleep)(const os_vfs* vfs, int microseconds);
```

Suspends the calling thread for at least `microseconds` microseconds. Negative
values return `OS_INVAL`. `0` returns immediately with `OS_OK`. Platform timer
granularity may make the actual sleep longer.

### `current_time_ms`

```c
int (*current_time_ms)(const os_vfs* vfs, int64_t* out_ms);
```

Stores the current UTC wall-clock time as Unix-epoch milliseconds in `*out_ms`.
Returns `OS_OK` on success; `out_ms == NULL` returns `OS_INVAL`.

---

## 7. Top-level functions

### `os_default_vfs`

```c
const os_vfs* os_default_vfs(void);
```

Returns the default VFS for the current platform. The returned pointer is
non-null and remains valid for the process lifetime; its `name` is `"win32"`,
`"unix-linux"`, or `"unix-mac"`.

### `os_alloc_file`

```c
os_file* os_alloc_file(const os_vfs* vfs);
```

Allocates and initializes a closed file-handle buffer of `vfs->os_file_size`
bytes. Returns `NULL` on allocation failure. The result is intended to be
passed as `out_file` to `vfs->open` and later released with `os_free_file`.
Even if `open` fails, the handle remains safe to close/free; it never owns or
frees its own buffer.

### `os_free_file`

```c
void os_free_file(os_file* file);
```

Frees a buffer returned by `os_alloc_file`. `NULL` is a no-op. Callers should
close an open handle before freeing it.
