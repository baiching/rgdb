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

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <sys/stat.h>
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

    /* Sync: 0 means FULL, FULL dominates DATAONLY, unknown bits are OS_INVAL. */
    CHECK_ERR(file->methods->sync(file, OS_SYNC_FULL), OS_OK);
    CHECK_ERR(file->methods->sync(file, 0), OS_OK);
    CHECK_ERR(file->methods->sync(file, OS_SYNC_DATAONLY), OS_OK);
    CHECK_ERR(file->methods->sync(file, OS_SYNC_DATAONLY | OS_SYNC_FULL), OS_OK);
    CHECK_ERR(file->methods->sync(file, 0x04), OS_INVAL);
    CHECK_ERR(file->methods->sync(file, OS_SYNC_FULL | 0x40), OS_INVAL);

    /* Reopen read-only and check the error surface. */
    CHECK_ERR(file->methods->close(file), OS_OK);

    CHECK_ERR(vfs->open(vfs, path, file, OS_OPEN_READONLY, &flags), OS_OK);
    CHECK(flags == OS_OPEN_READONLY);
    CHECK_ERR(file->methods->read(file, buf, 5, 0), 5);
    /* Writing / truncating / syncing through a read-only handle is OS_READONLY. */
    CHECK_ERR(file->methods->write(file, "x", 1, 0), OS_READONLY);
    CHECK_ERR(file->methods->truncate(file, 1), OS_READONLY);
    CHECK_ERR(file->methods->sync(file, OS_SYNC_FULL), OS_READONLY);
    CHECK_ERR(file->methods->sync(file, OS_SYNC_DATAONLY), OS_READONLY);
    CHECK_ERR(file->methods->sync(file, 0), OS_READONLY);
    /* Invalid flag bits are OS_INVAL even on a read-only handle. */
    CHECK_ERR(file->methods->sync(file, 0x04), OS_INVAL);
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

    /* A regular file in a path component is OS_NOTDIR on every backend. */
    {
        char child[256];
        snprintf(child, sizeof(child), "%s/child", path);
        CHECK_ERR(vfs->open(vfs, child, file, OS_OPEN_READONLY, &flags), OS_NOTDIR);
        CHECK_ERR(vfs->mkdir(vfs, child), OS_NOTDIR);
        CHECK_ERR(vfs->path_info(vfs, child, &info), OS_NOTDIR);
    }

#ifdef _WIN32
    /* Windows converts UTF-8 paths; malformed input must be OS_INVAL, not NOMEM. */
    {
        const char bad_path[] = { (char)-1, '\0' };   /* Raw byte 0xFF. */
        CHECK_ERR(vfs->open(vfs, bad_path, file, OS_OPEN_READONLY, &flags), OS_INVAL);
        CHECK_ERR(vfs->path_info(vfs, bad_path, &info), OS_INVAL);
        CHECK_ERR(vfs->mkdir(vfs, bad_path), OS_INVAL);
        CHECK_ERR(vfs->sync_dir(vfs, bad_path), OS_INVAL);
    }
#endif

    /* A fresh handle is a safe closed handle, even after a failed open. */
    {
        os_file* fresh = os_alloc_file(vfs);
        CHECK(fresh != NULL);
        CHECK(fresh->methods != NULL);
        CHECK_ERR(fresh->methods->read(fresh, buf, 1, 0), OS_ERROR);
        CHECK_ERR(fresh->methods->lock(fresh, OS_LOCK_SHARED), OS_ERROR);
        CHECK_ERR(fresh->methods->close(fresh), OS_OK);
        CHECK_ERR(vfs->open(vfs, "definitely_missing_file_xyz", fresh,
                            OS_OPEN_READONLY, &flags), OS_NOTFOUND);
        CHECK_ERR(fresh->methods->close(fresh), OS_OK);
        os_free_file(fresh);
    }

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

    /* Pending, then exclusive must wait for b's shared lock. The failed
     * upgrade leaves a at PENDING; b can release and a retries cleanly. */
    CHECK_ERR(a->methods->lock(a, OS_LOCK_PENDING), OS_OK);
    CHECK_ERR(a->methods->lock(a, OS_LOCK_EXCLUSIVE), OS_BUSY);
    CHECK_ERR(b->methods->unlock(b, OS_LOCK_NONE), OS_OK);
    CHECK_ERR(a->methods->lock(a, OS_LOCK_EXCLUSIVE), OS_OK);

    /* While a is exclusive, b cannot acquire SHARED. */
    CHECK_ERR(b->methods->lock(b, OS_LOCK_SHARED), OS_BUSY);

    /* Downgrade to PENDING: PENDING byte blocks new SHARED readers. */
    CHECK_ERR(a->methods->unlock(a, OS_LOCK_PENDING), OS_OK);
    CHECK_ERR(b->methods->lock(b, OS_LOCK_SHARED), OS_BUSY);

    /* unlock(NONE) releases PENDING/RESERVED/shared and is idempotent. */
    CHECK_ERR(a->methods->unlock(a, OS_LOCK_NONE), OS_OK);
    CHECK_ERR(a->methods->unlock(a, OS_LOCK_NONE), OS_OK);
    CHECK_ERR(b->methods->lock(b, OS_LOCK_SHARED), OS_OK);
    CHECK_ERR(b->methods->unlock(b, OS_LOCK_NONE), OS_OK);
    CHECK_ERR(b->methods->unlock(b, OS_LOCK_NONE), OS_OK);

    /* Cleanup recovered the handle: full ladder works after failed paths. */
    CHECK_ERR(a->methods->lock(a, OS_LOCK_SHARED), OS_OK);
    CHECK_ERR(a->methods->lock(a, OS_LOCK_RESERVED), OS_OK);
    CHECK_ERR(a->methods->lock(a, OS_LOCK_PENDING), OS_OK);
    CHECK_ERR(a->methods->lock(a, OS_LOCK_EXCLUSIVE), OS_OK);
    CHECK_ERR(b->methods->lock(b, OS_LOCK_SHARED), OS_BUSY);
    CHECK_ERR(a->methods->unlock(a, OS_LOCK_NONE), OS_OK);
    CHECK_ERR(a->methods->unlock(a, OS_LOCK_NONE), OS_OK);
    CHECK_ERR(b->methods->lock(b, OS_LOCK_SHARED), OS_OK);
    CHECK_ERR(b->methods->unlock(b, OS_LOCK_NONE), OS_OK);

    CHECK_ERR(a->methods->close(a), OS_OK);
    CHECK_ERR(b->methods->close(b), OS_OK);
    os_free_file(a);
    os_free_file(b);
}

static void check_all_locks_released(os_file* probe) {
    CHECK_ERR(probe->methods->lock(probe, OS_LOCK_SHARED), OS_OK);
    CHECK_ERR(probe->methods->lock(probe, OS_LOCK_RESERVED), OS_OK);
    CHECK_ERR(probe->methods->lock(probe, OS_LOCK_PENDING), OS_OK);
    CHECK_ERR(probe->methods->lock(probe, OS_LOCK_EXCLUSIVE), OS_OK);
    CHECK_ERR(probe->methods->unlock(probe, OS_LOCK_NONE), OS_OK);
}

