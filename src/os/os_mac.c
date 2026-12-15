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
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <sys/random.h>

/* Strongest durability: F_FULLFSYNC asks the drive to flush its on-board
 * cache, which plain fsync(2) does not guarantee on macOS. Falls back to
 * fsync on filesystems that do not support it (EINVAL). */
static int os_platform_sync_full(int fd) {
    if (fcntl(fd, F_FULLFSYNC) == 0) return 0;
    if (errno == EINVAL) return (fsync(fd) == 0) ? 0 : -1;
    return -1;
}

/* Data-only durability: plain fsync (macOS has no fdatasync). */
static int os_platform_sync_dataonly(int fd) {
    return (fsync(fd) == 0) ? 0 : -1;
}

/* Fills n bytes with kernel entropy (CSPRNG, no error path). */
static int os_platform_randomness(char* buf, int n) {
    arc4random_buf(buf, (size_t)n);
    return 0;
}

/* The shared POSIX body. */
#include "os_posix.c"
