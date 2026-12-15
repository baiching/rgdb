/*
 * os_posix.c - shared POSIX body for the Linux and macOS backends.
 * NOT compiled on its own: os_linux.c / os_mac.c #include this file after
 * defining the platform hooks below.
 *
 * Required hooks (defined by the wrapper BEFORE the #include):
 *   static int os_platform_sync_full(int fd);          - strongest durability
 *   static int os_platform_sync_dataonly(int fd);      - data-only durability
 *   static int os_platform_randomness(char* buf, int n); - OS_RND bytes
 * Optional hooks (sane defaults below):
 *   OS_POSIX_VFS_NAME      - vtable name string          (default "unix")
 *   OS_POSIX_VFS_GETTER    - exported getter function    (default os_posix_vfs)
 *   OS_POSIX_ST_MTIME      - struct stat mtime field     (default st_mtim)
 */
#include "os/os.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#ifndef OS_POSIX_VFS_NAME
#define OS_POSIX_VFS_NAME "unix"
#endif

#ifndef OS_POSIX_VFS_GETTER
#define OS_POSIX_VFS_GETTER os_posix_vfs
#endif

#ifndef OS_POSIX_ST_MTIME
#define OS_POSIX_ST_MTIME st_mtim
#endif

/* POSIX fcntl locks traditionally belong to the PROCESS, not the fd (unlike
 * Win32 range locks, which belong to the file handle). Classic-lock caveats
 * (the same ones SQLite documents for its unix backend):
 *   - another handle in the SAME process can silently re-lock the region;
 *   - closing ANY fd to the file drops every lock the process holds on it.
 * On Linux we avoid both by using OFD (open-file-description) locks, which
 * are owned per-open() and behave like Win32 handle locks; enable with
 * OS_POSIX_USE_OFD. macOS has no OFD equivalent, so it keeps classic locks
 * and inherits the caveats above (cross-process behaviour is fully correct
 * on both). */

/* Linux defaults to OFD locks; wrappers may override before the include. */
#ifndef OS_POSIX_USE_OFD
#define OS_POSIX_USE_OFD 0
#endif

typedef struct posix_file {
    os_file base;        /* Must be the first field (see struct os_file). */
    int fd;              /* File descriptor returned by open(). */
    int lock_type;       /* Highest OS_LOCK_* level currently held. */
    int writable;        /* Opened with OS_OPEN_READWRITE. */
    int use_ofd;         /* -1 unknown, 1 OFD locks, 0 classic locks. */
} posix_file;

/* Maximum time (ms) to wait out contention on the shared region. */
#define POSIX_LOCK_TIMEOUT_MS 1000

/* Forward decls: posix_file_unlock is used by posix_file_close and
 * posix_vfs_sync_dir is used by posix_vfs_remove, both defined below. */
static int posix_file_unlock(os_file* file, int lock_type);
static int posix_vfs_sync_dir(const os_vfs* vfs, const char* path);

/* ------------------------------------------------------------- errno mapping */

/* Maps errno values to the OS_* code family. */
static int os_errno_to_os(int e) {
    switch (e) {
        case 0:        return OS_OK;
        case ENOENT:   return OS_NOTFOUND;
        case EACCES:
        case EPERM:    return OS_PERM;
        case EROFS:    return OS_READONLY;
        case EEXIST:   return OS_EXISTS;
        case ENOTDIR:  return OS_NOTDIR;
        case EISDIR:   return OS_ISDIR;
        case ENAMETOOLONG: return OS_INVAL;
        case ENOSPC:   return OS_NOSPC;
        case ENOMEM:   return OS_NOMEM;
        case EINVAL:   return OS_INVAL;
        case EAGAIN:
        case EDEADLK:  return OS_BUSY;
        case EIO:      return OS_IOERR;
        default:       return OS_ERROR;
    }
}

/* --------------------------------------------------------------- lock bytes */

static void posix_fill_flock(struct flock* fl, off_t off, off_t len, short type) {
    memset(fl, 0, sizeof(*fl));
    fl->l_type = type;
    fl->l_whence = SEEK_SET;
    fl->l_start = off;
    fl->l_len = len;
}

#if defined(F_OFD_SETLK) && OS_POSIX_USE_OFD
/* Applies a nonblocking setlk/unlock with a consistent lock kind. Lock and
 * unlock MUST use the same namespace, so the OFD-vs-classic choice is made
 * once per handle and never flips back: the first call tries F_OFD_SETLK,
 * and only if the kernel/filesystem rejects it (EINVAL/ENOSYS, e.g. old
 * kernels or NFS) does that handle permanently fall back to F_SETLK. */