static void test_lock_adversarial(const os_vfs* vfs, const char* suffix) {
    char path[256];
    os_file* a = os_alloc_file(vfs);
    os_file* b = os_alloc_file(vfs);
    os_file* c = os_alloc_file(vfs);
    int flags;
    int64_t size = -1;

    snprintf(path, sizeof(path), "test_vfs_%s_adv.lock", suffix);
    CHECK(a != NULL);
    CHECK(b != NULL);
    CHECK(c != NULL);
    CHECK_ERR(vfs->open(vfs, path, a, OS_OPEN_CREATE | OS_OPEN_READWRITE, &flags), OS_OK);
    CHECK_ERR(vfs->open(vfs, path, b, OS_OPEN_READWRITE, &flags), OS_OK);
    CHECK_ERR(vfs->open(vfs, path, c, OS_OPEN_READWRITE, &flags), OS_OK);

    /* unlock(NONE) from every held level must release every OS range. */
    CHECK_ERR(a->methods->lock(a, OS_LOCK_SHARED), OS_OK);
    CHECK_ERR(a->methods->unlock(a, OS_LOCK_NONE), OS_OK);
    check_all_locks_released(b);

    CHECK_ERR(a->methods->lock(a, OS_LOCK_SHARED), OS_OK);
    CHECK_ERR(a->methods->lock(a, OS_LOCK_RESERVED), OS_OK);
    CHECK_ERR(a->methods->unlock(a, OS_LOCK_NONE), OS_OK);
    check_all_locks_released(b);

    CHECK_ERR(a->methods->lock(a, OS_LOCK_SHARED), OS_OK);
    CHECK_ERR(a->methods->lock(a, OS_LOCK_RESERVED), OS_OK);
    CHECK_ERR(a->methods->lock(a, OS_LOCK_PENDING), OS_OK);
    CHECK_ERR(a->methods->unlock(a, OS_LOCK_NONE), OS_OK);
    check_all_locks_released(b);

    CHECK_ERR(a->methods->lock(a, OS_LOCK_SHARED), OS_OK);
    CHECK_ERR(a->methods->lock(a, OS_LOCK_RESERVED), OS_OK);
    CHECK_ERR(a->methods->lock(a, OS_LOCK_PENDING), OS_OK);
    CHECK_ERR(a->methods->lock(a, OS_LOCK_EXCLUSIVE), OS_OK);
    CHECK_ERR(a->methods->unlock(a, OS_LOCK_NONE), OS_OK);
    check_all_locks_released(b);
    CHECK_ERR(a->methods->unlock(a, OS_LOCK_NONE), OS_OK);
    check_all_locks_released(b);

    /* Walk EXCLUSIVE -> PENDING -> RESERVED -> SHARED with an observer. */
    CHECK_ERR(a->methods->lock(a, OS_LOCK_SHARED), OS_OK);
    CHECK_ERR(a->methods->lock(a, OS_LOCK_RESERVED), OS_OK);
    CHECK_ERR(a->methods->lock(a, OS_LOCK_PENDING), OS_OK);
    CHECK_ERR(a->methods->lock(a, OS_LOCK_EXCLUSIVE), OS_OK);
    CHECK_ERR(b->methods->lock(b, OS_LOCK_SHARED), OS_BUSY);
    CHECK_ERR(a->methods->unlock(a, OS_LOCK_PENDING), OS_OK);
    CHECK_ERR(b->methods->lock(b, OS_LOCK_SHARED), OS_BUSY);
    CHECK_ERR(a->methods->unlock(a, OS_LOCK_PENDING), OS_OK);   /* no-op keeps PENDING */
    CHECK_ERR(b->methods->lock(b, OS_LOCK_SHARED), OS_BUSY);
    CHECK_ERR(a->methods->unlock(a, OS_LOCK_RESERVED), OS_OK);  /* PENDING -> RESERVED */
    CHECK_ERR(b->methods->lock(b, OS_LOCK_SHARED), OS_OK);
    CHECK_ERR(b->methods->lock(b, OS_LOCK_RESERVED), OS_BUSY);  /* a still holds RESERVED */
    CHECK_ERR(a->methods->unlock(a, OS_LOCK_RESERVED), OS_OK);  /* no-op keeps RESERVED */
    CHECK_ERR(b->methods->lock(b, OS_LOCK_RESERVED), OS_BUSY);
    CHECK_ERR(a->methods->unlock(a, OS_LOCK_SHARED), OS_OK);    /* RESERVED -> SHARED */
    CHECK_ERR(b->methods->lock(b, OS_LOCK_RESERVED), OS_OK);
    CHECK_ERR(b->methods->lock(b, OS_LOCK_PENDING), OS_OK);
    CHECK_ERR(b->methods->lock(b, OS_LOCK_EXCLUSIVE), OS_BUSY); /* a's SHARED blocks */
    CHECK_ERR(a->methods->unlock(a, OS_LOCK_SHARED), OS_OK);    /* no-op keeps SHARED */
    CHECK_ERR(b->methods->lock(b, OS_LOCK_EXCLUSIVE), OS_BUSY);
    CHECK_ERR(a->methods->unlock(a, OS_LOCK_NONE), OS_OK);
    CHECK_ERR(b->methods->lock(b, OS_LOCK_EXCLUSIVE), OS_OK);   /* b stayed PENDING */
    CHECK_ERR(b->methods->unlock(b, OS_LOCK_NONE), OS_OK);

    /* Failed EXCLUSIVE upgrade keeps PENDING/RESERVED/SHARED intact. */
    CHECK_ERR(a->methods->lock(a, OS_LOCK_SHARED), OS_OK);
    CHECK_ERR(b->methods->lock(b, OS_LOCK_SHARED), OS_OK);
    CHECK_ERR(a->methods->lock(a, OS_LOCK_RESERVED), OS_OK);
    CHECK_ERR(a->methods->lock(a, OS_LOCK_PENDING), OS_OK);
    CHECK_ERR(a->methods->lock(a, OS_LOCK_EXCLUSIVE), OS_BUSY);
    CHECK_ERR(c->methods->lock(c, OS_LOCK_SHARED), OS_BUSY);    /* PENDING preserved */
    CHECK_ERR(a->methods->unlock(a, OS_LOCK_RESERVED), OS_OK);  /* PENDING -> RESERVED */
    CHECK_ERR(b->methods->lock(b, OS_LOCK_RESERVED), OS_BUSY);  /* b kept SHARED; a reserved */
    CHECK_ERR(c->methods->lock(c, OS_LOCK_SHARED), OS_OK);      /* pending byte released */
    CHECK_ERR(c->methods->unlock(c, OS_LOCK_NONE), OS_OK);
    CHECK_ERR(a->methods->lock(a, OS_LOCK_PENDING), OS_OK);     /* re-upgrade after downgrade */
    CHECK_ERR(a->methods->lock(a, OS_LOCK_EXCLUSIVE), OS_BUSY);
    CHECK_ERR(b->methods->unlock(b, OS_LOCK_NONE), OS_OK);
    CHECK_ERR(a->methods->lock(a, OS_LOCK_EXCLUSIVE), OS_OK);
    CHECK_ERR(a->methods->unlock(a, OS_LOCK_NONE), OS_OK);
    check_all_locks_released(b);

    /* Direct EXCLUSIVE -> RESERVED downgrade must release PENDING too. */
    CHECK_ERR(a->methods->lock(a, OS_LOCK_SHARED), OS_OK);
    CHECK_ERR(a->methods->lock(a, OS_LOCK_RESERVED), OS_OK);
    CHECK_ERR(a->methods->lock(a, OS_LOCK_PENDING), OS_OK);
    CHECK_ERR(a->methods->lock(a, OS_LOCK_EXCLUSIVE), OS_OK);
    CHECK_ERR(a->methods->unlock(a, OS_LOCK_RESERVED), OS_OK);
    CHECK_ERR(b->methods->lock(b, OS_LOCK_SHARED), OS_OK);
    CHECK_ERR(b->methods->lock(b, OS_LOCK_RESERVED), OS_BUSY);  /* a still reserved */
    CHECK_ERR(a->methods->unlock(a, OS_LOCK_NONE), OS_OK);
    CHECK_ERR(b->methods->lock(b, OS_LOCK_RESERVED), OS_OK);    /* b kept SHARED */
    CHECK_ERR(b->methods->unlock(b, OS_LOCK_NONE), OS_OK);

    /* Direct EXCLUSIVE -> SHARED downgrade releases PENDING and RESERVED. */
    CHECK_ERR(a->methods->lock(a, OS_LOCK_SHARED), OS_OK);
    CHECK_ERR(a->methods->lock(a, OS_LOCK_RESERVED), OS_OK);
    CHECK_ERR(a->methods->lock(a, OS_LOCK_PENDING), OS_OK);
    CHECK_ERR(a->methods->lock(a, OS_LOCK_EXCLUSIVE), OS_OK);
    CHECK_ERR(a->methods->unlock(a, OS_LOCK_SHARED), OS_OK);
    CHECK_ERR(b->methods->lock(b, OS_LOCK_SHARED), OS_OK);
    CHECK_ERR(b->methods->lock(b, OS_LOCK_RESERVED), OS_OK);
    CHECK_ERR(b->methods->lock(b, OS_LOCK_PENDING), OS_OK);
    CHECK_ERR(b->methods->lock(b, OS_LOCK_EXCLUSIVE), OS_BUSY); /* a kept SHARED */
    CHECK_ERR(a->methods->unlock(a, OS_LOCK_NONE), OS_OK);
    CHECK_ERR(b->methods->lock(b, OS_LOCK_EXCLUSIVE), OS_OK);   /* b stayed PENDING */
    CHECK_ERR(b->methods->unlock(b, OS_LOCK_NONE), OS_OK);

    /* Releasing a's locks must not release b's independent SHARED lock. */
    CHECK_ERR(a->methods->lock(a, OS_LOCK_SHARED), OS_OK);
    CHECK_ERR(b->methods->lock(b, OS_LOCK_SHARED), OS_OK);
    CHECK_ERR(a->methods->unlock(a, OS_LOCK_NONE), OS_OK);
    CHECK_ERR(c->methods->lock(c, OS_LOCK_SHARED), OS_OK);
    CHECK_ERR(c->methods->lock(c, OS_LOCK_RESERVED), OS_OK);
    CHECK_ERR(c->methods->lock(c, OS_LOCK_PENDING), OS_OK);
    CHECK_ERR(c->methods->lock(c, OS_LOCK_EXCLUSIVE), OS_BUSY); /* b still SHARED */
    CHECK_ERR(b->methods->unlock(b, OS_LOCK_NONE), OS_OK);
    CHECK_ERR(c->methods->lock(c, OS_LOCK_EXCLUSIVE), OS_OK);   /* c stayed PENDING */
    CHECK_ERR(c->methods->unlock(c, OS_LOCK_NONE), OS_OK);

    /* Closing a locked handle drops all locks; reopening resets state. */
    CHECK_ERR(a->methods->lock(a, OS_LOCK_SHARED), OS_OK);
    CHECK_ERR(a->methods->lock(a, OS_LOCK_RESERVED), OS_OK);
    CHECK_ERR(a->methods->lock(a, OS_LOCK_PENDING), OS_OK);
    CHECK_ERR(a->methods->lock(a, OS_LOCK_EXCLUSIVE), OS_OK);
    CHECK_ERR(a->methods->close(a), OS_OK);
    CHECK_ERR(a->methods->lock(a, OS_LOCK_SHARED), OS_ERROR);
    check_all_locks_released(b);
    CHECK_ERR(vfs->open(vfs, path, a, OS_OPEN_READWRITE, &flags), OS_OK);
    CHECK_ERR(a->methods->lock(a, OS_LOCK_SHARED), OS_OK);
    CHECK_ERR(b->methods->lock(b, OS_LOCK_SHARED), OS_OK);
    CHECK_ERR(c->methods->lock(c, OS_LOCK_SHARED), OS_OK);
    CHECK_ERR(c->methods->close(c), OS_OK);                     /* only c's SHARED drops */
    CHECK_ERR(a->methods->lock(a, OS_LOCK_RESERVED), OS_OK);
    CHECK_ERR(a->methods->lock(a, OS_LOCK_PENDING), OS_OK);
    CHECK_ERR(a->methods->lock(a, OS_LOCK_EXCLUSIVE), OS_BUSY); /* b still SHARED */
    CHECK_ERR(b->methods->unlock(b, OS_LOCK_NONE), OS_OK);
    CHECK_ERR(a->methods->lock(a, OS_LOCK_EXCLUSIVE), OS_OK);
    CHECK_ERR(a->methods->unlock(a, OS_LOCK_NONE), OS_OK);
    check_all_locks_released(b);

    /* Invalid levels on a held handle must not disturb held locks. */
    CHECK_ERR(a->methods->lock(a, OS_LOCK_SHARED), OS_OK);
    CHECK_ERR(a->methods->lock(a, OS_LOCK_NONE), OS_INVAL);
    CHECK_ERR(a->methods->lock(a, OS_LOCK_EXCLUSIVE + 1), OS_INVAL);
    CHECK_ERR(a->methods->unlock(a, OS_LOCK_NONE - 1), OS_INVAL);
    CHECK_ERR(a->methods->unlock(a, OS_LOCK_EXCLUSIVE + 1), OS_INVAL);
    CHECK_ERR(b->methods->lock(b, OS_LOCK_SHARED), OS_OK);
    CHECK_ERR(b->methods->lock(b, OS_LOCK_RESERVED), OS_OK);
    CHECK_ERR(b->methods->lock(b, OS_LOCK_PENDING), OS_OK);
    CHECK_ERR(b->methods->lock(b, OS_LOCK_EXCLUSIVE), OS_BUSY); /* a's SHARED survives */
    CHECK_ERR(a->methods->unlock(a, OS_LOCK_NONE), OS_OK);
    CHECK_ERR(b->methods->lock(b, OS_LOCK_EXCLUSIVE), OS_OK);
    CHECK_ERR(b->methods->unlock(b, OS_LOCK_NONE), OS_OK);

    /* Duplicate lock acquisition is idempotent, not reference-counted. */
    CHECK_ERR(a->methods->lock(a, OS_LOCK_SHARED), OS_OK);
    CHECK_ERR(a->methods->lock(a, OS_LOCK_SHARED), OS_OK);
    CHECK_ERR(b->methods->lock(b, OS_LOCK_SHARED), OS_OK);
    CHECK_ERR(b->methods->lock(b, OS_LOCK_RESERVED), OS_OK);
    CHECK_ERR(b->methods->lock(b, OS_LOCK_PENDING), OS_OK);
    CHECK_ERR(b->methods->lock(b, OS_LOCK_EXCLUSIVE), OS_BUSY);
    CHECK_ERR(a->methods->unlock(a, OS_LOCK_SHARED), OS_OK);    /* keeps SHARED */
    CHECK_ERR(b->methods->lock(b, OS_LOCK_EXCLUSIVE), OS_BUSY);
    CHECK_ERR(a->methods->unlock(a, OS_LOCK_NONE), OS_OK);
    CHECK_ERR(b->methods->lock(b, OS_LOCK_EXCLUSIVE), OS_OK);
    CHECK_ERR(b->methods->unlock(b, OS_LOCK_NONE), OS_OK);

    /* Lock ranges past EOF must not grow the file. */
    CHECK_ERR(a->methods->file_size(a, &size), OS_OK);
    CHECK(size == 0);

    CHECK_ERR(a->methods->close(a), OS_OK);
    CHECK_ERR(b->methods->close(b), OS_OK);
    CHECK_ERR(c->methods->close(c), OS_OK);
    CHECK_ERR(vfs->remove(vfs, path, 0), OS_OK);
    os_free_file(a);
    os_free_file(b);
    os_free_file(c);
}

