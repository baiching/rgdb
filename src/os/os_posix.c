/*
 * os_posix.c - shared POSIX body for the Linux and macOS backends.
 * NOT compiled on its own: os_linux.c / os_mac.c #include this file after
 * defining the platform hooks below.
 *
 * Required hooks (defined by the wrapper BEFORE the #include):
 *   static int os_platform_sync_full(int fd);          - strongest durability
 *   static int os_platform_sync_dataonly(int fd);      - data-only durability
 *   static int os_platform_randomness(char* buf, int n); - OS_RND bytes
 *   static int os_platform_preallocate(int fd, int64_t length); - reserve blocks
 *   static int os_platform_rename(const char* old_path, const char* new_path,
 *                                 int replace);        - atomic rename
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
static int posix_vfs_sync_parent_dir(const os_vfs* vfs, const char* path);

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

/* Maps a failure's saved errno to OS_*. A failure path must never map to
 * OS_OK: a missing errno (0) is a low-level I/O failure -> OS_IOERR. */
static int posix_errno_code(int e) {
    return (e == 0) ? OS_IOERR : os_errno_to_os(e);
}

/* ----------------------------------------------------- EINTR-safe syscalls */

static int posix_fsync_retry(int fd) {
    int rc;
    do {
        rc = fsync(fd);
    } while (rc != 0 && errno == EINTR);
    return rc;
}

static int posix_ftruncate_retry(int fd, off_t len) {
    int rc;
    do {
        rc = ftruncate(fd, len);
    } while (rc != 0 && errno == EINTR);
    return rc;
}

static int posix_fstat_retry(int fd, struct stat* st) {
    int rc;
    do {
        rc = fstat(fd, st);
    } while (rc != 0 && errno == EINTR);
    return rc;
}

static int posix_stat_retry(const char* path, struct stat* st) {
    int rc;
    do {
        rc = stat(path, st);
    } while (rc != 0 && errno == EINTR);
    return rc;
}

static int posix_lstat_retry(const char* path, struct stat* st) {
    int rc;
    do {
        rc = lstat(path, st);
    } while (rc != 0 && errno == EINTR);
    return rc;
}

static int posix_faccessat_retry(int dirfd, const char* path, int mode, int flags) {
    int rc;
    do {
        rc = faccessat(dirfd, path, mode, flags);
    } while (rc != 0 && errno == EINTR);
    return rc;
}

/* --------------------------------------------------------------- lock bytes */

static void posix_fill_flock(struct flock* fl, off_t off, off_t len, short type) {
    memset(fl, 0, sizeof(*fl));
    fl->l_type = type;
    fl->l_whence = SEEK_SET;
    fl->l_start = off;
    fl->l_len = len;
}

static int posix_fcntl_lock(int fd, int cmd, struct flock* fl) {
    int rc;
    do {
        rc = fcntl(fd, cmd, fl);
    } while (rc != 0 && errno == EINTR);
    return rc;
}

#if defined(F_OFD_SETLK) && OS_POSIX_USE_OFD
/* Applies a nonblocking setlk/unlock with a consistent lock kind. Lock and
 * unlock MUST use the same namespace, so the OFD-vs-classic choice is made
 * once per handle and never flips back: the first call tries F_OFD_SETLK,
 * and only if the kernel/filesystem rejects it (EINVAL/ENOSYS, e.g. old
 * kernels or NFS) does that handle permanently fall back to F_SETLK. */
static int posix_setlk(posix_file* p, struct flock* fl) {
    if (p->use_ofd < 0) {
        if (posix_fcntl_lock(p->fd, F_OFD_SETLK, fl) == 0) {
            p->use_ofd = 1;
            return 0;
        }
        if (errno != EINVAL && errno != ENOSYS) return -1;   /* real failure */
        p->use_ofd = 0;   /* fall through to the classic path below */
    }
    return (posix_fcntl_lock(p->fd, p->use_ofd ? F_OFD_SETLK : F_SETLK, fl) == 0)
               ? 0 : -1;
}
#else
static int posix_setlk(posix_file* p, struct flock* fl) {
    return (posix_fcntl_lock(p->fd, F_SETLK, fl) == 0) ? 0 : -1;
}
#endif

