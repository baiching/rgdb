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
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <unistd.h>

/* Strongest durability: full fsync (data + metadata). */
static int os_platform_sync_full(int fd) {
    return (fsync(fd) == 0) ? 0 : -1;
}

/* Data-only durability: fdatasync skips the metadata writeback when the
 * file size did not change. */
static int os_platform_sync_dataonly(int fd) {
    return (fdatasync(fd) == 0) ? 0 : -1;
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
