#ifndef OS_H
#define OS_H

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
 * Read/write return the byte count on success instead of OS_OK. */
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

/* Sync flags (passed to file->methods->sync) */
#define    OS_SYNC_DATAONLY     0x01   /* Flush file data, skip metadata when cheap */
#define    OS_SYNC_FULL         0x02   /* Flush data + metadata (strongest) */

/* Access check flags (passed to vfs->access) */
 #define   OS_ACCESS_EXISTS     100
 #define   OS_ACCESS_READWRITE  101
 #define   OS_ACCESS_READ       102

/* Lock levels (passed to file->methods->lock / unlock).
 * The ladder is strict: each level requires the one below it.
 * unlock(eLevel) downgrades, releasing everything above eLevel. */
#define    OS_LOCK_NONE			103
#define    OS_LOCK_SHARED		104
#define    OS_LOCK_RESERVED		105
#define    OS_LOCK_PENDING		106
#define    OS_LOCK_EXCLUSIVE	107

/* Portable lock byte layout (offsets from the start of the file), shared by
 * every backend so lock files are cross-platform meaningful:
 *   0x40000000           PENDING byte   - blocks new SHARED locks during upgrade
 *   0x40000001           RESERVED byte  - announces intent to write
 *   0x40000002..2 GiB    SHARED region  - many concurrent readers */
#define    OS_LOCK_PENDING_BYTE     0x40000000LL
#define    OS_LOCK_RESERVED_BYTE    (OS_LOCK_PENDING_BYTE + 1)
#define    OS_LOCK_SHARED_FIRST     (OS_LOCK_PENDING_BYTE + 2)
#define    OS_LOCK_SHARED_SIZE      0x3FFFFFFFLL

/* Snapshot of file / path metadata (filled by file->methods->file_info and
 * vfs->path_info). is_readonly reflects the effective / ACL result for
 * path_info where the platform supports it, otherwise the stored attribute. */
struct os_file_info {
    int64_t size;         /* Bytes (0 for directories). */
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
 * byte count on success, 0 on read-at-EOF, or a negative OS_* code. */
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
};

/* Top-level OS / VFS interface */
struct os_vfs {
    const char* name;
    uint64_t os_file_size;   /* Byte size of concrete file struct (e.g. sizeof(posix_file)) */
    int max_pathname;
    void* app_data;

    int (*open)(const os_vfs* vfs, const char* path, os_file* out_file, int flags, int* out_flags);
    int (*remove)(const os_vfs* vfs, const char* path, int sync_dir);
    int (*access)(const os_vfs* vfs, const char* path, int flags, int* out_res);
    int (*full_pathname)(const os_vfs* vfs, const char* path, int n_out, char* z_out);

    /* Path / metadata utilities */
    int (*path_info)(const os_vfs* vfs, const char* path, os_file_info* out_info);
    int (*mkdir)(const os_vfs* vfs, const char* path);
    int (*rmdir)(const os_vfs* vfs, const char* path);
    int (*sync_dir)(const os_vfs* vfs, const char* path);

    /* OS utilities */
    int (*randomness)(const os_vfs* vfs, int n_byte, char* z_out);
    int (*sleep)(const os_vfs* vfs, int microseconds);
    int (*current_time_ms)(const os_vfs* vfs, int64_t* out_ms);
};

/* Returns the default VFS for the current platform ("win32", "unix-linux"
 * or "unix-mac"). Implemented in os/os_default.c. */
const os_vfs* os_default_vfs(void);

/* Allocates a zeroed file buffer of vfs->os_file_size bytes (pass the result
 * as out_file to vfs->open). NULL on allocation failure. */
os_file* os_alloc_file(const os_vfs* vfs);

/* Frees a buffer obtained from os_alloc_file. NULL is a no-op. */
void os_free_file(os_file* file);

#endif