/* White-box mirror of the private win_file layout in os_win.c. Used only to
 * simulate the post-failure invariant where the recorded state was reset to
 * NONE while an OS range lock is still held (a leaked lock). */
typedef struct test_win_file_view {
    os_file base;
    HANDLE h;
    int lock_type;
    int writable;
} test_win_file_view;

static void test_lock_leaked_state_recovery(const os_vfs* vfs, const char* suffix) {
    char path[256];
    os_file* a = os_alloc_file(vfs);
    os_file* b = os_alloc_file(vfs);
    test_win_file_view* view;
    int flags;

    snprintf(path, sizeof(path), "test_vfs_%s_leak.lock", suffix);
    CHECK(a != NULL);
    CHECK(b != NULL);
    CHECK(vfs->os_file_size == sizeof(test_win_file_view));
    CHECK_ERR(vfs->open(vfs, path, a, OS_OPEN_CREATE | OS_OPEN_READWRITE, &flags), OS_OK);
    CHECK_ERR(vfs->open(vfs, path, b, OS_OPEN_READWRITE, &flags), OS_OK);

    /* Hold a real OS SHARED lock, then simulate lost bookkeeping. */
    CHECK_ERR(a->methods->lock(a, OS_LOCK_SHARED), OS_OK);
    view = (test_win_file_view*)a;
    view->lock_type = OS_LOCK_NONE;

    /* unlock(NONE) must release every OS range regardless of recorded state. */
    CHECK_ERR(a->methods->unlock(a, OS_LOCK_NONE), OS_OK);
    check_all_locks_released(b);

    CHECK_ERR(a->methods->close(a), OS_OK);
    CHECK_ERR(b->methods->close(b), OS_OK);
    CHECK_ERR(vfs->remove(vfs, path, 0), OS_OK);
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
    pid_t pid;
    int status = 0;

    CHECK_ERR(vfs->open(vfs, path, a, OS_OPEN_CREATE | OS_OPEN_READWRITE, &flags), OS_OK);
    CHECK_ERR(a->methods->lock(a, OS_LOCK_SHARED), OS_OK);
    CHECK_ERR(a->methods->lock(a, OS_LOCK_RESERVED), OS_OK);

    fflush(stdout);   /* So forked children do not replay buffered output. */
    pid = fork();
    if (pid == 0) {
        /* Child 1: fresh handle, its own lock state. */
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
        if (b->methods->unlock(b, OS_LOCK_NONE) != OS_OK) child_failures++;
        if (b->methods->close(b) != OS_OK) child_failures++;
        _exit(child_failures == 0 ? 0 : 1);
    }

    /* Parent: wait for the child. */
    CHECK(waitpid(pid, &status, 0) == pid);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);

    /* Parent holds only SHARED now after dropping everything (and repeated
     * unlock(NONE) is idempotent). */
    CHECK_ERR(a->methods->unlock(a, OS_LOCK_NONE), OS_OK);
    CHECK_ERR(a->methods->unlock(a, OS_LOCK_NONE), OS_OK);
    CHECK_ERR(a->methods->lock(a, OS_LOCK_SHARED), OS_OK);

    fflush(stdout);
    pid = fork();
    if (pid == 0) {
        /* Child 2: failed EXCLUSIVE upgrade must leave PENDING state intact,
         * and unlock(NONE) must release PENDING/RESERVED/shared locks. */
        int child_failures = 0;
        os_file* b = os_alloc_file(vfs);
        if (b == NULL) _exit(1);
        if (vfs->open(vfs, path, b, OS_OPEN_READWRITE, &flags) != OS_OK) _exit(1);

        if (b->methods->lock(b, OS_LOCK_SHARED) != OS_OK) child_failures++;
        if (b->methods->lock(b, OS_LOCK_RESERVED) != OS_OK) child_failures++;
        if (b->methods->lock(b, OS_LOCK_PENDING) != OS_OK) child_failures++;
        if (b->methods->lock(b, OS_LOCK_EXCLUSIVE) != OS_BUSY) child_failures++;
        if (b->methods->unlock(b, OS_LOCK_NONE) != OS_OK) child_failures++;
        if (b->methods->unlock(b, OS_LOCK_NONE) != OS_OK) child_failures++;
        /* State recovered: SHARED can be reacquired after cleanup. */
        if (b->methods->lock(b, OS_LOCK_SHARED) != OS_OK) child_failures++;
        if (b->methods->unlock(b, OS_LOCK_NONE) != OS_OK) child_failures++;
        if (b->methods->close(b) != OS_OK) child_failures++;
        _exit(child_failures == 0 ? 0 : 1);
    }

    CHECK(waitpid(pid, &status, 0) == pid);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);

    /* Parent walks the full ladder to EXCLUSIVE. The children are gone so
     * nothing contests it now; the last child proved PENDING/RESERVED were
     * not leaked. */
    CHECK_ERR(a->methods->unlock(a, OS_LOCK_NONE), OS_OK);
    CHECK_ERR(a->methods->lock(a, OS_LOCK_SHARED), OS_OK);
    CHECK_ERR(a->methods->lock(a, OS_LOCK_RESERVED), OS_OK);
    CHECK_ERR(a->methods->lock(a, OS_LOCK_PENDING), OS_OK);
    CHECK_ERR(a->methods->lock(a, OS_LOCK_EXCLUSIVE), OS_OK);
    CHECK_ERR(a->methods->unlock(a, OS_LOCK_NONE), OS_OK);
    CHECK_ERR(a->methods->unlock(a, OS_LOCK_NONE), OS_OK);
    CHECK_ERR(a->methods->close(a), OS_OK);
    os_free_file(a);
}
#endif