/* Nonblocking byte-range lock; on contention retries every 1ms for up to
 * wait_ms ms. Returns OS_OK, OS_BUSY on contention, or a mapped OS_* error
 * for real failures (EINVAL/EBADF/ENOLCK/EIO, ...). */
static int posix_lock_region(posix_file* p, off_t off, off_t len, short type, int wait_ms) {
    struct timespec ts = { 0, 1000 * 1000 };   /* 1ms */
    struct flock fl;
    posix_fill_flock(&fl, off, len, type);

    for (int i = 0;; i++) {
        if (posix_setlk(p, &fl) == 0) return OS_OK;
        int saved = errno;
        if (saved != EACCES && saved != EAGAIN) {
            return posix_errno_code(saved);   /* real failure */
        }
        if (wait_ms <= 0 || i >= wait_ms) return OS_BUSY;   /* contention */
        nanosleep(&ts, NULL);
    }
}

/* Releases [off, off+len). Returns OS_OK or a mapped OS_* error. */
static int posix_unlock_region(posix_file* p, off_t off, off_t len) {
    struct flock fl;
    posix_fill_flock(&fl, off, len, F_UNLCK);
    if (posix_setlk(p, &fl) == 0) return OS_OK;
    return posix_errno_code(errno);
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

/* pwrite until everything is out (EINTR + short writes). Returns total or -1.
 * Zero progress without an errno is reported as EIO so callers cannot map a
 * stale/empty errno to OS_OK or an unrelated error. */
static ssize_t posix_pwrite_full(int fd, const void* buf, size_t amount, off_t offset) {
    const char* z = (const char*)buf;
    size_t written = 0;
    while (written < amount) {
        ssize_t n;
        do {
            n = pwrite(fd, z + written, amount - written, offset + (off_t)written);
        } while (n < 0 && errno == EINTR);
        if (n == 0) {
            errno = EIO;
            return -1;
        }
        if (n < 0) return -1;
        written += (size_t)n;
    }
    return (ssize_t)written;
}

static void posix_fill_file_info(const struct stat* st, os_file_info* out_info) {
    const struct timespec* mt = &st->OS_POSIX_ST_MTIME;
    int is_dir = S_ISDIR(st->st_mode) ? 1 : 0;
    out_info->size = is_dir ? 0 : (int64_t)st->st_size;
    out_info->mtime_ms = (int64_t)mt->tv_sec * 1000 + mt->tv_nsec / 1000000;
    out_info->is_dir = is_dir;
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

/* Splits path into its parent directory textually (bare relative names use
 * "."). The result still needs OS canonicalization via realpath()/sync. A
 * root path has no parent and returns OS_INVAL. Caller frees *out_parent. */
static int posix_parent_path(const char* path, char** out_parent) {
    size_t end, slash, dir_len;
    char* parent;

    *out_parent = NULL;
    if (path == NULL || path[0] == '\0') return OS_INVAL;

    end = strlen(path);
    while (end > 1 && path[end - 1] == '/') end--;
    if (end == 1 && path[0] == '/') return OS_INVAL;

    slash = end;
    while (slash > 0 && path[slash - 1] != '/') slash--;
    if (slash == 0) {
        parent = (char*)malloc(2);
        if (parent == NULL) return OS_NOMEM;
        parent[0] = '.';
        parent[1] = '\0';
        *out_parent = parent;
        return OS_OK;
    }

    dir_len = slash - 1;
    while (dir_len > 1 && path[dir_len - 1] == '/') dir_len--;
    if (dir_len == 0) {
        parent = (char*)malloc(2);
        if (parent == NULL) return OS_NOMEM;
        parent[0] = '/';
        parent[1] = '\0';
    } else {
        parent = (char*)malloc(dir_len + 1);
        if (parent == NULL) return OS_NOMEM;
        memcpy(parent, path, dir_len);
        parent[dir_len] = '\0';
    }
    *out_parent = parent;
    return OS_OK;
}

/* Resolves the parent directory of path through the OS (realpath resolves
 * symlinks and ".." correctly, unlike lexical splitting). */
static int posix_resolve_parent(const char* path, char** out_dir) {
    char* parent = NULL;
    char* canon;
    int rc;

    *out_dir = NULL;
    rc = posix_parent_path(path, &parent);
    if (rc != OS_OK) return rc;
    canon = realpath(parent, NULL);
    if (canon == NULL) {
        int saved = errno;
        free(parent);
        return posix_errno_code(saved);
    }
    free(parent);
    *out_dir = canon;
    return OS_OK;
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
    if (p == NULL) return OS_INVAL;
    if (p->fd < 0) return OS_OK;   /* Already closed. */

    posix_file_unlock(file, OS_LOCK_NONE);   /* Drop any held locks. */
    int rc = posix_safe_close(p->fd);
    int saved = (rc == 0) ? 0 : errno;
    p->fd = -1;   /* Never touch the fd again, even if close failed. */
    p->lock_type = OS_LOCK_NONE;
    /* Note: the caller owns the posix_file buffer; it is not freed here. */
    return (rc == 0) ? OS_OK : posix_errno_code(saved);
}

/* Reads at the given absolute offset. Returns bytes read (0 at EOF) or a
 * negative OS_* code. Short reads only happen at end of file. */
static int posix_file_read(os_file* file, void* buf, int amount, int64_t offset) {
    posix_file* p = (posix_file*)file;
    if (p == NULL) return OS_INVAL;
    if (p->fd < 0) return OS_ERROR;
    if (buf == NULL || amount < 0 || offset < 0) return OS_INVAL;
    if (offset > INT64_MAX - (int64_t)amount) return OS_INVAL;
    if (amount == 0) return 0;

    ssize_t n = posix_pread(p->fd, buf, (size_t)amount, (off_t)offset);
    if (n < 0) return posix_errno_code(errno);
    return (int)n;
}

/* Writes at the given absolute offset; loops until all bytes are out.
 * Returns bytes written or a negative OS_* code. */
static int posix_file_write(os_file* file, const void* buf, int amount, int64_t offset) {
    posix_file* p = (posix_file*)file;
    if (p == NULL) return OS_INVAL;
    if (p->fd < 0) return OS_ERROR;
    if (buf == NULL || amount < 0 || offset < 0) return OS_INVAL;
    if (offset > INT64_MAX - (int64_t)amount) return OS_INVAL;
    if (!p->writable) return OS_READONLY;
    if (amount == 0) return 0;

    ssize_t n = posix_pwrite_full(p->fd, buf, (size_t)amount, (off_t)offset);
    if (n < 0) {
        int saved = errno;
        return posix_errno_code(saved);
    }
    return (int)n;
}

static int posix_file_truncate(os_file* file, int64_t size) {
    posix_file* p = (posix_file*)file;
    if (p == NULL) return OS_INVAL;
    if (p->fd < 0) return OS_ERROR;
    if (size < 0 || (int64_t)(off_t)size != size) return OS_INVAL;
    if (!p->writable) return OS_READONLY;
    if (posix_ftruncate_retry(p->fd, (off_t)size) != 0) {
        int saved = errno;
        return posix_errno_code(saved);
    }
    return OS_OK;
}

static int posix_file_preallocate(os_file* file, int64_t size) {
    posix_file* p = (posix_file*)file;
    struct stat st;
    if (p == NULL) return OS_INVAL;
    if (p->fd < 0) return OS_ERROR;
    if (size < 0 || (int64_t)(off_t)size != size) return OS_INVAL;
    if (!p->writable) return OS_READONLY;
    if (posix_fstat_retry(p->fd, &st) != 0) {
        int saved = errno;
        return posix_errno_code(saved);
    }
    if (size <= (int64_t)st.st_size) return OS_OK;   /* Nothing new to reserve. */
    if (os_platform_preallocate(p->fd, size) != 0) {
        int saved = errno;
        return posix_errno_code(saved);
    }
    return OS_OK;
}

static int posix_file_sync(os_file* file, int flags) {
    posix_file* p = (posix_file*)file;
    int rc;
    if (p == NULL) return OS_INVAL;
    if (p->fd < 0) return OS_ERROR;
    if (flags & ~(OS_SYNC_DATAONLY | OS_SYNC_FULL)) return OS_INVAL;
    if (!p->writable) return OS_READONLY;
    /* 0 and DATAONLY|FULL both mean FULL; FULL dominates DATAONLY. */
    if ((flags & OS_SYNC_DATAONLY) && !(flags & OS_SYNC_FULL)) {
        rc = os_platform_sync_dataonly(p->fd);
    } else {
        rc = os_platform_sync_full(p->fd);
    }
    if (rc != 0) {
        int saved = errno;
        if (saved == EINVAL) {
            /* e.g. F_FULLFSYNC unsupported on this filesystem: fall back. */
            if (posix_fsync_retry(p->fd) == 0) return OS_OK;
            saved = errno;
        }
        return posix_errno_code(saved);
    }
    return OS_OK;
}

static int posix_file_file_size(os_file* file, int64_t* out_size) {
    posix_file* p = (posix_file*)file;
    struct stat st;
    if (p == NULL) return OS_INVAL;
    if (p->fd < 0) return OS_ERROR;
    if (out_size == NULL) return OS_INVAL;
    if (posix_fstat_retry(p->fd, &st) != 0) {
        int saved = errno;
        return posix_errno_code(saved);
    }
    *out_size = (int64_t)st.st_size;
    return OS_OK;
}

static int posix_file_file_info(os_file* file, os_file_info* out_info) {
    posix_file* p = (posix_file*)file;
    struct stat st;
    if (p == NULL) return OS_INVAL;
    if (p->fd < 0) return OS_ERROR;
    if (out_info == NULL) return OS_INVAL;
    if (posix_fstat_retry(p->fd, &st) != 0) {
        int saved = errno;
        return posix_errno_code(saved);
    }
    posix_fill_file_info(&st, out_info);
    return OS_OK;
}

/* Releases every lock range used by this backend. Idempotent: unlocking a
 * range that is not held succeeds. All ranges are attempted; returns the
 * first non-OK OS_* code (OS_OK only if every release succeeded). */
static int posix_unlock_all_locks(posix_file* p) {
    int rc_pending = posix_unlock_region(p, (off_t)OS_LOCK_PENDING_BYTE, 1);
    int rc_reserved = posix_unlock_region(p, (off_t)OS_LOCK_RESERVED_BYTE, 1);
    int rc_shared = posix_unlock_region(p, (off_t)OS_LOCK_SHARED_FIRST,
                                        (off_t)OS_LOCK_SHARED_SIZE);
    if (rc_pending != OS_OK) return rc_pending;
    if (rc_reserved != OS_OK) return rc_reserved;
    return rc_shared;
}

/* Acquires lock_type on top of the currently held level (SQLite-style ladder:
 * SHARED -> RESERVED -> PENDING -> EXCLUSIVE, each step requires the one below).
 * Returns OS_OK, OS_BUSY on contention, a mapped OS_* error on OS failure,
 * OS_ERROR on ladder misuse, or OS_INVAL for an invalid level. */
static int posix_file_lock(os_file* file, int lock_type) {
    posix_file* p = (posix_file*)file;
    int rc;
    if (p == NULL) return OS_INVAL;
    if (p->fd < 0) return OS_ERROR;
    if (lock_type <= OS_LOCK_NONE || lock_type > OS_LOCK_EXCLUSIVE) return OS_INVAL;
    if (p->lock_type >= lock_type) return OS_OK;   /* Already held. */

    switch (lock_type) {
        case OS_LOCK_SHARED:
            /* Probe the pending byte first: PENDING and EXCLUSIVE holders
             * keep a write lock on it, so this fails fast instead of
             * blocking, preventing readers from starving a writer that is
             * waiting to upgrade. */
            rc = posix_lock_region(p, (off_t)OS_LOCK_PENDING_BYTE, 1,
                                   F_RDLCK, 0);
            if (rc != OS_OK) return rc;
            /* Wait out any EXCLUSIVE holder of the region. */
            rc = posix_lock_region(p, (off_t)OS_LOCK_SHARED_FIRST,
                                   (off_t)OS_LOCK_SHARED_SIZE, F_RDLCK,
                                   POSIX_LOCK_TIMEOUT_MS);
            if (rc != OS_OK) {
                int cleanup_rc = posix_unlock_region(p, (off_t)OS_LOCK_PENDING_BYTE, 1);
                if (cleanup_rc != OS_OK) return OS_ERROR;
                return rc;
            }
            /* Probe released; the region read lock now protects us. */
            rc = posix_unlock_region(p, (off_t)OS_LOCK_PENDING_BYTE, 1);
            if (rc != OS_OK) {
                /* Drop the region lock so we never report success while a
                 * stray probe/region lock remains held. */
                (void)posix_unlock_region(p, (off_t)OS_LOCK_SHARED_FIRST,
                                          (off_t)OS_LOCK_SHARED_SIZE);
                return OS_ERROR;
            }
            p->lock_type = OS_LOCK_SHARED;
            return OS_OK;

        case OS_LOCK_RESERVED:
            if (p->lock_type != OS_LOCK_SHARED) return OS_ERROR;
            rc = posix_lock_region(p, (off_t)OS_LOCK_RESERVED_BYTE, 1, F_WRLCK, 0);
            if (rc != OS_OK) return rc;   /* OS_BUSY or mapped failure */
            p->lock_type = OS_LOCK_RESERVED;
            return OS_OK;

        case OS_LOCK_PENDING:
            if (p->lock_type < OS_LOCK_RESERVED) return OS_ERROR;
            rc = posix_lock_region(p, (off_t)OS_LOCK_PENDING_BYTE, 1, F_WRLCK, 0);
            if (rc != OS_OK) return rc;   /* OS_BUSY or mapped failure */
            p->lock_type = OS_LOCK_PENDING;
            return OS_OK;

        case OS_LOCK_EXCLUSIVE:
            if (p->lock_type != OS_LOCK_PENDING) return OS_ERROR;
            /* POSIX locks replace our own shared range in place: taking
             * F_WRLCK over it does not drop SHARED first. Failure leaves the
             * PENDING/RESERVED/shared locks untouched, so no rollback is
             * needed; contention is OS_BUSY and real errors are mapped. */
            rc = posix_lock_region(p, (off_t)OS_LOCK_SHARED_FIRST,
                                   (off_t)OS_LOCK_SHARED_SIZE, F_WRLCK, 0);
            if (rc != OS_OK) return rc;
            p->lock_type = OS_LOCK_EXCLUSIVE;
            return OS_OK;
    }
    return OS_ERROR;   /* Unreachable. */
}

/* Downgrades to lock_type, releasing every lock level above it.
 * unlock(NONE) always releases every range idempotently, regardless of the
 * recorded state, and only records NONE when every release succeeds.
 * Returns OS_OK, or a mapped OS_* error; a failed EXCLUSIVE->SHARED
 * re-acquire releases all ranges and returns OS_ERROR (state NONE only if
 * cleanup succeeded). */
static int posix_file_unlock(os_file* file, int lock_type) {
    posix_file* p = (posix_file*)file;
    int rc;
    if (p == NULL) return OS_INVAL;
    if (p->fd < 0) return OS_ERROR;
    if (lock_type < OS_LOCK_NONE || lock_type > OS_LOCK_EXCLUSIVE) return OS_INVAL;

    if (lock_type == OS_LOCK_NONE) {
        rc = posix_unlock_all_locks(p);
        if (rc != OS_OK) return rc;
        p->lock_type = OS_LOCK_NONE;
        return OS_OK;
    }
    if (p->lock_type == OS_LOCK_NONE || p->lock_type <= lock_type) return OS_OK;

    /* EXCLUSIVE: drop the region write lock; every lower level still holds
     * SHARED, so re-acquire our shared read lock on the way down. The result
     * is the PENDING state (region shared lock plus PENDING/RESERVED bytes). */
    if (p->lock_type == OS_LOCK_EXCLUSIVE) {
        rc = posix_unlock_region(p, (off_t)OS_LOCK_SHARED_FIRST,
                                 (off_t)OS_LOCK_SHARED_SIZE);
        if (rc != OS_OK) return rc;   /* Could not drop exclusive: unchanged. */
        rc = posix_lock_region(p, (off_t)OS_LOCK_SHARED_FIRST,
                               (off_t)OS_LOCK_SHARED_SIZE, F_RDLCK,
                               POSIX_LOCK_TIMEOUT_MS);
        if (rc != OS_OK) {
            /* Lost the region lock entirely. Release PENDING/RESERVED (and
             * any partial shared lock) before recording NONE; only record
             * NONE when the OS locks actually match it. */
            int cleanup_rc = posix_unlock_all_locks(p);
            if (cleanup_rc == OS_OK) {
                p->lock_type = OS_LOCK_NONE;
            }
            return OS_ERROR;
        }
        p->lock_type = OS_LOCK_PENDING;
        if (lock_type >= OS_LOCK_PENDING) return OS_OK;
    }

    /* Release bytes above the requested level, updating recorded state as
     * each individual OS unlock succeeds. */
    if (p->lock_type == OS_LOCK_PENDING && lock_type < OS_LOCK_PENDING) {
        rc = posix_unlock_region(p, (off_t)OS_LOCK_PENDING_BYTE, 1);
        if (rc != OS_OK) return rc;
        p->lock_type = OS_LOCK_RESERVED;
    }
    if (p->lock_type == OS_LOCK_RESERVED && lock_type < OS_LOCK_RESERVED) {
        rc = posix_unlock_region(p, (off_t)OS_LOCK_RESERVED_BYTE, 1);
        if (rc != OS_OK) return rc;
        p->lock_type = OS_LOCK_SHARED;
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
    posix_file_unlock,
    posix_file_preallocate
};

/* ---------------------------------------------------------------- vfs methods */

static void posix_file_reset(posix_file* p) {
    memset(p, 0, sizeof(*p));
    p->base.methods = &posix_io_methods;
    p->fd = -1;
    p->lock_type = OS_LOCK_NONE;
    p->use_ofd = -1;
}

void os_posix_init_file(os_file* file) {
    if (file != NULL) posix_file_reset((posix_file*)file);
}

/* Caller must provide a buffer of at least vfs->os_file_size bytes as out_file. */
static int posix_vfs_open(const os_vfs* vfs, const char* path, os_file* out_file, int flags, int* out_flags) {
    posix_file* p;
    (void)vfs;
    if (out_file != NULL) posix_file_reset((posix_file*)out_file);
    if (path == NULL || out_file == NULL) return OS_INVAL;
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
        int saved = errno;
        return (saved == EEXIST) ? OS_EXISTS : posix_errno_code(saved);
    }

    /* Directories must not pass as regular files. */
    {
        struct stat st;
        if (posix_fstat_retry(fd, &st) != 0) {
            int saved = errno;
            posix_safe_close(fd);
            return posix_errno_code(saved);
        }
        if (S_ISDIR(st.st_mode)) {
            posix_safe_close(fd);
            return OS_ISDIR;
        }
    }

    p = (posix_file*)out_file;
    p->fd = fd;
    p->writable = (flags & OS_OPEN_READWRITE) != 0;

    if (out_flags) {
        *out_flags = (flags & OS_OPEN_READWRITE) ? OS_OPEN_READWRITE : OS_OPEN_READONLY;
        if (flags & OS_OPEN_CREATE)    *out_flags |= OS_OPEN_CREATE;
        if (flags & OS_OPEN_EXCLUSIVE) *out_flags |= OS_OPEN_EXCLUSIVE;
    }
    return OS_OK;
}

static int posix_vfs_remove(const os_vfs* vfs, const char* path, int sync_dir) {
    int rc;
    if (path == NULL) return OS_INVAL;

    do {
        rc = unlink(path);
    } while (rc != 0 && errno == EINTR);
    if (rc != 0) {
        int saved = errno;
        /* unlink() on a directory reports EISDIR on Linux but EPERM on
         * macOS; normalize directory targets to OS_ISDIR on every backend. */
        if (saved == EISDIR || saved == EPERM || saved == EACCES) {
            struct stat st;
            if (posix_lstat_retry(path, &st) == 0 && S_ISDIR(st.st_mode)) {
                return OS_ISDIR;
            }
        }
        return posix_errno_code(saved);
    }

    if (sync_dir) {
        /* The unlink succeeded, but durability was requested: fsync the
         * parent directory (canonicalized through realpath) and report any
         * failure rather than claim success. */
        int s = posix_vfs_sync_parent_dir(vfs, path);
        if (s != OS_OK) return s;
    }
    return OS_OK;
}

/* Atomic rename. Flags in os.h: 0 = no-replace, REPLACE = replace existing,
 * SYNC_DIR = flush parent directory entries after success. Parent paths are
 * canonicalized before the rename when SYNC_DIR is requested so a resolution
 * error cannot leave a moved file with a failed durability step. */
static int posix_vfs_rename(const os_vfs* vfs, const char* old_path,
                            const char* new_path, int flags) {
    int replace, rc;
    char* old_dir = NULL;
    char* new_dir = NULL;

    if (old_path == NULL || new_path == NULL || old_path[0] == '\0' ||
        new_path[0] == '\0') {
        return OS_INVAL;
    }
    if (flags & ~(OS_RENAME_REPLACE | OS_RENAME_SYNC_DIR)) return OS_INVAL;
    replace = (flags & OS_RENAME_REPLACE) != 0;

    if (flags & OS_RENAME_SYNC_DIR) {
        rc = posix_resolve_parent(old_path, &old_dir);
        if (rc != OS_OK) return rc;
        rc = posix_resolve_parent(new_path, &new_dir);
        if (rc != OS_OK) {
            free(old_dir);
            return rc;
        }
    }

    rc = os_platform_rename(old_path, new_path, replace);
    if (rc != 0) {
        int saved = errno;
        if (!replace && (saved == ENOSYS || saved == EINVAL ||
                         saved == EOPNOTSUPP)) {
            /* Platform/filesystem lacks atomic no-replace: documented
             * fallback is an existence check followed by replace-rename. */
            struct stat st;
            if (posix_lstat_retry(new_path, &st) == 0) {
                free(old_dir);
                free(new_dir);
                return OS_EXISTS;
            }
            if (errno != ENOENT) {
                int probe_err = errno;
                free(old_dir);
                free(new_dir);
                return posix_errno_code(probe_err);
            }
            rc = os_platform_rename(old_path, new_path, 1);
            if (rc != 0) {
                saved = errno;
                free(old_dir);
                free(new_dir);
                return posix_errno_code(saved);
            }
        } else {
            free(old_dir);
            free(new_dir);
            return posix_errno_code(saved);
        }
    }

    if (flags & OS_RENAME_SYNC_DIR) {
        int s = posix_vfs_sync_dir(vfs, old_dir);
        if (s == OS_OK && strcmp(old_dir, new_dir) != 0) {
            s = posix_vfs_sync_dir(vfs, new_dir);
        }
        free(old_dir);
        free(new_dir);
        return s;
    }
    return OS_OK;
}

/* OS_ACCESS_EXISTS -> *out_res 1 if the path exists; READ/READWRITE check the
 * corresponding access modes (effective uid, like SQLite's eaccess). */
static int posix_vfs_access(const os_vfs* vfs, const char* path, int flags, int* out_res) {
    int mode, rc;
    (void)vfs;
    if (path == NULL || out_res == NULL) return OS_INVAL;

    switch (flags) {
        case OS_ACCESS_EXISTS:    mode = F_OK; break;
        case OS_ACCESS_READ:      mode = R_OK; break;
        case OS_ACCESS_READWRITE: mode = R_OK | W_OK; break;
        default: return OS_INVAL;
    }

    *out_res = 0;
    rc = posix_faccessat_retry(AT_FDCWD, path, mode, AT_EACCESS);
    if (rc != 0) {
        int saved = errno;
        if (saved != EACCES && saved != ENOENT && saved != ENOTDIR) {
            return posix_errno_code(saved);
        }
    }
    *out_res = (rc == 0) ? 1 : 0;
    return OS_OK;
}

/* Resolves path to an absolute canonical path. Uses realpath(3) when the
 * target exists, else a cwd-based textual normalization. Requires the full
 * result plus NUL to fit in n_out bytes; otherwise returns OS_INVAL without
 * truncating. */
static int posix_vfs_full_pathname(const os_vfs* vfs, const char* path, int n_out, char* z_out) {
    char* abs;
    (void)vfs;
    if (path == NULL || z_out == NULL || n_out <= 0) return OS_INVAL;

    abs = realpath(path, NULL);
    if (abs == NULL) {
        int saved = errno;
        if (saved != ENOENT && saved != ENOTDIR) return posix_errno_code(saved);
        abs = posix_abs_from_cwd(path);
    }
    if (abs == NULL) return OS_NOMEM;

    size_t len = strlen(abs);
    if (len >= (size_t)n_out) {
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
    if (path == NULL || out_info == NULL) return OS_INVAL;
    if (posix_stat_retry(path, &st) != 0) {
        int saved = errno;
        return posix_errno_code(saved);
    }
    posix_fill_file_info(&st, out_info);
    /* Refine writability with an actual access check: unlike st_mode it
     * consults ACLs and the effective credentials. Keep the mode-based
     * value if the check itself fails. */
    if (posix_faccessat_retry(AT_FDCWD, path, W_OK, AT_EACCESS) == 0) {
        out_info->is_readonly = 0;
    } else if (errno == EACCES || errno == EPERM || errno == EROFS) {
        out_info->is_readonly = 1;
    }
    return OS_OK;
}

static int posix_vfs_mkdir(const os_vfs* vfs, const char* path) {
    int rc;
    (void)vfs;
    if (path == NULL) return OS_INVAL;
    do {
        rc = mkdir(path, 0755);
    } while (rc != 0 && errno == EINTR);
    if (rc != 0) {
        int saved = errno;
        return posix_errno_code(saved);
    }
    return OS_OK;
}

static int posix_vfs_rmdir(const os_vfs* vfs, const char* path) {
    int rc;
    (void)vfs;
    if (path == NULL) return OS_INVAL;
    do {
        rc = rmdir(path);
    } while (rc != 0 && errno == EINTR);
    if (rc != 0) {
        int saved = errno;
        return posix_errno_code(saved);
    }
    return OS_OK;
}

/* Flush a directory fd (POSIX only; flushes directory entries). Uses the
 * platform's strongest sync hook so macOS can issue F_FULLFSYNC (with fsync
 * fallback inside the hook) while Linux uses fsync. */
static int posix_vfs_sync_dir(const os_vfs* vfs, const char* path) {
    (void)vfs;
    if (path == NULL) return OS_INVAL;

    int fd;
    do {
        fd = open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    } while (fd < 0 && errno == EINTR);
    if (fd < 0) {
        int saved = errno;
        return posix_errno_code(saved);
    }

    int rc = os_platform_sync_full(fd);
    int saved = (rc == 0) ? 0 : errno;
    posix_safe_close(fd);
    return (rc == 0) ? OS_OK : posix_errno_code(saved);
}

static int posix_vfs_sync_parent_dir(const os_vfs* vfs, const char* path) {
    char* dir = NULL;
    int rc;

    if (path == NULL || path[0] == '\0') return OS_INVAL;
    rc = posix_resolve_parent(path, &dir);
    if (rc != OS_OK) return rc;
    rc = posix_vfs_sync_dir(vfs, dir);
    free(dir);
    return rc;
}

/* ----------------------------------------------------------- platform hooks */

static int posix_vfs_randomness(const os_vfs* vfs, int n_byte, char* z_out) {
    (void)vfs;
    if (n_byte < 0 || (n_byte > 0 && z_out == NULL)) return OS_INVAL;
    if (n_byte == 0) return OS_OK;
    return os_platform_randomness(z_out, n_byte) ? OS_ERROR : OS_OK;
}

static int posix_vfs_sleep(const os_vfs* vfs, int microseconds) {
    struct timespec ts;
    (void)vfs;
    if (microseconds < 0) return OS_INVAL;

    ts.tv_sec = (time_t)(microseconds / 1000000);
    ts.tv_nsec = (long)(microseconds % 1000000) * 1000;
    if (microseconds == 0) return OS_OK;
    while (nanosleep(&ts, &ts) != 0) {
        if (errno == EINTR) continue;   /* nanosleep refilled ts with the remainder */
        return posix_errno_code(errno);
    }
    return OS_OK;
}

static int posix_vfs_current_time_ms(const os_vfs* vfs, int64_t* out_ms) {
    struct timespec ts;
    (void)vfs;
    if (out_ms == NULL) return OS_INVAL;
    if (clock_gettime(CLOCK_REALTIME, &ts) != 0) return posix_errno_code(errno);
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
    posix_vfs_rename,
    posix_vfs_access,
    posix_vfs_full_pathname,
    posix_vfs_path_info,
    posix_vfs_mkdir,
    posix_vfs_rmdir,
    posix_vfs_sync_dir,
    posix_vfs_sync_parent_dir,
    posix_vfs_randomness,
    posix_vfs_sleep,
    posix_vfs_current_time_ms
};

const os_vfs* OS_POSIX_VFS_GETTER(void) {
    return &posix_vfs_instance;
}
