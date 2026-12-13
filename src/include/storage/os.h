#ifndef OS_H
#define OS_H

#include <stdint.h>

typedef struct os_vfs os_vfs;
typedef struct os_file os_file;
typedef struct os_io_methods os_io_methods;

/* Open flags (passed to vfs->open) */
#define    OS_OPEN_READONLY     0x01
#define    OS_OPEN_READWRITE    0x02
#define    OS_OPEN_CREATE       0x04
#define    OS_OPEN_EXCLUSIVE    0x08

/* Access check flags (passed to vfs->access) */
 #define   OS_ACCESS_EXISTS     100
 #define   OS_ACCESS_READWRITE  101
 #define   OS_ACCESS_READ       102

/* Lock levels (passed to file->methods->lock / unlock) */
#define    OS_LOCK_NONE			103
#define    OS_LOCK_SHARED		104
#define    OS_LOCK_RESERVED		105
#define    OS_LOCK_PENDING		106
#define    OS_LOCK_EXCLUSIVE	107

/* Represents an open file handle (implementations embed this as their first field) */
struct os_file {
	const os_io_methods* methods;
};

/* Virtual method table for an open file */
struct os_io_methods {
    int (*close)(os_file* file);
    int (*read)(os_file* file, void* buf, int amount, int64_t offset);
    int (*write)(os_file* file, const void* buf, int amount, int64_t offset);
    int (*truncate)(os_file* file, int64_t size);
    int (*sync)(os_file* file, int flags);
    int (*file_size)(os_file* file, int64_t* out_size);
    int (*lock)(os_file* file, int lock_type);
    int (*unlock)(os_file* file, int lock_type);
};

/* Top-level OS / VFS interface */
struct os_vfs {
    const char* name;
    uint64_t os_file_size;   /* Byte size of concrete file struct (e.g. sizeof(posix_file)) */
    int max_pathname;
    void* app_data;

    int (*open)(os_vfs* vfs, const char* path, os_file* out_file, int flags, int* out_flags);
    int (*remove)(os_vfs* vfs, const char* path, int sync_dir);
    int (*access)(os_vfs* vfs, const char* path, int flags, int* out_res);
    int (*full_pathname)(os_vfs* vfs, const char* path, int n_out, char* z_out);

    /* OS utilities */
    int (*randomness)(os_vfs* vfs, int n_byte, char* z_out);
    int (*sleep)(os_vfs* vfs, int microseconds);
    int (*current_time_ms)(os_vfs* vfs, int64_t* out_ms);
};

#endif