static void test_paths_and_dirs(const os_vfs* vfs, const char* tmp_dir,
                                const char* test_dir) {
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

    /* Opening a directory as a file must fail with OS_ISDIR. */
    {
        os_file* f = os_alloc_file(vfs);
        CHECK(f != NULL);
        CHECK_ERR(vfs->open(vfs, tmp_dir, f, OS_OPEN_READONLY, &res_flags_dummy), OS_ISDIR);
        os_free_file(f);
    }

    /* path_info on the temp dir: directories report size == 0. */
    CHECK_ERR(vfs->path_info(vfs, tmp_dir, &info), OS_OK);
    CHECK(info.is_dir == 1);
    CHECK(info.size == 0);

    /* mkdir / rmdir round-trip. */
    CHECK_ERR(vfs->mkdir(vfs, test_dir), OS_OK);
    CHECK_ERR(vfs->mkdir(vfs, test_dir), OS_EXISTS);
    CHECK_ERR(vfs->path_info(vfs, test_dir, &info), OS_OK);
    CHECK(info.is_dir == 1);
    CHECK(info.size == 0);
    /* Writable directory access checks agree across POSIX and Windows. */
    CHECK_ERR(vfs->access(vfs, test_dir, OS_ACCESS_READ, &res), OS_OK);
    CHECK(res == 1);
    CHECK_ERR(vfs->access(vfs, test_dir, OS_ACCESS_READWRITE, &res), OS_OK);
    CHECK(res == 1);
    CHECK_ERR(vfs->rmdir(vfs, test_dir), OS_OK);
    CHECK_ERR(vfs->access(vfs, test_dir, OS_ACCESS_EXISTS, &res), OS_OK);
    CHECK(res == 0);

    /* access on a missing file. */
    CHECK_ERR(vfs->access(vfs, "definitely_missing_file_xyz", OS_ACCESS_EXISTS, &res), OS_OK);
    CHECK(res == 0);

    /* sync_dir reports failures instead of claiming durability. */
    CHECK_ERR(vfs->sync_dir(vfs, "definitely_missing_file_xyz"), OS_NOTFOUND);
}