static int posix_setlk(posix_file* p, struct flock* fl) {
    if (p->use_ofd < 0) {
        if (fcntl(p->fd, F_OFD_SETLK, fl) == 0) {
            p->use_ofd = 1;
            return 0;
        }
        if (errno != EINVAL && errno != ENOSYS) return -1;   /* real failure */
        p->use_ofd = 0;   /* fall through to the classic path below */
    }
    return (fcntl(p->fd, p->use_ofd ? F_OFD_SETLK : F_SETLK, fl) == 0) ? 0 : -1;
}
#else
static int posix_setlk(posix_file* p, struct flock* fl) {
    return (fcntl(p->fd, F_SETLK, fl) == 0) ? 0 : -1;
}
#endif

/* Nonblocking byte-range lock; on contention retries every 1ms for up to
 * wait_ms ms. 0 on success, -1 on failure. */
static int posix_lock_region(posix_file* p, off_t off, off_t len, short type, int wait_ms) {
    struct timespec ts = { 0, 1000 * 1000 };   /* 1ms */
    struct flock fl;
    posix_fill_flock(&fl, off, len, type);

    for (int i = 0;; i++) {
        if (posix_setlk(p, &fl) == 0) return 0;
        if (errno != EACCES && errno != EAGAIN) return -1;   /* real failure */
        if (wait_ms <= 0 || i >= wait_ms) return -1;         /* contention */
        nanosleep(&ts, NULL);
    }
}

/* Releases [off, off+len). 0 on success, -1 on failure. */
static int posix_unlock_region(posix_file* p, off_t off, off_t len) {
    struct flock fl;
    posix_fill_flock(&fl, off, len, F_UNLCK);
    return posix_setlk(p, &fl);
}

/* ------------------------------------------------------------- posix helpers */

/* pread with EINTR retry. Returns bytes read (0 at EOF) or -1. */
static ssize_t posix_pread(int fd, void* buf, size_t amount, off_t offset) {
    ssize_t n;
    do {
        n = pread(fd, buf, amount, offset);
    } while (n < 0 && errno == EINTR);
    return n;
}

/* pwrite until everything is out (EINTR + short writes). Returns total or -1. */
static ssize_t posix_pwrite_full(int fd, const void* buf, size_t amount, off_t offset) {
    const char* z = (const char*)buf;
    size_t written = 0;
    while (written < amount) {
        ssize_t n;
        do {
            n = pwrite(fd, z + written, amount - written, offset + (off_t)written);
        } while (n < 0 && errno == EINTR);
        if (n <= 0) return -1;
        written += (size_t)n;
    }
    return (ssize_t)written;
}

static void posix_fill_file_info(const struct stat* st, os_file_info* out_info) {
    const struct timespec* mt = &st->OS_POSIX_ST_MTIME;
    out_info->size = (int64_t)st->st_size;
    out_info->mtime_ms = (int64_t)mt->tv_sec * 1000 + mt->tv_nsec / 1000000;
    out_info->is_dir = S_ISDIR(st->st_mode) ? 1 : 0;
    /* Any write bit (owner/group/other) means writable. Note: ACLs and
     * capabilities are not visible in st_mode; path_info() refines this
     * with faccessat(), which does consult them. */
    out_info->is_readonly = (st->st_mode & (S_IWUSR | S_IWGRP | S_IWOTH)) ? 0 : 1;
}

/* Absolutizes a possibly-relative path when the target does not exist yet
 * (realpath(3) needs an existing path). Absolute paths are taken verbatim;
 * relative ones get cwd + "/" + path. Components are then resolved
 * textually: "." is dropped and ".." rewinds one level. NOTE: this lexical
 * pass cannot see symlinks, so "dir/symlink/../x" may differ from what the
 * kernel would resolve; realpath(3) is used instead whenever the target
 * exists. Returns malloc'd string or NULL (allocation / overflow). */
