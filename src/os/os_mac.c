/*
 * os_mac.c - macOS / Darwin backend.
 * Defines the platform hooks required by os_posix.c, then includes it.
 * Do not compile os_posix.c directly.
 */

/* Must come before ANY system header: exposes arc4random_buf, st_mtimespec,
 * F_FULLFSYNC, O_CLOEXEC and PATH_MAX that strict -std=c11 otherwise hides. */
#ifndef _DARWIN_C_SOURCE
#define _DARWIN_C_SOURCE
#endif
#define OS_POSIX_VFS_NAME   "unix-mac"
#define OS_POSIX_VFS_GETTER os_mac_vfs
#define OS_POSIX_ST_MTIME   st_mtimespec

#include "os/os_mac.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <sys/fcntl.h>
#include <sys/random.h>
#include <sys/stat.h>

/* Strongest durability: F_FULLFSYNC asks the drive to flush its on-board
 * cache, which plain fsync(2) does not guarantee on macOS. Falls back to
 * fsync on filesystems that do not support it (EINVAL). EINTR-safe. */
static int os_platform_sync_full(int fd) {
    int rc;
    do {
        rc = fcntl(fd, F_FULLFSYNC);
    } while (rc != 0 && errno == EINTR);
    if (rc == 0) return 0;
    if (errno == EINVAL || errno == ENOTSUP || errno == ENOSYS) {
        do {
            rc = fsync(fd);
        } while (rc != 0 && errno == EINTR);
        return (rc == 0) ? 0 : -1;
    }
    return -1;
}

/* Data-only durability: plain fsync (macOS has no fdatasync), EINTR-safe. */
static int os_platform_sync_dataonly(int fd) {
    int rc;
    do {
        rc = fsync(fd);
    } while (rc != 0 && errno == EINTR);
    return (rc == 0) ? 0 : -1;
}

/* Reserves blocks beyond EOF with F_PREALLOCATE (logical size unchanged).
 * If F_PREALLOCATE is unavailable on the filesystem, falls back to
 * ftruncate(length), which extends the logical file size to length; this is
 * the documented macOS divergence in os.h. */
static int os_platform_preallocate(int fd, int64_t length) {
#if defined(F_PREALLOCATE) && defined(F_PEOFPOSMODE)
    struct fstore store;
    struct stat st;
    off_t need;
    int rc;
    do {
        rc = fstat(fd, &st);
    } while (rc != 0 && errno == EINTR);
    if (rc != 0) return -1;
    need = (off_t)length - st.st_size;
    if (need <= 0) return 0;
    memset(&store, 0, sizeof(store));
    store.fst_flags = F_ALLOCATEALL;
    store.fst_posmode = F_PEOFPOSMODE;
    store.fst_offset = 0;
    store.fst_length = need;
    do {
        rc = fcntl(fd, F_PREALLOCATE, &store);
    } while (rc != 0 && errno == EINTR);
    if (rc == 0) return 0;
    if (errno != EINVAL && errno != ENOTSUP && errno != ENOSYS) return -1;
#endif
    {
        int trc;
        do {
            trc = ftruncate(fd, (off_t)length);
        } while (trc != 0 && errno == EINTR);
        return trc;
    }
}

/* Atomic rename hook. Replace uses rename(2); no-replace uses
 * renamex_np(RENAME_EXCL) where available, else reports ENOSYS so the shared
 * body runs its documented existence-check fallback. */
static int os_platform_rename(const char* old_path, const char* new_path, int replace) {
    int rc;
    if (replace) {
        do {
            rc = rename(old_path, new_path);
        } while (rc != 0 && errno == EINTR);
        return rc;
    }
#if defined(RENAME_EXCL)
    do {
        rc = renamex_np(old_path, new_path, RENAME_EXCL);
    } while (rc != 0 && errno == EINTR);
    return rc;
#else
    (void)old_path;
    (void)new_path;
    errno = ENOSYS;
    return -1;
#endif
}

/* Fills n bytes with kernel entropy (CSPRNG, no error path). */
static int os_platform_randomness(char* buf, int n) {
    arc4random_buf(buf, (size_t)n);
    return 0;
}

/* The shared POSIX body. */
#include "os_posix.c"
