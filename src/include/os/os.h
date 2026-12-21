#ifndef RGDB_OS_H
#define RGDB_OS_H

#include <stdint.h>

typedef struct os_vfs os_vfs;
typedef struct os_file os_file;
typedef struct os_io_methods os_io_methods;
typedef struct os_file_info os_file_info;

/*
 * Threading model: the VFS and its file handles are NOT thread-safe. Callers
 * must serialize access to any given os_file. Concurrent calls on DIFFERENT
 * files through the same os_vfs* are safe, because the vtable is const and no
 * global mutable state exists.
 */

/* Return codes shared by every vfs / io method.
 * Read/write return the byte count on success instead of OS_OK.
*/
#define    OS_OK          0
#define    OS_ERROR      -1   /* Generic I/O failure */
#define    OS_BUSY       -2   /* Lock held by someone else */
#define    OS_CANTOPEN   -3   /* Path could not be opened / created */
#define    OS_NOMEM      -4   /* Allocation failed */
#define    OS_NOTFOUND   -5   /* Path does not exist */
#define    OS_PERM       -6   /* Permission denied */
#define    OS_READONLY   -7   /* Write attempted on a read-only handle */
#define    OS_IOERR      -8   /* Short read/write or low-level disk error */
#define    OS_EXISTS     -9   /* Exclusive create, but path already exists */
#define    OS_NOTDIR    -10   /* A path component is not a directory */
#define    OS_ISDIR     -11   /* Tried to open a directory as a file */
#define    OS_NOSPC     -12   /* No space left on device */
#define    OS_INVAL     -13   /* Invalid argument */

/* Open flags (passed to vfs->open). Exactly one of READONLY / READWRITE is
 * required; EXCLUSIVE requires CREATE. Invalid combinations return OS_INVAL. */
#define    OS_OPEN_READONLY     0x01
#define    OS_OPEN_READWRITE    0x02
#define    OS_OPEN_CREATE       0x04
#define    OS_OPEN_EXCLUSIVE    0x08

/* Sync flags (passed to file->methods->sync).
 *   0                   = OS_SYNC_FULL (default, strongest)
 *   OS_SYNC_FULL        = flush data + metadata (strongest)
 *   OS_SYNC_DATAONLY    = flush data, metadata only when required for correctness
 *   DATAONLY | FULL     = FULL (FULL dominates)
 * Any bit outside (OS_SYNC_DATAONLY | OS_SYNC_FULL) returns OS_INVAL.
 * Flags are validated before the writable check, then sync() requires a
 * writable handle and returns OS_READONLY on OS_OPEN_READONLY handles.
 * 
 * Platform divergence: Windows has no data-only flush (FlushFileBuffers always
 * flushes data and metadata), so win32 upgrades OS_SYNC_DATAONLY to a full
 * sync. 
 
 * POSIX uses fdatasync on Linux and fsync on macOS for DATAONLY. */
#define    OS_SYNC_DATAONLY     0x01   /* Flush file data, skip metadata when cheap */
#define    OS_SYNC_FULL         0x02   /* Flush data + metadata (strongest) */

/* Rename flags (passed to vfs->rename).
 *   0                   = NO-REPLACE: fail with OS_EXISTS if new_path exists
 *   OS_RENAME_REPLACE   = atomically replace an existing destination
 *   OS_RENAME_SYNC_DIR  = flush the parent directory entries of the affected
 *                         path(s) after a successful rename
 */
#define    OS_RENAME_REPLACE     0x01
#define    OS_RENAME_SYNC_DIR    0x02

/* Access check flags (passed to vfs->access) */
 #define   OS_ACCESS_EXISTS     100
 #define   OS_ACCESS_READWRITE  101
 #define   OS_ACCESS_READ       102

/* Lock levels (passed to file->methods->lock / unlock).
 */
#define    OS_LOCK_NONE			103
#define    OS_LOCK_SHARED		104
#define    OS_LOCK_RESERVED		105
#define    OS_LOCK_PENDING		106
#define    OS_LOCK_EXCLUSIVE	107

/* Portable lock byte layout (offsets from the start of the file), shared by
 * every backend so lock files are cross-platform meaningful:
 *   0x40000000           PENDING byte   - blocks new SHARED locks during upgrade
 *   0x40000001           RESERVED byte  - announces intent to write
 *   0x40000002..2 GiB    SHARED region  - many concurrent readers
 *
 */
#define    OS_LOCK_PENDING_BYTE     0x40000000LL
#define    OS_LOCK_RESERVED_BYTE    (OS_LOCK_PENDING_BYTE + 1)
#define    OS_LOCK_SHARED_FIRST     (OS_LOCK_PENDING_BYTE + 2)
#define    OS_LOCK_SHARED_SIZE      0x3FFFFFFFLL

/* Snapshot of file / path metadata (filled by file->methods->file_info and
 * vfs->path_info). Both follow symlinks. size is always 0 for directories on
 * every backend. is_readonly reflects the effective / ACL result for
 * path_info where the platform supports it (POSIX faccessat; Windows uses the
 * FILE_ATTRIBUTE_READONLY attribute since ACL inspection is out of scope),
 * otherwise the stored attribute. */
struct os_file_info {
    int64_t size;         /* Bytes (always 0 for directories). */
    int64_t mtime_ms;     /* Last modification time, unix epoch milliseconds. */
    int     is_dir;       /* Non-zero if the entry is a directory. */
    int     is_readonly;  /* Non-zero if the current user cannot write it. */
};

/* Represents an open file handle (implementations embed this as their first field) */
struct os_file {
	const os_io_methods* methods;
};