static char* posix_abs_from_cwd(const char* path) {
    char* joined;
    char* out;
    size_t cap;

    if (path == NULL) return NULL;

    if (path[0] == '/') {
        /* Already absolute: use it verbatim. */
        cap = strlen(path) + 1;
        joined = (char*)malloc(cap);
        if (joined == NULL) return NULL;
        memcpy(joined, path, cap);
    } else {
        char* cwd = getcwd(NULL, 0);
        if (cwd == NULL) return NULL;
        cap = strlen(cwd) + strlen(path) + 2;
        joined = (char*)malloc(cap);
        if (joined == NULL) {
            free(cwd);
            return NULL;
        }
        snprintf(joined, cap, "%s/%s", cwd, path);
        free(cwd);
    }

    out = (char*)malloc(cap);
    if (out == NULL) {
        free(joined);
        return NULL;
    }

    /* Textual normalization: split on '/', drop "." and rewind on "..". */
    char* comps[PATH_MAX / 2];
    const int max_depth = (int)(sizeof(comps) / sizeof(comps[0]));
    int depth = 0;
    char* save = NULL;
    for (char* tok = strtok_r(joined, "/", &save); tok != NULL; tok = strtok_r(NULL, "/", &save)) {
        if (strcmp(tok, ".") == 0) continue;
        if (strcmp(tok, "..") == 0) {
            if (depth > 0) depth--;
            continue;
        }
        if (depth >= max_depth) {   /* Pathological input: refuse, don't overflow. */
            free(joined);
            free(out);
            return NULL;
        }
        comps[depth++] = tok;
    }

    size_t used = 0;
    out[used++] = '/';
    for (int i = 0; i < depth; i++) {
        size_t len = strlen(comps[i]);
        memcpy(out + used, comps[i], len);
        used += len;
        out[used++] = '/';
    }
    if (used > 1) used--;             /* drop trailing slash (except for "/") */
    out[used] = '\0';
    free(joined);
    return out;
}

/* ---------------------------------------------------------------- io methods */

/* EINTR-safe close. POSIX leaves the fd's state unspecified after a
 * close(2) interrupted by a signal, and a blind retry can close a
 * descriptor another thread has already opened in the slot. So: check
 * first (F_GETFD -> EBADF means the fd was released), and only retry while
 * it is demonstrably still open. If it survives 3 attempts, leak the fd
 * deliberately rather than risk closing a reused one. 0 on success. */
static int posix_safe_close(int fd) {
    int rc = close(fd);
    if (rc == 0) return 0;
    if (errno != EINTR) return -1;

    for (int i = 0; i < 3; i++) {
        if (fcntl(fd, F_GETFD) == -1 && errno == EBADF) return 0;   /* Released. */
        rc = close(fd);
        if (rc == 0) return 0;
        if (errno != EINTR) return -1;
    }
    return -1;   /* fd intentionally leaked (still open). */
}

static int posix_file_close(os_file* file) {
    posix_file* p = (posix_file*)file;
    if (p == NULL) return OS_ERROR;
    if (p->fd < 0) return OS_OK;   /* Already closed. */

    posix_file_unlock(file, OS_LOCK_NONE);   /* Drop any held locks. */
    int rc = posix_safe_close(p->fd);
    int saved = (rc == 0) ? 0 : errno;
    p->fd = -1;   /* Never touch the fd again, even if close failed. */
    p->lock_type = OS_LOCK_NONE;
    /* Note: the caller owns the posix_file buffer; it is not freed here. */
    return (rc == 0) ? OS_OK : os_errno_to_os(saved);
}

/* Reads at the given absolute offset. Returns bytes read (0 at EOF) or a
 * negative OS_* code. Short reads only happen at end of file. */
static int posix_file_read(os_file* file, void* buf, int amount, int64_t offset) {
    posix_file* p = (posix_file*)file;
    if (p == NULL || p->fd < 0) return OS_ERROR;
    if (buf == NULL || amount < 0 || offset < 0) return OS_ERROR;
    if (amount == 0) return 0;

    ssize_t n = posix_pread(p->fd, buf, (size_t)amount, (off_t)offset);
    if (n < 0) return os_errno_to_os(errno);
    return (int)n;
}

/* Writes at the given absolute offset; loops until all bytes are out.
 * Returns bytes written or a negative OS_* code. */
static int posix_file_write(os_file* file, const void* buf, int amount, int64_t offset) {
    posix_file* p = (posix_file*)file;
    if (p == NULL || p->fd < 0) return OS_ERROR;
    if (buf == NULL || amount < 0 || offset < 0) return OS_ERROR;
    if (!p->writable) return OS_READONLY;
    if (amount == 0) return 0;

    ssize_t n = posix_pwrite_full(p->fd, buf, (size_t)amount, (off_t)offset);
    if (n < 0) return os_errno_to_os(errno);
    return (int)n;
}