static void test_remove(const os_vfs* vfs, const char* path) {
    os_file* file = os_alloc_file(vfs);
    int flags;
    int res;

    CHECK_ERR(vfs->open(vfs, path, file, OS_OPEN_CREATE | OS_OPEN_READWRITE, &flags), OS_OK);
    CHECK_ERR(file->methods->close(file), OS_OK);
    CHECK_ERR(vfs->access(vfs, path, OS_ACCESS_EXISTS, &res), OS_OK);
    CHECK(res == 1);
    /* sync_dir on a regular file is OS_NOTDIR on every backend. */
    CHECK_ERR(vfs->sync_dir(vfs, path), OS_NOTDIR);
    /* Bare relative path with sync_dir=1 exercises parent-directory syncing. */
    CHECK_ERR(vfs->remove(vfs, path, 1), OS_OK);
    CHECK_ERR(vfs->access(vfs, path, OS_ACCESS_EXISTS, &res), OS_OK);
    CHECK(res == 0);
    CHECK_ERR(vfs->remove(vfs, "definitely_missing_file_xyz", 1), OS_NOTFOUND);
    os_free_file(file);
}

/* Portable helpers for the read-only conformance tests. Paths used here are
 * ASCII temp names generated by the test itself. */
static int test_make_file_readonly(const char* path) {
#ifdef _WIN32
    DWORD attrs = GetFileAttributesA(path);
    if (attrs == INVALID_FILE_ATTRIBUTES) return 0;
    return SetFileAttributesA(path, attrs | FILE_ATTRIBUTE_READONLY) ? 1 : 0;
#else
    return chmod(path, 0444) == 0 ? 1 : 0;
#endif
}

static int test_make_dir_readonly(const char* path) {
#ifdef _WIN32
    DWORD attrs = GetFileAttributesA(path);
    if (attrs == INVALID_FILE_ATTRIBUTES) return 0;
    return SetFileAttributesA(path, attrs | FILE_ATTRIBUTE_READONLY) ? 1 : 0;
#else
    return chmod(path, 0555) == 0 ? 1 : 0;
#endif
}

static void test_restore_dir_writable(const char* path) {
#ifdef _WIN32
    DWORD attrs = GetFileAttributesA(path);
    if (attrs != INVALID_FILE_ATTRIBUTES) {
        (void)SetFileAttributesA(path, attrs & ~FILE_ATTRIBUTE_READONLY);
    }
#else
    (void)chmod(path, 0755);
#endif
}

static void check_file_content(const os_vfs* vfs, const char* path,
                               const char* expected, int len) {
    os_file* f = os_alloc_file(vfs);
    int flags;
    char buf[32];
    CHECK(f != NULL);
    CHECK(len <= (int)sizeof(buf));
    CHECK_ERR(vfs->open(vfs, path, f, OS_OPEN_READONLY, &flags), OS_OK);
    memset(buf, 0, sizeof(buf));
    CHECK_ERR(f->methods->read(f, buf, len, 0), len);
    CHECK(memcmp(buf, expected, (size_t)len) == 0);
    CHECK_ERR(f->methods->close(f), OS_OK);
    os_free_file(f);
}

static void test_invalid_args(const os_vfs* vfs, const char* path) {
    os_file* f = os_alloc_file(vfs);
    int flags;
    int res;
    char out[16];

    CHECK(f != NULL);
    CHECK_ERR(vfs->open(vfs, NULL, f, OS_OPEN_READONLY, &flags), OS_INVAL);
    CHECK_ERR(vfs->open(vfs, path, NULL, OS_OPEN_READONLY, &flags), OS_INVAL);
    CHECK_ERR(vfs->open(vfs, NULL, NULL, OS_OPEN_READONLY, &flags), OS_INVAL);
    CHECK_ERR(vfs->remove(vfs, NULL, 0), OS_INVAL);
    CHECK_ERR(vfs->access(vfs, NULL, OS_ACCESS_EXISTS, &res), OS_INVAL);
    CHECK_ERR(vfs->access(vfs, path, OS_ACCESS_EXISTS, NULL), OS_INVAL);
    CHECK_ERR(vfs->access(vfs, path, 999, &res), OS_INVAL);
    CHECK_ERR(vfs->full_pathname(vfs, NULL, (int)sizeof(out), out), OS_INVAL);
    CHECK_ERR(vfs->full_pathname(vfs, path, 16, NULL), OS_INVAL);
    CHECK_ERR(vfs->full_pathname(vfs, path, 0, NULL), OS_INVAL);
    CHECK_ERR(vfs->full_pathname(vfs, path, -1, NULL), OS_INVAL);
    CHECK_ERR(vfs->path_info(vfs, NULL, NULL), OS_INVAL);
    CHECK_ERR(vfs->path_info(vfs, path, NULL), OS_INVAL);
    CHECK_ERR(vfs->mkdir(vfs, NULL), OS_INVAL);
    CHECK_ERR(vfs->rmdir(vfs, NULL), OS_INVAL);
    CHECK_ERR(vfs->sync_dir(vfs, NULL), OS_INVAL);
    CHECK_ERR(vfs->sync_parent_dir(vfs, NULL), OS_INVAL);
    CHECK_ERR(vfs->sync_parent_dir(vfs, ""), OS_INVAL);
    CHECK_ERR(vfs->rename(vfs, NULL, path, 0), OS_INVAL);
    CHECK_ERR(vfs->rename(vfs, path, NULL, 0), OS_INVAL);
    CHECK_ERR(vfs->rename(vfs, "", path, 0), OS_INVAL);
    CHECK_ERR(vfs->rename(vfs, path, "", 0), OS_INVAL);
    CHECK_ERR(vfs->rename(vfs, path, path, 0x04), OS_INVAL);
    {
        char rnd[4];
        CHECK_ERR(vfs->randomness(vfs, -1, rnd), OS_INVAL);
        CHECK_ERR(vfs->randomness(vfs, 1, NULL), OS_INVAL);
        CHECK_ERR(vfs->randomness(vfs, 0, NULL), OS_OK);
    }
    CHECK_ERR(vfs->sleep(vfs, -1), OS_INVAL);
    CHECK_ERR(vfs->current_time_ms(vfs, NULL), OS_INVAL);

    /* Selector methods validate file arguments after open. */
    CHECK_ERR(vfs->open(vfs, path, f, OS_OPEN_CREATE | OS_OPEN_READWRITE, &flags), OS_OK);
    {
        char buf[4] = { 0, 0, 0, 0 };

        CHECK_ERR(f->methods->read(f, NULL, 1, 0), OS_INVAL);
        CHECK_ERR(f->methods->read(f, buf, -1, 0), OS_INVAL);
        CHECK_ERR(f->methods->read(f, buf, 1, -1), OS_INVAL);
        CHECK_ERR(f->methods->read(f, buf, 1, INT64_MAX), OS_INVAL);
        CHECK_ERR(f->methods->write(f, NULL, 1, 0), OS_INVAL);
        CHECK_ERR(f->methods->write(f, buf, -1, 0), OS_INVAL);
        CHECK_ERR(f->methods->write(f, buf, 1, -1), OS_INVAL);
        CHECK_ERR(f->methods->write(f, buf, 1, INT64_MAX), OS_INVAL);
        CHECK_ERR(f->methods->truncate(f, -1), OS_INVAL);
        CHECK_ERR(f->methods->file_size(f, NULL), OS_INVAL);
        CHECK_ERR(f->methods->file_info(f, NULL), OS_INVAL);
        CHECK_ERR(f->methods->lock(f, OS_LOCK_NONE), OS_INVAL);
        CHECK_ERR(f->methods->lock(f, OS_LOCK_EXCLUSIVE + 1), OS_INVAL);
        CHECK_ERR(f->methods->unlock(f, OS_LOCK_NONE - 1), OS_INVAL);
        CHECK_ERR(f->methods->unlock(f, OS_LOCK_EXCLUSIVE + 1), OS_INVAL);
        /* Ladder misuse is OS_ERROR, not an invalid-argument code. */
        CHECK_ERR(f->methods->lock(f, OS_LOCK_RESERVED), OS_ERROR);
        CHECK_ERR(f->methods->preallocate(f, -1), OS_INVAL);
        CHECK_ERR(f->methods->preallocate(NULL, 1), OS_INVAL);
    }
    CHECK_ERR(f->methods->close(NULL), OS_INVAL);
    CHECK_ERR(f->methods->close(f), OS_OK);
    CHECK_ERR(f->methods->preallocate(f, 4096), OS_ERROR);
    CHECK_ERR(vfs->remove(vfs, path, 0), OS_OK);
    os_free_file(f);
}

