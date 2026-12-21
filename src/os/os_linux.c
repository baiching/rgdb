/*
 * os_linux.c - Linux backend.
 * Defines the platform hooks required by os_posix.c, then includes it.
 * Do not compile os_posix.c directly.
 */

/* Must come before ANY system header: exposes pread/pwrite, fdatasync,
 * getrandom, nanosleep, strtok_r, O_CLOEXEC, st_mtim and PATH_MAX that
 * strict -std=c11 otherwise hides. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#define OS_POSIX_USE_OFD    1   /* OFD locks: per-open(), like Win32 handles */
#define OS_POSIX_VFS_NAME   "unix-linux"
#define OS_POSIX_VFS_GETTER os_linux_vfs
#define OS_POSIX_ST_MTIME   st_mtim

#include "os/os_linux.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <unistd.h>

/* Strongest durability: full fsync (data + metadata), EINTR-safe. */
static int os_platform_sync_full(int fd) {
    int rc;
    do {
        rc = fsync(fd);
    } while (rc != 0 && errno == EINTR);
    return (rc == 0) ? 0 : -1;
}

/* Data-only durability: fdatasync skips the metadata writeback when the
 * file size did not change. EINTR-safe. */
static int os_platform_sync_dataonly(int fd) {
    int rc;
    do {
        rc = fdatasync(fd);
    } while (rc != 0 && errno == EINTR);
    return (rc == 0) ? 0 : -1;
}

/* Reserves blocks for [0,length) without changing logical file size using
 * fallocate(FALLOC_FL_KEEP_SIZE). On filesystems/kernels without fallocate,
 * falls back to posix_fallocate() and restores the original logical size.
 * If neither is supported by the filesystem (e.g. some 9p/drvfs/network
 * mounts), returns -1 with errno mapped to OS_ERROR; logical size is kept
 * unchanged. */
static int os_platform_preallocate(int fd, int64_t length) {
    int rc;
    struct stat st;
    off_t orig_size;
#if defined(FALLOC_FL_KEEP_SIZE)
    do {
        rc = fallocate(fd, FALLOC_FL_KEEP_SIZE, 0, (off_t)length);
    } while (rc != 0 && errno == EINTR);
    if (rc == 0) return 0;
    if (errno != EOPNOTSUPP && errno != ENOSYS && errno != EINVAL) return -1;
#else
    (void)rc;
#endif
    do {
        rc = fstat(fd, &st);
    } while (rc != 0 && errno == EINTR);
    if (rc != 0) return -1;
    orig_size = st.st_size;
    do {
        rc = posix_fallocate(fd, 0, (off_t)length);
    } while (rc == EINTR);
    if (rc != 0) {
        int saved_err = rc;
        int trc;
        do {
            trc = ftruncate(fd, orig_size);
        } while (trc != 0 && errno == EINTR);
        /* EINVAL here means the filesystem rejects preallocation, not that
         * the caller passed an invalid argument (validated in the shared
         * body); report it as an unsupported-filesystem OS_ERROR. */
        if (saved_err == EINVAL) saved_err = EOPNOTSUPP;
        errno = saved_err;
        return -1;
    }
    if (orig_size < (off_t)length) {
        int trc;
        do {
            trc = ftruncate(fd, orig_size);
        } while (trc != 0 && errno == EINTR);
        if (trc != 0) return -1;
    }
    return 0;
}

/* Atomic rename hook. Replace uses rename(2); no-replace uses
 * renameat2(RENAME_NOREPLACE) when the kernel/filesystem supports it, else
 * returns ENOSYS/EINVAL/EOPNOTSUPP so the shared body can run its documented
 * existence-check fallback. */
static int os_platform_rename(const char* old_path, const char* new_path, int replace) {
    int rc;
    if (replace) {
        do {
            rc = rename(old_path, new_path);
        } while (rc != 0 && errno == EINTR);
        return rc;
    }
#if defined(RENAME_NOREPLACE)
    do {
        rc = renameat2(AT_FDCWD, old_path, AT_FDCWD, new_path, RENAME_NOREPLACE);
    } while (rc != 0 && errno == EINTR);
    return rc;
#else
    (void)old_path;
    (void)new_path;
    errno = ENOSYS;
    return -1;
#endif
}

/* Fills n bytes with kernel entropy: getrandom(2), falling back to
 * /dev/urandom for old kernels. Returns 0 on success, -1 on failure. */
static int os_platform_randomness(char* buf, int n) {
    char* z = buf;
    int left = n;

    while (left > 0) {
        ssize_t k = getrandom(z, (size_t)left, 0);
        if (k > 0) {
            z += k;
            left -= (int)k;
            continue;
        }
        if (k < 0 && (errno == EINTR || errno == EAGAIN)) continue;
        break;   /* ENOSYS / other: fall through to /dev/urandom. */
    }

    if (left > 0) {
        int fd;
        do {
            fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
        } while (fd < 0 && errno == EINTR);
        if (fd < 0) return -1;

        while (left > 0) {
            ssize_t k = read(fd, z, (size_t)left);
            if (k > 0) {
                z += k;
                left -= (int)k;
            } else if (k < 0 && errno == EINTR) {
                continue;
            } else {
                close(fd);
                return -1;
            }
        }
        close(fd);
    }
    return 0;
}

/* The shared POSIX body. */
#include "os_posix.c"