static int posix_file_truncate(os_file* file, int64_t size) {
    posix_file* p = (posix_file*)file;
    if (p == NULL || p->fd < 0) return OS_ERROR;
    if (size < 0) return OS_ERROR;
    if (!p->writable) return OS_READONLY;
    if (ftruncate(p->fd, (off_t)size) != 0) return os_errno_to_os(errno);
    return OS_OK;
}

static int posix_file_sync(os_file* file, int flags) {
    posix_file* p = (posix_file*)file;
    int rc;
    if (p == NULL || p->fd < 0) return OS_ERROR;
    if (flags & OS_SYNC_DATAONLY) {
        rc = os_platform_sync_dataonly(p->fd);
    } else {
        rc = os_platform_sync_full(p->fd);
    }
    if (rc != 0) {
        if (errno == EINVAL) {
            /* e.g. F_FULLFSYNC unsupported on this filesystem: fall back. */
            if (fsync(p->fd) == 0) return OS_OK;
        }
        return os_errno_to_os(errno);
    }
    return OS_OK;
}

static int posix_file_file_size(os_file* file, int64_t* out_size) {
    posix_file* p = (posix_file*)file;
    struct stat st;
    if (p == NULL || p->fd < 0 || out_size == NULL) return OS_ERROR;
    if (fstat(p->fd, &st) != 0) return os_errno_to_os(errno);
    *out_size = (int64_t)st.st_size;
    return OS_OK;
}

static int posix_file_file_info(os_file* file, os_file_info* out_info) {
    posix_file* p = (posix_file*)file;
    struct stat st;
    if (p == NULL || p->fd < 0 || out_info == NULL) return OS_ERROR;
    if (fstat(p->fd, &st) != 0) return os_errno_to_os(errno);
    posix_fill_file_info(&st, out_info);
    return OS_OK;
}

/* Acquires lock_type on top of the currently held level (SQLite-style ladder:
 * SHARED -> RESERVED -> PENDING -> EXCLUSIVE, each step requires the one below).
 * OS_OK, OS_BUSY if another holder blocks us, or OS_ERROR on misuse. */
static int posix_file_lock(os_file* file, int lock_type) {
    posix_file* p = (posix_file*)file;
    if (p == NULL || p->fd < 0) return OS_ERROR;
    if (lock_type <= OS_LOCK_NONE || lock_type > OS_LOCK_EXCLUSIVE) return OS_ERROR;
    if (p->lock_type >= lock_type) return OS_OK;   /* Already held. */

    switch (lock_type) {
        case OS_LOCK_SHARED:
            /* Probe the pending byte first: PENDING and EXCLUSIVE holders
             * keep a write lock on it, so this fails fast instead of
             * blocking, preventing readers from starving a writer that is
             * waiting to upgrade. */
            if (posix_lock_region(p, (off_t)OS_LOCK_PENDING_BYTE, 1,
                                  F_RDLCK, 0) != 0) {
                return OS_BUSY;
            }
            /* Wait out any EXCLUSIVE holder of the region. */
            if (posix_lock_region(p, (off_t)OS_LOCK_SHARED_FIRST,
                                  (off_t)OS_LOCK_SHARED_SIZE, F_RDLCK,
                                  POSIX_LOCK_TIMEOUT_MS) != 0) {
                posix_unlock_region(p, (off_t)OS_LOCK_PENDING_BYTE, 1);
                return OS_BUSY;
            }
            /* Probe released; the region read lock now protects us. */
            posix_unlock_region(p, (off_t)OS_LOCK_PENDING_BYTE, 1);
            p->lock_type = OS_LOCK_SHARED;
            return OS_OK;

        case OS_LOCK_RESERVED:
            if (p->lock_type != OS_LOCK_SHARED) return OS_ERROR;
            if (posix_lock_region(p, (off_t)OS_LOCK_RESERVED_BYTE, 1, F_WRLCK, 0) != 0) {
                return OS_BUSY;   /* Another writer already reserved. */
            }
            p->lock_type = OS_LOCK_RESERVED;
            return OS_OK;

        case OS_LOCK_PENDING:
            if (p->lock_type < OS_LOCK_RESERVED) return OS_ERROR;
            if (posix_lock_region(p, (off_t)OS_LOCK_PENDING_BYTE, 1, F_WRLCK, 0) != 0) {
                return OS_BUSY;   /* Someone else is upgrading. */
            }
            p->lock_type = OS_LOCK_PENDING;
            return OS_OK;

        case OS_LOCK_EXCLUSIVE:
            if (p->lock_type != OS_LOCK_PENDING) return OS_ERROR;
            /* POSIX locks are per-process: taking F_WRLCK over our own shared
             * range replaces it directly. Failure leaves our existing locks
             * untouched, so no rollback is needed. */
            if (posix_lock_region(p, (off_t)OS_LOCK_SHARED_FIRST,
                                  (off_t)OS_LOCK_SHARED_SIZE, F_WRLCK, 0) != 0) {
                return OS_BUSY;   /* Other processes still hold shared locks. */
            }
            p->lock_type = OS_LOCK_EXCLUSIVE;
            return OS_OK;
    }
    return OS_ERROR;   /* Unreachable. */
}