static void test_lock_state_single(const os_vfs* vfs, const char* path) {
    os_file* a = os_alloc_file(vfs);
    int flags;

    CHECK(a != NULL);
    CHECK_ERR(vfs->open(vfs, path, a, OS_OPEN_CREATE | OS_OPEN_READWRITE, &flags), OS_OK);

    /* Ladder misuse does not disturb state. */
    CHECK_ERR(a->methods->lock(a, OS_LOCK_RESERVED), OS_ERROR);
    CHECK_ERR(a->methods->lock(a, OS_LOCK_PENDING), OS_ERROR);
    CHECK_ERR(a->methods->lock(a, OS_LOCK_EXCLUSIVE), OS_ERROR);

    /* Full ladder, one-level-at-a-time downgrades, repeated unlock idempotence. */
    CHECK_ERR(a->methods->lock(a, OS_LOCK_SHARED), OS_OK);
    CHECK_ERR(a->methods->lock(a, OS_LOCK_RESERVED), OS_OK);
    CHECK_ERR(a->methods->lock(a, OS_LOCK_PENDING), OS_OK);
    CHECK_ERR(a->methods->lock(a, OS_LOCK_EXCLUSIVE), OS_OK);
    CHECK_ERR(a->methods->unlock(a, OS_LOCK_PENDING), OS_OK);
    CHECK_ERR(a->methods->unlock(a, OS_LOCK_PENDING), OS_OK);
    CHECK_ERR(a->methods->unlock(a, OS_LOCK_SHARED), OS_OK);
    CHECK_ERR(a->methods->unlock(a, OS_LOCK_SHARED), OS_OK);
    CHECK_ERR(a->methods->unlock(a, OS_LOCK_NONE), OS_OK);
    CHECK_ERR(a->methods->unlock(a, OS_LOCK_NONE), OS_OK);
    CHECK_ERR(a->methods->unlock(a, OS_LOCK_NONE), OS_OK);

    /* Closed handle is a state error (OS_ERROR), not OS_BUSY. */
    CHECK_ERR(a->methods->close(a), OS_OK);
    CHECK_ERR(a->methods->lock(a, OS_LOCK_SHARED), OS_ERROR);
    CHECK_ERR(a->methods->unlock(a, OS_LOCK_NONE), OS_ERROR);
    CHECK_ERR(a->methods->close(a), OS_OK);
    os_free_file(a);
}

static void test_rename(const os_vfs* vfs, const char* suffix) {
    char a[256], b[256], c[256], dir1[256], dir2[256];
    char missing[256], no_parent[384];
    os_file* f = os_alloc_file(vfs);
    int flags, res;
    os_file_info info;

    snprintf(a, sizeof(a), "test_vfs_%s_ra.dat", suffix);
    snprintf(b, sizeof(b), "test_vfs_%s_rb.dat", suffix);
    snprintf(c, sizeof(c), "test_vfs_%s_rc.dat", suffix);
    snprintf(dir1, sizeof(dir1), "test_vfs_%s_rd1", suffix);
    snprintf(dir2, sizeof(dir2), "test_vfs_%s_rd2", suffix);
    snprintf(missing, sizeof(missing), "test_vfs_%s_missing.dat", suffix);
    snprintf(no_parent, sizeof(no_parent), "test_vfs_%s_no_parent/dest.dat", suffix);
    CHECK(f != NULL);

    /* Prepare a="AAAA", b="BBBB". */
    CHECK_ERR(vfs->open(vfs, a, f, OS_OPEN_CREATE | OS_OPEN_READWRITE, &flags), OS_OK);
    CHECK_ERR(f->methods->write(f, "AAAA", 4, 0), 4);
    CHECK_ERR(f->methods->close(f), OS_OK);
    CHECK_ERR(vfs->open(vfs, b, f, OS_OPEN_CREATE | OS_OPEN_READWRITE, &flags), OS_OK);
    CHECK_ERR(f->methods->write(f, "BBBB", 4, 0), 4);
    CHECK_ERR(f->methods->close(f), OS_OK);

    /* No-replace collision: OS_EXISTS and neither file is changed. */
    CHECK_ERR(vfs->rename(vfs, a, b, 0), OS_EXISTS);
    check_file_content(vfs, a, "AAAA", 4);
    check_file_content(vfs, b, "BBBB", 4);

    /* Replace is atomic: source disappears, destination gets source bytes. */
    CHECK_ERR(vfs->rename(vfs, a, b, OS_RENAME_REPLACE), OS_OK);
    CHECK_ERR(vfs->access(vfs, a, OS_ACCESS_EXISTS, &res), OS_OK);
    CHECK(res == 0);
    check_file_content(vfs, b, "AAAA", 4);

    /* Replace + sync dir, no-replace to missing dest, sync-dir-only. */
    CHECK_ERR(vfs->rename(vfs, b, a, OS_RENAME_REPLACE | OS_RENAME_SYNC_DIR), OS_OK);
    CHECK_ERR(vfs->rename(vfs, a, b, OS_RENAME_SYNC_DIR), OS_OK);
    CHECK_ERR(vfs->rename(vfs, b, a, OS_RENAME_SYNC_DIR), OS_OK);
    check_file_content(vfs, a, "AAAA", 4);

    /* Prepare c="CCCC" for failure-path checks. */
    CHECK_ERR(vfs->open(vfs, c, f, OS_OPEN_CREATE | OS_OPEN_READWRITE, &flags), OS_OK);
    CHECK_ERR(f->methods->write(f, "CCCC", 4, 0), 4);
    CHECK_ERR(f->methods->close(f), OS_OK);

    /* Missing source fails without touching the existing destination. */
    CHECK_ERR(vfs->rename(vfs, missing, c, OS_RENAME_REPLACE), OS_NOTFOUND);
    check_file_content(vfs, c, "CCCC", 4);

    /* Missing destination parent fails without moving the source. */
    CHECK_ERR(vfs->rename(vfs, c, no_parent, OS_RENAME_SYNC_DIR), OS_NOTFOUND);
    check_file_content(vfs, c, "CCCC", 4);

    /* Directory rename works and can flush the parent directory. */
    CHECK_ERR(vfs->mkdir(vfs, dir1), OS_OK);
    CHECK_ERR(vfs->sync_parent_dir(vfs, dir1), OS_OK);
    CHECK_ERR(vfs->rename(vfs, dir1, dir2, OS_RENAME_SYNC_DIR), OS_OK);
    CHECK_ERR(vfs->path_info(vfs, dir2, &info), OS_OK);
    CHECK(info.is_dir == 1);
    CHECK(info.size == 0);
    CHECK_ERR(vfs->rmdir(vfs, dir2), OS_OK);

    CHECK_ERR(vfs->remove(vfs, a, 0), OS_OK);
    CHECK_ERR(vfs->remove(vfs, c, 0), OS_OK);
    os_free_file(f);
}

