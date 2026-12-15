/*
 * test_vfs.c - portable smoke test for the os/ VFS module.
 * Includes ONLY <os/os.h>; the platform backend is selected by the build.
 *
 * Layout mirrors out/test_os_win.c, plus error-code assertions
 * (OS_NOTFOUND, OS_EXISTS, OS_READONLY) and file_info/path_info/mkdir/rmdir.
 */
#include <os/os.h>

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef _WIN32
#include <sys/wait.h>
#include <unistd.h>
#endif

static int failures = 0;

#define CHECK(cond)                                                    \
    do {                                                               \
        if (!(cond)) {                                                 \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);     \
            failures++;                                                \
        }                                                              \
    } while (0)

#define CHECK_ERR(expr, expect)                                        \
    do {                                                               \
        int _rc = (expr);                                              \
        if (_rc != (expect)) {                                         \
            printf("FAIL %s:%d: %s = %d, expected %d\n",               \
                   __FILE__, __LINE__, #expr, _rc, (expect));           \
            failures++;                                                \
        }                                                              \
    } while (0)

static void test_basic_io(const os_vfs* vfs, const char* path) {
    os_file* file = os_alloc_file(vfs);
    int flags;
    char buf[64];
    int64_t size;
    os_file_info info;

    CHECK(file != NULL);

    /* Create + write. */
    CHECK_ERR(vfs->open(vfs, path, file, OS_OPEN_CREATE | OS_OPEN_READWRITE, &flags), OS_OK);
    CHECK(flags == (OS_OPEN_CREATE | OS_OPEN_READWRITE));
    CHECK_ERR(file->methods->write(file, "hello world", 11, 0), 11);
    CHECK_ERR(file->methods->truncate(file, 5), OS_OK);
    CHECK_ERR(file->methods->file_size(file, &size), OS_OK);
    CHECK(size == 5);

    /* Read back at an offset. */
    memset(buf, 0, sizeof(buf));
    CHECK_ERR(file->methods->read(file, buf, sizeof(buf), 0), 5);
    CHECK(memcmp(buf, "hello", 5) == 0);

    /* Zero-length I/O succeeds without touching the file. */
    CHECK_ERR(file->methods->read(file, buf, 0, 0), 0);
    CHECK_ERR(file->methods->write(file, "x", 0, 0), 0);

    /* EOF read. */
    CHECK_ERR(file->methods->read(file, buf, sizeof(buf), 100), 0);

    /* file_info. */
    CHECK_ERR(file->methods->file_info(file, &info), OS_OK);
    CHECK(info.size == 5);
    CHECK(info.is_dir == 0);
    CHECK(info.is_readonly == 0);

    /* Sync. */
    CHECK_ERR(file->methods->sync(file, OS_SYNC_FULL), OS_OK);

    /* Reopen read-only and check the error surface. */
    CHECK_ERR(file->methods->close(file), OS_OK);

    CHECK_ERR(vfs->open(vfs, path, file, OS_OPEN_READONLY, &flags), OS_OK);
    CHECK(flags == OS_OPEN_READONLY);
    CHECK_ERR(file->methods->read(file, buf, 5, 0), 5);
    /* Writing / truncating through a read-only handle is OS_READONLY. */
    CHECK_ERR(file->methods->write(file, "x", 1, 0), OS_READONLY);
    CHECK_ERR(file->methods->truncate(file, 1), OS_READONLY);
    CHECK_ERR(file->methods->close(file), OS_OK);
    CHECK_ERR(file->methods->close(file), OS_OK);   /* Idempotent. */
    CHECK_ERR(file->methods->read(file, buf, 1, 0), OS_ERROR);

    /* Open flag combinations are validated identically on every backend. */
    CHECK_ERR(vfs->open(vfs, path, file, 0, &flags), OS_INVAL);
    CHECK_ERR(vfs->open(vfs, path, file, OS_OPEN_READONLY | OS_OPEN_READWRITE, &flags), OS_INVAL);
    CHECK_ERR(vfs->open(vfs, path, file, OS_OPEN_READONLY | OS_OPEN_EXCLUSIVE, &flags), OS_INVAL);

    /* Open of a missing file must fail. */
    CHECK_ERR(vfs->open(vfs, "definitely_missing_file_xyz", file, OS_OPEN_READONLY, &flags),
              OS_NOTFOUND);

    os_free_file(file);
}

#ifdef _WIN32
/* Windows range locks belong to the HANDLE, so two handles in one process
 * contend with each other and the full ladder is testable in-process. */
static void test_two_handles(const os_vfs* vfs, const char* path) {
    os_file* a = os_alloc_file(vfs);
    os_file* b = os_alloc_file(vfs);
    int flags;

    CHECK_ERR(vfs->open(vfs, path, a, OS_OPEN_CREATE | OS_OPEN_READWRITE, &flags), OS_OK);
    CHECK_ERR(vfs->open(vfs, path, b, OS_OPEN_READWRITE, &flags), OS_OK);

    /* Lock ladder: SHARED ok, RESERVED needs SHARED, another RESERVED busy. */
    CHECK_ERR(a->methods->lock(a, OS_LOCK_SHARED), OS_OK);
    CHECK_ERR(a->methods->lock(a, OS_LOCK_RESERVED), OS_OK);
    CHECK_ERR(b->methods->lock(b, OS_LOCK_SHARED), OS_OK);
    CHECK_ERR(b->methods->lock(b, OS_LOCK_RESERVED), OS_BUSY);

    /* Pending, then exclusive must wait for b's shared lock. */
    CHECK_ERR(a->methods->lock(a, OS_LOCK_PENDING), OS_OK);
    CHECK_ERR(a->methods->lock(a, OS_LOCK_EXCLUSIVE), OS_BUSY);
    CHECK_ERR(b->methods->unlock(b, OS_LOCK_NONE), OS_OK);
    CHECK_ERR(a->methods->lock(a, OS_LOCK_EXCLUSIVE), OS_OK);

    /* Downgrade to SHARED, then release everything. */
    CHECK_ERR(a->methods->unlock(a, OS_LOCK_SHARED), OS_OK);
    CHECK_ERR(b->methods->lock(b, OS_LOCK_SHARED), OS_OK);
    CHECK_ERR(a->methods->unlock(a, OS_LOCK_NONE), OS_OK);
    CHECK_ERR(b->methods->unlock(b, OS_LOCK_NONE), OS_OK);

    CHECK_ERR(a->methods->close(a), OS_OK);
    CHECK_ERR(b->methods->close(b), OS_OK);
    os_free_file(a);
    os_free_file(b);
}
#else
/* POSIX fcntl locks belong to the PROCESS, so handles within one process
 * never contend (documented in src/os/os_posix.c). The interesting case is
 * cross-process contention: exercise it with fork(). The child runs its own
 * assertions and exits with its failure count; the parent checks the status. */
static void test_posix_cross_process(const os_vfs* vfs, const char* path) {
    os_file* a = os_alloc_file(vfs);
    int flags;

    CHECK_ERR(vfs->open(vfs, path, a, OS_OPEN_CREATE | OS_OPEN_READWRITE, &flags), OS_OK);
    CHECK_ERR(a->methods->lock(a, OS_LOCK_SHARED), OS_OK);
    CHECK_ERR(a->methods->lock(a, OS_LOCK_RESERVED), OS_OK);

    fflush(stdout);   /* So the forked child does not replay buffered output. */
    pid_t pid = fork();
    if (pid == 0) {
        /* Child: fresh handle, its own lock state. */
        int child_failures = 0;
        os_file* b = os_alloc_file(vfs);
        if (b == NULL) _exit(1);
        if (vfs->open(vfs, path, b, OS_OPEN_READWRITE, &flags) != OS_OK) _exit(1);

        /* SHARED coexists with the parent's shared locks. */
        if (b->methods->lock(b, OS_LOCK_SHARED) != OS_OK) child_failures++;
        /* RESERVED is held by the parent -> busy. */
        if (b->methods->lock(b, OS_LOCK_RESERVED) != OS_BUSY) child_failures++;
        /* Ladder misuse: PENDING requires RESERVED. */
        if (b->methods->lock(b, OS_LOCK_PENDING) != OS_ERROR) child_failures++;

        if (b->methods->unlock(b, OS_LOCK_NONE) != OS_OK) child_failures++;
        _exit(child_failures == 0 ? 0 : 1);
    }

    /* Parent: wait for the child, then continue the ladder. */
    {
        int status = 0;
        CHECK(waitpid(pid, &status, 0) == pid);
        CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    }

    /* Drop everything, then walk the full ladder to EXCLUSIVE. The child is
     * gone so nothing contests it now. */
    CHECK_ERR(a->methods->unlock(a, OS_LOCK_NONE), OS_OK);
    CHECK_ERR(a->methods->lock(a, OS_LOCK_SHARED), OS_OK);
    CHECK_ERR(a->methods->lock(a, OS_LOCK_RESERVED), OS_OK);
    CHECK_ERR(a->methods->lock(a, OS_LOCK_PENDING), OS_OK);
    CHECK_ERR(a->methods->lock(a, OS_LOCK_EXCLUSIVE), OS_OK);
    CHECK_ERR(a->methods->unlock(a, OS_LOCK_NONE), OS_OK);
    CHECK_ERR(a->methods->close(a), OS_OK);
    os_free_file(a);
}
#endif

static void test_paths_and_dirs(const os_vfs* vfs, const char* tmp_dir) {
    char full[512];
    os_file_info info;
    int res;
    int res_flags_dummy;

    /* full_pathname resolves relative paths and truncates safely. */
    CHECK_ERR(vfs->full_pathname(vfs, "relative/path.txt", (int)sizeof(full), full), OS_OK);
    CHECK(full[0] != '\0');
    CHECK_ERR(vfs->full_pathname(vfs, "some/path", 2, full), OS_INVAL);

    /* Absolute (even nonexistent) paths must not get a cwd prepended. */
    {
        const char* abs_missing =
#if defined(_WIN32)
            "C:\\definitely_missing_dir\\child";
#else
            "/definitely_missing_dir/child";
#endif
        CHECK_ERR(vfs->full_pathname(vfs, abs_missing, (int)sizeof(full), full), OS_OK);
        CHECK(full[0] != '\0');
    }

    /* Opening a directory as a file must fail. */
    {
        os_file* f = os_alloc_file(vfs);
        CHECK(f != NULL);
        CHECK(vfs->open(vfs, tmp_dir, f, OS_OPEN_READONLY, &res_flags_dummy) < 0);
        os_free_file(f);
    }

    /* path_info on the temp dir. */
    CHECK_ERR(vfs->path_info(vfs, tmp_dir, &info), OS_OK);
    CHECK(info.is_dir == 1);

    /* mkdir / rmdir round-trip. */
    CHECK_ERR(vfs->mkdir(vfs, "test_vfs_dir_tmp"), OS_OK);
    CHECK_ERR(vfs->mkdir(vfs, "test_vfs_dir_tmp"), OS_EXISTS);
    CHECK_ERR(vfs->path_info(vfs, "test_vfs_dir_tmp", &info), OS_OK);
    CHECK(info.is_dir == 1);
    CHECK_ERR(vfs->rmdir(vfs, "test_vfs_dir_tmp"), OS_OK);
    CHECK_ERR(vfs->access(vfs, "test_vfs_dir_tmp", OS_ACCESS_EXISTS, &res), OS_OK);
    CHECK(res == 0);

    /* access on a missing file. */
    CHECK_ERR(vfs->access(vfs, "definitely_missing_file_xyz", OS_ACCESS_EXISTS, &res), OS_OK);
    CHECK(res == 0);
}

static void test_remove(const os_vfs* vfs, const char* path) {
    os_file* file = os_alloc_file(vfs);
    int flags;
    int res;

    CHECK_ERR(vfs->open(vfs, path, file, OS_OPEN_CREATE | OS_OPEN_READWRITE, &flags), OS_OK);
    CHECK_ERR(file->methods->close(file), OS_OK);
    CHECK_ERR(vfs->access(vfs, path, OS_ACCESS_EXISTS, &res), OS_OK);
    CHECK(res == 1);
    CHECK_ERR(vfs->remove(vfs, path, 1), OS_OK);
    CHECK_ERR(vfs->access(vfs, path, OS_ACCESS_EXISTS, &res), OS_OK);
    CHECK(res == 0);
    os_free_file(file);
}

int main(void) {
    const os_vfs* vfs = os_default_vfs();
    os_file* file;
    os_file_info info;
    char path[128];
    int64_t now;
    int flags;

    CHECK(vfs != NULL);
    CHECK(vfs->name != NULL);
#if defined(_WIN32)
    CHECK(strcmp(vfs->name, "win32") == 0);
#elif defined(__APPLE__)
    CHECK(strcmp(vfs->name, "unix-mac") == 0);
#else
    CHECK(strcmp(vfs->name, "unix-linux") == 0);
#endif
    printf("vfs: %s\n", vfs->name);

    /* Time + sleep. */
    CHECK_ERR(vfs->current_time_ms(vfs, &now), OS_OK);
    CHECK(now > 1000000000000LL);   /* Sanity: past 2001-09-09. */
    CHECK_ERR(vfs->sleep(vfs, 1000000), OS_OK);   /* 1000000us = 1s. */
    {
        int64_t later;
        CHECK_ERR(vfs->current_time_ms(vfs, &later), OS_OK);
        CHECK(later >= now + 900);
    }

    /* Randomness. */
    {
        char rnd[32];
        memset(rnd, 0, sizeof(rnd));
        CHECK_ERR(vfs->randomness(vfs, (int)sizeof(rnd), rnd), OS_OK);
        /* Not all zero (overwhelmingly unlikely for real entropy). */
        {
            int i, allzero = 1;
            for (i = 0; i < (int)sizeof(rnd); i++) {
                if (rnd[i] != 0) { allzero = 0; break; }
            }
            CHECK(!allzero);
        }
    }

    /* Locate a writable scratch directory. */
    file = os_alloc_file(vfs);
    if (vfs->path_info(vfs, ".", &info) != OS_OK) {
        printf("FAIL: cannot stat .\n");
        return 1;
    }
    snprintf(path, sizeof(path), "test_vfs_file.dat");
    (void)flags;

    test_basic_io(vfs, path);
#ifdef _WIN32
    test_two_handles(vfs, path);
#else
    test_posix_cross_process(vfs, path);
#endif
    test_paths_and_dirs(vfs, ".");
    test_remove(vfs, path);
    os_free_file(file);

    if (failures == 0) {
        printf("ALL TESTS PASSED\n");
        return 0;
    }
    printf("%d FAILURES\n", failures);
    return 1;
}