/* Downgrades to lock_type, releasing every lock level above it
 * (unlock(NONE) = release everything). OS_OK, OS_BUSY or OS_ERROR. */
static int posix_file_unlock(os_file* file, int lock_type) {
    posix_file* p = (posix_file*)file;
    if (p == NULL || p->fd < 0) return OS_ERROR;
    if (lock_type < OS_LOCK_NONE || lock_type > OS_LOCK_EXCLUSIVE) return OS_ERROR;
    if (p->lock_type == OS_LOCK_NONE || p->lock_type <= lock_type) return OS_OK;

    int had = p->lock_type;

    /* EXCLUSIVE: drop the region write lock; every lower level still holds
     * SHARED, so re-acquire our shared read lock on the way down. */
    if (had == OS_LOCK_EXCLUSIVE) {
        if (posix_unlock_region(p, (off_t)OS_LOCK_SHARED_FIRST,
                                (off_t)OS_LOCK_SHARED_SIZE) != 0) {
            return OS_ERROR;
        }
        if (posix_lock_region(p, (off_t)OS_LOCK_SHARED_FIRST,
                              (off_t)OS_LOCK_SHARED_SIZE, F_RDLCK,
                              POSIX_LOCK_TIMEOUT_MS) != 0) {
            p->lock_type = OS_LOCK_NONE;
            return OS_BUSY;
        }
    }

    /* Release bytes above the requested level. */
    if (had >= OS_LOCK_PENDING && lock_type < OS_LOCK_PENDING) {
        if (posix_unlock_region(p, (off_t)OS_LOCK_PENDING_BYTE, 1) != 0) return OS_ERROR;
    }
    if (had >= OS_LOCK_RESERVED && lock_type < OS_LOCK_RESERVED) {
        if (posix_unlock_region(p, (off_t)OS_LOCK_RESERVED_BYTE, 1) != 0) return OS_ERROR;
    }

    p->lock_type = lock_type;
    if (lock_type == OS_LOCK_NONE) {
        if (posix_unlock_region(p, (off_t)OS_LOCK_SHARED_FIRST,
                                (off_t)OS_LOCK_SHARED_SIZE) != 0) {
            return OS_ERROR;
        }
    }
    return OS_OK;
}

static const os_io_methods posix_io_methods = {
    posix_file_close,
    posix_file_read,
    posix_file_write,
    posix_file_truncate,
    posix_file_sync,
    posix_file_file_size,
    posix_file_file_info,
    posix_file_lock,
    posix_file_unlock
};

/* ---------------------------------------------------------------- vfs methods */