static void test_parent_dir_sync(const os_vfs* vfs, const char* suffix) {
    char dir[256], file[320], child[400], no_parent[384], orphan[256];
    char slash_dir[260];
    os_file* f = os_alloc_file(vfs);
    int flags;

    snprintf(dir, sizeof(dir), "test_vfs_%s_psdir", suffix);
    snprintf(file, sizeof(file), "%s/data.bin", dir);
    snprintf(child, sizeof(child), "%s/child", file);
    snprintf(no_parent, sizeof(no_parent), "test_vfs_%s_no_such_dir/file", suffix);
    snprintf(orphan, sizeof(orphan), "test_vfs_%s_orphan.dat", suffix);
    snprintf(slash_dir, sizeof(slash_dir), "%s/", dir);
    CHECK(f != NULL);

    /* Parent sync after mkdir. */
    CHECK_ERR(vfs->mkdir(vfs, dir), OS_OK);
    CHECK_ERR(vfs->sync_parent_dir(vfs, dir), OS_OK);

    /* Parent sync after create, including a path with trailing slash. */
    CHECK_ERR(vfs->open(vfs, file, f, OS_OPEN_CREATE | OS_OPEN_READWRITE, &flags), OS_OK);
    CHECK_ERR(f->methods->write(f, "data", 4, 0), 4);
    CHECK_ERR(f->methods->close(f), OS_OK);
    CHECK_ERR(vfs->sync_parent_dir(vfs, file), OS_OK);
    CHECK_ERR(vfs->sync_parent_dir(vfs, slash_dir), OS_OK);

    /* Missing target with an existing parent is fine (e.g. after remove). */
    CHECK_ERR(vfs->sync_parent_dir(vfs, orphan), OS_OK);

    /* Missing parent and non-directory parent are errors. */
    CHECK_ERR(vfs->sync_parent_dir(vfs, no_parent), OS_NOTFOUND);
    CHECK_ERR(vfs->sync_parent_dir(vfs, child), OS_NOTDIR);

    /* remove(sync_dir=1) also exercises parent sync after unlink. */
    CHECK_ERR(vfs->remove(vfs, file, 1), OS_OK);
    CHECK_ERR(vfs->rmdir(vfs, dir), OS_OK);
    os_free_file(f);
}

static void test_preallocate(const os_vfs* vfs, const char* suffix) {
    char path[256];
    os_file* f = os_alloc_file(vfs);
    int flags;
    int64_t size;
    os_file_info info;
    char buf[16];
    int probe_rc, supported;

    snprintf(path, sizeof(path), "test_vfs_%s_pre.dat", suffix);
    CHECK(f != NULL);
    CHECK_ERR(vfs->open(vfs, path, f, OS_OPEN_CREATE | OS_OPEN_READWRITE, &flags), OS_OK);

    CHECK_ERR(f->methods->file_size(f, &size), OS_OK);
    CHECK(size == 0);
    CHECK_ERR(f->methods->preallocate(f, 0), OS_OK);
    CHECK_ERR(f->methods->file_size(f, &size), OS_OK);
    CHECK(size == 0);

    /* Probe reservation support on an empty file. Linux filesystems without
     * fallocate/posix_fallocate support (e.g. some 9p/drvfs/network mounts)
     * contractually return OS_ERROR for unsupported reservation; skip only
     * the reservation-specific size assertions there, while still checking
     * argument/no-op/read-only/closed behavior below. Any unexpected code
     * fails the test. */
    probe_rc = f->methods->preallocate(f, 4096);
    if (probe_rc != OS_OK && probe_rc != OS_ERROR) {
        CHECK_ERR(probe_rc, OS_OK);
    }
    supported = (probe_rc == OS_OK);

    /* Probe/no-op must never change logical size, whether supported or not. */
    CHECK_ERR(f->methods->file_size(f, &size), OS_OK);
    CHECK(size == 0);
    CHECK_ERR(f->methods->file_info(f, &info), OS_OK);
    CHECK(info.size == 0);

    if (supported) {
        CHECK_ERR(f->methods->write(f, "abcdef", 6, 0), 6);
        CHECK_ERR(f->methods->file_size(f, &size), OS_OK);
        CHECK(size == 6);
        /* Grow reservation without changing logical size or existing bytes. */
        CHECK_ERR(f->methods->preallocate(f, 65536), OS_OK);
        CHECK_ERR(f->methods->file_size(f, &size), OS_OK);
        CHECK(size == 6);
        memset(buf, 0, sizeof(buf));
        CHECK_ERR(f->methods->read(f, buf, 6, 0), 6);
        CHECK(memcmp(buf, "abcdef", 6) == 0);
        CHECK_ERR(f->methods->file_info(f, &info), OS_OK);
        CHECK(info.size == 6);

        /* Reservation smaller than current size is a no-op success. */
        CHECK_ERR(f->methods->preallocate(f, 4), OS_OK);
        CHECK_ERR(f->methods->file_size(f, &size), OS_OK);
        CHECK(size == 6);

        CHECK_ERR(f->methods->truncate(f, 2), OS_OK);
        CHECK_ERR(f->methods->file_size(f, &size), OS_OK);
        CHECK(size == 2);
        CHECK_ERR(f->methods->preallocate(f, 32768), OS_OK);
        CHECK_ERR(f->methods->file_size(f, &size), OS_OK);
        CHECK(size == 2);
        CHECK_ERR(f->methods->write(f, "xyz", 3, 4096), 3);
        CHECK_ERR(f->methods->file_size(f, &size), OS_OK);
        CHECK(size == 4099);
        memset(buf, 0, sizeof(buf));
        CHECK_ERR(f->methods->read(f, buf, 3, 4096), 3);
        CHECK(memcmp(buf, "xyz", 3) == 0);
    } else {
        /* Unsupported filesystem: the failed probe must leave the file
         * usable and unchanged, and no-op reservation (size <= current
         * logical size) must still succeed without calling into the FS. */
        CHECK_ERR(f->methods->write(f, "abcdef", 6, 0), 6);
        CHECK_ERR(f->methods->file_size(f, &size), OS_OK);
        CHECK(size == 6);
        memset(buf, 0, sizeof(buf));
        CHECK_ERR(f->methods->read(f, buf, 6, 0), 6);
        CHECK(memcmp(buf, "abcdef", 6) == 0);
        CHECK_ERR(f->methods->preallocate(f, 4), OS_OK);
        CHECK_ERR(f->methods->file_size(f, &size), OS_OK);
        CHECK(size == 6);
        CHECK_ERR(f->methods->truncate(f, 2), OS_OK);
        CHECK_ERR(f->methods->file_size(f, &size), OS_OK);
        CHECK(size == 2);
        CHECK_ERR(f->methods->write(f, "xyz", 3, 4096), 3);
        CHECK_ERR(f->methods->file_size(f, &size), OS_OK);
        CHECK(size == 4099);
        CHECK_ERR(f->methods->preallocate(f, 4096), OS_OK);
        CHECK_ERR(f->methods->file_size(f, &size), OS_OK);
        CHECK(size == 4099);
    }

    CHECK_ERR(f->methods->preallocate(f, -1), OS_INVAL);
    CHECK_ERR(f->methods->preallocate(NULL, 1), OS_INVAL);
    CHECK_ERR(f->methods->close(f), OS_OK);
    CHECK_ERR(f->methods->preallocate(f, 4096), OS_ERROR);

    /* Preallocate on a read-only handle is OS_READONLY. */
    CHECK_ERR(vfs->open(vfs, path, f, OS_OPEN_READONLY, &flags), OS_OK);
    CHECK_ERR(f->methods->preallocate(f, 4096), OS_READONLY);
    CHECK_ERR(f->methods->close(f), OS_OK);
    CHECK_ERR(vfs->remove(vfs, path, 0), OS_OK);
    os_free_file(f);
}