/* Virtual method table for an open file.
 *
 * read/write take an ABSOLUTE byte offset (positional I/O); they return the
 * byte count on success, 0 on read-at-EOF, or a negative OS_* code.
 *
 * preallocate(file, size): reserves space for at least size total bytes of
 * file data without changing the logical file size on success (Linux
 * fallocate(FALLOC_FL_KEEP_SIZE), Windows SetFileInformationByHandle
 * FileAllocationInfo, macOS F_PREALLOCATE). If size <= current file size it
 * succeeds as a no-op. Requires a writable handle (OS_READONLY otherwise);
 * NULL/closed handle or negative/overflowing size follows the standard
 * argument contract. It reserves blocks only (does not write data); errors
 * leave state safe. Platform/filesystem notes:
 *   - Linux requires filesystem support for fallocate/posix_fallocate; on a
 *     filesystem that supports neither (some network/FUSE/9p/drvfs mounts),
 *     a reservation request larger than the current size returns OS_ERROR
 *     (unsupported), while argument/no-op/read-only/closed checks still behave
 *     as documented and logical size remains unchanged.
 *   - Windows uses FileAllocationInfo; unsupported filesystems return a mapped
 *     error.
 *   - macOS uses F_PREALLOCATE; if unavailable it falls back to ftruncate(size),
 *     which changes the logical file size to size (documented divergence). */
struct os_io_methods {
    int (*close)(os_file* file);
    int (*read)(os_file* file, void* buf, int amount, int64_t offset);
    int (*write)(os_file* file, const void* buf, int amount, int64_t offset);
    int (*truncate)(os_file* file, int64_t size);
    int (*sync)(os_file* file, int flags);
    int (*file_size)(os_file* file, int64_t* out_size);
    int (*file_info)(os_file* file, os_file_info* out_info);
    int (*lock)(os_file* file, int lock_type);
    int (*unlock)(os_file* file, int lock_type);
    int (*preallocate)(os_file* file, int64_t size);
};

/* Top-level OS / VFS interface.
 *
 * Path / durability / conformance contract:
 *   - POSIX pathnames are opaque byte strings passed to the OS (no UTF-8
 *     validation); Windows requires valid UTF-8 and malformed input returns
 *     OS_INVAL. Windows paths use native wide Win32 APIs; paths longer than
 *     MAX_PATH require the caller to use an extended-length "\\\\?\\" prefix
 *     (max_pathname is advisory).
 *   - full_pathname resolves symlinks for existing targets (POSIX realpath,
 *     Windows GetFinalPathNameByHandleW) and falls back to lexical
 *     normalization only when the target does not exist yet.
 *   - sync_dir(path) flushes an existing directory (works on read-only
 *     directories; regular files return OS_NOTDIR; missing paths OS_NOTFOUND).
 *   - sync_parent_dir(path) flushes the directory that contains path. The
 *     parent is canonicalized safely (symlinks and ".." resolved by the OS,
 *     not merely lexical), suitable after open(CREATE), mkdir, remove and
 *     rename. A missing target with an existing parent succeeds; a missing or
 *     non-directory parent returns OS_NOTFOUND/OS_NOTDIR; NULL/empty/root
 *     paths return OS_INVAL. On macOS directory flushes use the platform
 *     full-sync path (F_FULLFSYNC with fsync fallback where available).
 *   - remove(path) on a directory returns OS_ISDIR on every backend; a
 *     read-only file/directory can still be removed when parent permissions
 *     allow it (Windows clears FILE_ATTRIBUTE_READONLY and retries, restoring
 *     it if the retry fails). remove(sync_dir=1) uses sync_parent_dir.
 *   - access(..., OS_ACCESS_READWRITE) on a directory reflects actual
 *     directory read/write access on both POSIX and Windows. */
struct os_vfs {
    const char* name;
    uint64_t os_file_size;   /* Byte size of concrete file struct (e.g. sizeof(posix_file)) */
    int max_pathname;
    void* app_data;

    int (*open)(const os_vfs* vfs, const char* path, os_file* out_file, int flags, int* out_flags);
    int (*remove)(const os_vfs* vfs, const char* path, int sync_dir);
    int (*rename)(const os_vfs* vfs, const char* old_path, const char* new_path, int flags);
    int (*access)(const os_vfs* vfs, const char* path, int flags, int* out_res);
    int (*full_pathname)(const os_vfs* vfs, const char* path, int n_out, char* z_out);

    /* Path / metadata utilities */
    int (*path_info)(const os_vfs* vfs, const char* path, os_file_info* out_info);
    int (*mkdir)(const os_vfs* vfs, const char* path);
    int (*rmdir)(const os_vfs* vfs, const char* path);
    int (*sync_dir)(const os_vfs* vfs, const char* path);
    int (*sync_parent_dir)(const os_vfs* vfs, const char* path);

    /* OS utilities */
    int (*randomness)(const os_vfs* vfs, int n_byte, char* z_out);
    int (*sleep)(const os_vfs* vfs, int microseconds);
    int (*current_time_ms)(const os_vfs* vfs, int64_t* out_ms);
};

/* Returns the default VFS for the current platform ("win32", "unix-linux"
 * or "unix-mac"). Implemented in os/os_default.c. */
const os_vfs* os_default_vfs(void);

/* Allocates an initialised closed file handle of vfs->os_file_size bytes (pass
 * the result as out_file to vfs->open). NULL on allocation failure. */
os_file* os_alloc_file(const os_vfs* vfs);

/* Frees a buffer obtained from os_alloc_file. NULL is a no-op. */
void os_free_file(os_file* file);

#endif