/* Caller must provide a buffer of at least vfs->os_file_size bytes as out_file. */
static int posix_vfs_open(const os_vfs* vfs, const char* path, os_file* out_file, int flags, int* out_flags) {
    posix_file* p;
    (void)vfs;
    if (path == NULL || out_file == NULL) return OS_ERROR;
    if ((flags & (OS_OPEN_READONLY | OS_OPEN_READWRITE)) == 0 ||
        (flags & (OS_OPEN_READONLY | OS_OPEN_READWRITE)) ==
            (OS_OPEN_READONLY | OS_OPEN_READWRITE)) return OS_INVAL;
    if ((flags & OS_OPEN_EXCLUSIVE) && !(flags & OS_OPEN_CREATE)) return OS_INVAL;
    if (flags & ~(OS_OPEN_READONLY | OS_OPEN_READWRITE | OS_OPEN_CREATE | OS_OPEN_EXCLUSIVE))
        return OS_INVAL;

    int oflags = O_CLOEXEC;
    oflags |= (flags & OS_OPEN_READWRITE) ? O_RDWR : O_RDONLY;
    if (flags & OS_OPEN_CREATE)    oflags |= O_CREAT;
    if (flags & OS_OPEN_EXCLUSIVE) oflags |= O_CREAT | O_EXCL;

    int fd;
    do {
        fd = open(path, oflags, 0644);
    } while (fd < 0 && errno == EINTR);
    if (fd < 0) {
        return (errno == EEXIST) ? OS_EXISTS : os_errno_to_os(errno);
    }

    /* Directories must not pass as regular files. */
    {
        struct stat st;
        if (fstat(fd, &st) != 0) {
            int saved = errno;
            close(fd);
            return os_errno_to_os(saved);
        }
        if (S_ISDIR(st.st_mode)) {
            close(fd);
            return OS_ISDIR;
        }
    }

    p = (posix_file*)out_file;
    memset(p, 0, sizeof(*p));
    p->base.methods = &posix_io_methods;
    p->fd = fd;
    p->lock_type = OS_LOCK_NONE;
    p->writable = (flags & OS_OPEN_READWRITE) != 0;
    p->use_ofd = -1;

    if (out_flags) {
        *out_flags = (flags & OS_OPEN_READWRITE) ? OS_OPEN_READWRITE : OS_OPEN_READONLY;
        if (flags & OS_OPEN_CREATE)    *out_flags |= OS_OPEN_CREATE;
        if (flags & OS_OPEN_EXCLUSIVE) *out_flags |= OS_OPEN_EXCLUSIVE;
    }
    return OS_OK;
}

static int posix_vfs_remove(const os_vfs* vfs, const char* path, int sync_dir) {
    int rc;
    (void)vfs;
    if (path == NULL) return OS_ERROR;

    do {
        rc = unlink(path);
    } while (rc != 0 && errno == EINTR);
    if (rc != 0) return os_errno_to_os(errno);

    if (sync_dir) {
        /* The unlink succeeded, but durability was requested: fsync the
         * parent directory and REPORT failure rather than claim success. */
        char* dir = posix_abs_from_cwd(path);
        int s;
        if (dir == NULL) return OS_NOMEM;   /* Cannot verify durability. */
        {
            char* slash = strrchr(dir, '/');
            if (slash != NULL && slash != dir) *slash = '\0'; else strcpy(dir, "/");
        }
        s = posix_vfs_sync_dir(vfs, dir);
        free(dir);
        if (s != OS_OK) return s;
    }
    return OS_OK;
}

/* OS_ACCESS_EXISTS -> *out_res 1 if the path exists; READ/READWRITE check the
 * corresponding access modes (effective uid, like SQLite's eaccess). */
static int posix_vfs_access(const os_vfs* vfs, const char* path, int flags, int* out_res) {
    int mode, rc;
    (void)vfs;
    if (path == NULL || out_res == NULL) return OS_ERROR;

    switch (flags) {
        case OS_ACCESS_EXISTS:    mode = F_OK; break;
        case OS_ACCESS_READ:      mode = R_OK; break;
        case OS_ACCESS_READWRITE: mode = R_OK | W_OK; break;
        default: return OS_ERROR;
    }

    *out_res = 0;
    rc = faccessat(AT_FDCWD, path, mode, AT_EACCESS);
    if (rc != 0 && errno != EACCES && errno != ENOENT && errno != ENOTDIR)
        return os_errno_to_os(errno);
    *out_res = (rc == 0) ? 1 : 0;
    return OS_OK;
}

/* Resolves path to an absolute canonical path. Uses realpath(3) when the
 * target exists, else a cwd-based textual normalization. Truncates to n_out
 * bytes (always NUL-terminated) and reports OS_ERROR if too small. */
static int posix_vfs_full_pathname(const os_vfs* vfs, const char* path, int n_out, char* z_out) {
    char* abs;
    (void)vfs;
    if (path == NULL || z_out == NULL || n_out <= 0) return OS_ERROR;

    abs = realpath(path, NULL);
    if (abs == NULL) {
        if (errno != ENOENT && errno != ENOTDIR) return os_errno_to_os(errno);
        abs = posix_abs_from_cwd(path);
    }
    if (abs == NULL) return OS_NOMEM;

    size_t len = strlen(abs);
    if (len + 1 > (size_t)n_out) {
        free(abs);
        return OS_INVAL;
    }
    memcpy(z_out, abs, len + 1);
    free(abs);
    return OS_OK;
}