static void test_lock_file_ladder(const os_vfs* vfs, const char* suffix) {
    char path[256];
    os_file* f = os_alloc_file(vfs);
    int flags;
    int64_t size;

    snprintf(path, sizeof(path), "test_vfs_%s.lock", suffix);
    CHECK(f != NULL);
    CHECK_ERR(vfs->open(vfs, path, f, OS_OPEN_CREATE | OS_OPEN_READWRITE, &flags), OS_OK);
    CHECK_ERR(f->methods->file_size(f, &size), OS_OK);
    CHECK(size == 0);

    /* Dedicated empty lock file: locks beyond EOF do not change file size. */
    CHECK_ERR(f->methods->lock(f, OS_LOCK_SHARED), OS_OK);
    CHECK_ERR(f->methods->lock(f, OS_LOCK_RESERVED), OS_OK);
    CHECK_ERR(f->methods->lock(f, OS_LOCK_PENDING), OS_OK);
    CHECK_ERR(f->methods->lock(f, OS_LOCK_EXCLUSIVE), OS_OK);
    CHECK_ERR(f->methods->file_size(f, &size), OS_OK);
    CHECK(size == 0);
    CHECK_ERR(f->methods->unlock(f, OS_LOCK_NONE), OS_OK);
    CHECK_ERR(f->methods->unlock(f, OS_LOCK_NONE), OS_OK);
    CHECK_ERR(f->methods->file_size(f, &size), OS_OK);
    CHECK(size == 0);
    CHECK_ERR(f->methods->close(f), OS_OK);
    CHECK_ERR(vfs->remove(vfs, path, 0), OS_OK);
    os_free_file(f);
}

static void test_readonly_removal_and_dir_sync(const os_vfs* vfs, const char* suffix) {
    char file_path[256], dir_path[256];
    os_file* f = os_alloc_file(vfs);
    int flags, res;

    snprintf(file_path, sizeof(file_path), "test_vfs_%s_ro.dat", suffix);
    snprintf(dir_path, sizeof(dir_path), "test_vfs_%s_ro_dir", suffix);
    CHECK(f != NULL);

    /* Read-only file removal succeeds when the parent allows deletion. */
    CHECK_ERR(vfs->open(vfs, file_path, f, OS_OPEN_CREATE | OS_OPEN_READWRITE, &flags), OS_OK);
    CHECK_ERR(f->methods->write(f, "x", 1, 0), 1);
    CHECK_ERR(f->methods->close(f), OS_OK);
    CHECK(test_make_file_readonly(file_path));
    CHECK_ERR(vfs->remove(vfs, file_path, 0), OS_OK);
    CHECK_ERR(vfs->access(vfs, file_path, OS_ACCESS_EXISTS, &res), OS_OK);
    CHECK(res == 0);

    /* Read-only dir: sync_dir works without modifying contents; remove(dir)
     * reports OS_ISDIR; rmdir handles the READONLY attribute on Windows. */
    CHECK_ERR(vfs->mkdir(vfs, dir_path), OS_OK);
    CHECK(test_make_dir_readonly(dir_path));
    CHECK_ERR(vfs->sync_dir(vfs, dir_path), OS_OK);
    CHECK_ERR(vfs->remove(vfs, dir_path, 0), OS_ISDIR);
    CHECK_ERR(vfs->rmdir(vfs, dir_path), OS_OK);
    test_restore_dir_writable(dir_path);
    (void)vfs->rmdir(vfs, dir_path);
    CHECK_ERR(vfs->access(vfs, dir_path, OS_ACCESS_EXISTS, &res), OS_OK);
    CHECK(res == 0);
    os_free_file(f);
}

static void make_unique_suffix(const os_vfs* vfs, char* out, size_t out_size) {
    unsigned char rnd[8];
    int64_t ms = 0;
    int i;

    memset(rnd, 0, sizeof(rnd));
    (void)vfs->current_time_ms(vfs, &ms);
    if (vfs->randomness(vfs, (int)sizeof(rnd), (char*)rnd) != OS_OK) {
        for (i = 0; i < (int)sizeof(rnd); i++) {
            rnd[i] = (unsigned char)(i + 1);
        }
    }
    snprintf(out, out_size, "%lld_%02x%02x%02x%02x%02x%02x%02x%02x",
             (long long)ms,
             rnd[0], rnd[1], rnd[2], rnd[3], rnd[4], rnd[5], rnd[6], rnd[7]);
}

int main(void) {
    const os_vfs* vfs = os_default_vfs();
    os_file* file;
    os_file_info info;
    char path[192];
    char invalid_path[192];
    char dir_path[192];
    char suffix[64];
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
    make_unique_suffix(vfs, suffix, sizeof(suffix));
    snprintf(path, sizeof(path), "test_vfs_%s.dat", suffix);
    snprintf(invalid_path, sizeof(invalid_path), "test_vfs_%s_inv.dat", suffix);
    snprintf(dir_path, sizeof(dir_path), "test_vfs_%s_dir", suffix);
    (void)flags;

    test_invalid_args(vfs, invalid_path);
    test_basic_io(vfs, path);
    test_lock_state_single(vfs, path);
#ifdef _WIN32
    test_two_handles(vfs, path);
    test_lock_adversarial(vfs, suffix);
    test_lock_leaked_state_recovery(vfs, suffix);
#else
    test_posix_cross_process(vfs, path);
#endif
    test_rename(vfs, suffix);
    test_parent_dir_sync(vfs, suffix);
    test_preallocate(vfs, suffix);
    test_lock_file_ladder(vfs, suffix);
    test_readonly_removal_and_dir_sync(vfs, suffix);
    test_paths_and_dirs(vfs, ".", dir_path);
    test_remove(vfs, path);
    os_free_file(file);

    if (failures == 0) {
        printf("ALL TESTS PASSED\n");
        return 0;
    }
    printf("%d FAILURES\n", failures);
    return 1;
}