static int posix_vfs_path_info(const os_vfs* vfs, const char* path, os_file_info* out_info) {
    struct stat st;
    (void)vfs;
    if (path == NULL || out_info == NULL) return OS_ERROR;
    if (stat(path, &st) != 0) return os_errno_to_os(errno);
    posix_fill_file_info(&st, out_info);
    /* Refine writability with an actual access check: unlike st_mode it
     * consults ACLs and the effective credentials. Keep the mode-based
     * value if the check itself fails. */
    if (faccessat(AT_FDCWD, path, W_OK, AT_EACCESS) == 0) {
        out_info->is_readonly = 0;
    } else if (errno == EACCES || errno == EPERM || errno == EROFS) {
        out_info->is_readonly = 1;
    }
    return OS_OK;
}

static int posix_vfs_mkdir(const os_vfs* vfs, const char* path) {
    int rc;
    (void)vfs;
    if (path == NULL) return OS_ERROR;
    do {
        rc = mkdir(path, 0755);
    } while (rc != 0 && errno == EINTR);
    if (rc != 0) return os_errno_to_os(errno);
    return OS_OK;
}

static int posix_vfs_rmdir(const os_vfs* vfs, const char* path) {
    int rc;
    (void)vfs;
    if (path == NULL) return OS_ERROR;
    do {
        rc = rmdir(path);
    } while (rc != 0 && errno == EINTR);
    if (rc != 0) return os_errno_to_os(errno);
    return OS_OK;
}

/* fsync on a directory fd (POSIX only; flushes directory entries). */
static int posix_vfs_sync_dir(const os_vfs* vfs, const char* path) {
    (void)vfs;
    if (path == NULL) return OS_ERROR;

    int fd;
    do {
        fd = open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    } while (fd < 0 && errno == EINTR);
    if (fd < 0) return os_errno_to_os(errno);

    int rc = fsync(fd);
    int saved = (rc == 0) ? 0 : errno;
    close(fd);
    return (rc == 0) ? OS_OK : os_errno_to_os(saved);
}

/* ----------------------------------------------------------- platform hooks */

static int posix_vfs_randomness(const os_vfs* vfs, int n_byte, char* z_out) {
    (void)vfs;
    if (n_byte < 0 || (n_byte > 0 && z_out == NULL)) return OS_ERROR;
    if (n_byte == 0) return OS_OK;
    return os_platform_randomness(z_out, n_byte) ? OS_ERROR : OS_OK;
}

static int posix_vfs_sleep(const os_vfs* vfs, int microseconds) {
    struct timespec ts;
    (void)vfs;
    if (microseconds < 0) return OS_ERROR;

    ts.tv_sec = (time_t)(microseconds / 1000000);
    ts.tv_nsec = (long)(microseconds % 1000000) * 1000;
    if (microseconds == 0) return OS_OK;
    while (nanosleep(&ts, &ts) != 0) {
        if (errno == EINTR) continue;   /* nanosleep refilled ts with the remainder */
        return os_errno_to_os(errno);
    }
    return OS_OK;
}

static int posix_vfs_current_time_ms(const os_vfs* vfs, int64_t* out_ms) {
    struct timespec ts;
    (void)vfs;
    if (out_ms == NULL) return OS_ERROR;
    if (clock_gettime(CLOCK_REALTIME, &ts) != 0) return os_errno_to_os(errno);
    *out_ms = (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
    return OS_OK;
}

/* ---------------------------------------------------------------- vfs export */

static const os_vfs posix_vfs_instance = {
    OS_POSIX_VFS_NAME,
    sizeof(posix_file),
    PATH_MAX,
    NULL,                    /* app_data */
    posix_vfs_open,
    posix_vfs_remove,
    posix_vfs_access,
    posix_vfs_full_pathname,
    posix_vfs_path_info,
    posix_vfs_mkdir,
    posix_vfs_rmdir,
    posix_vfs_sync_dir,
    posix_vfs_randomness,
    posix_vfs_sleep,
    posix_vfs_current_time_ms
};

const os_vfs* OS_POSIX_VFS_GETTER(void) {
    return &posix_vfs_instance;
}
