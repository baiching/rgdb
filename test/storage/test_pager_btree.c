/*
 * test_pager_btree.c - tests for the VFS-backed pager, WAL, and persistent
 * B+ tree over the CLOCK LRU.
 */
#include <os/os.h>
#include <storage/bptree_disk.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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

#define TEST_PAGE_SIZE 512
#define TEST_SLOTS 3

static const char *DB_PATH = "test_pager_btree.dat";
static const char *WAL_PATH = "test_pager_btree.dat.wal";
static const char *WAL_META = "test_pager_btree.dat.wal.mwal.meta";
static const char *WAL_LOG = "test_pager_btree.dat.wal.mwal.log";
static const char *SNAP_DB = "test_pager_btree_snap.dat";
static const char *SNAP_WAL = "test_pager_btree_snap.dat.wal";
static const char *SNAP_WAL_META = "test_pager_btree_snap.dat.wal.mwal.meta";
static const char *SNAP_WAL_LOG = "test_pager_btree_snap.dat.wal.mwal.log";

static void remove_if_present(const os_vfs *vfs, const char *path) {
    (void)vfs->remove(vfs, path, 0);
}

static void cleanup_all(const os_vfs *vfs) {
    remove_if_present(vfs, DB_PATH);
    remove_if_present(vfs, WAL_PATH);
    remove_if_present(vfs, WAL_META);
    remove_if_present(vfs, WAL_LOG);
    remove_if_present(vfs, SNAP_DB);
    remove_if_present(vfs, SNAP_WAL);
    remove_if_present(vfs, SNAP_WAL_META);
    remove_if_present(vfs, SNAP_WAL_LOG);
}

static void copy_file(const os_vfs *vfs, const char *src_path,
                      const char *dst_path) {
    os_file *src = os_alloc_file(vfs);
    os_file *dst = os_alloc_file(vfs);
    char buf[1024];
    int64_t offset = 0;

    CHECK(src != NULL && dst != NULL);
    if (src == NULL || dst == NULL) {
        os_free_file(src);
        os_free_file(dst);
        return;
    }
    remove_if_present(vfs, dst_path);
    CHECK_ERR(vfs->open(vfs, src_path, src, OS_OPEN_READONLY, NULL), OS_OK);
    CHECK_ERR(vfs->open(vfs, dst_path, dst,
                        OS_OPEN_CREATE | OS_OPEN_READWRITE |
                            OS_OPEN_EXCLUSIVE,
                        NULL),
              OS_OK);
    for (;;) {
        int n = src->methods->read(src, buf, (int)sizeof(buf), offset);
        if (n < 0) {
            CHECK(n >= 0);
            break;
        }
        if (n == 0) break;
        CHECK_ERR(dst->methods->write(dst, buf, n, offset), n);
        offset += n;
    }
    CHECK_ERR(src->methods->close(src), OS_OK);
    CHECK_ERR(dst->methods->close(dst), OS_OK);
    os_free_file(src);
    os_free_file(dst);
}

static void append_garbage(const os_vfs *vfs, const char *path) {
    os_file *file = os_alloc_file(vfs);
    int64_t size = 0;
    uint8_t junk[17];
    size_t i;

    CHECK(file != NULL);
    if (file == NULL) return;
    CHECK_ERR(vfs->open(vfs, path, file, OS_OPEN_READWRITE, NULL), OS_OK);
    CHECK_ERR(file->methods->file_size(file, &size), OS_OK);
    for (i = 0; i < sizeof(junk); i++) junk[i] = (uint8_t)(0xA0 + i);
    CHECK_ERR(file->methods->write(file, junk, (int)sizeof(junk), size),
              (int)sizeof(junk));
    CHECK_ERR(file->methods->close(file), OS_OK);
    os_free_file(file);
}

static void test_basic_and_reopen(const os_vfs *vfs) {
    BTree *tree = NULL;
    uint64_t value = 0;
    uint64_t *range = NULL;
    int n = 0;
    int i;

    cleanup_all(vfs);
    CHECK_ERR(btree_create(vfs, DB_PATH, WAL_PATH, TEST_PAGE_SIZE, TEST_SLOTS,
                           &tree),
              OS_OK);
    CHECK(tree != NULL);
    CHECK(btree_count(tree) == 0);
    CHECK(btree_height(tree) == 1);

    for (i = 0; i < 100; i++) {
        CHECK_ERR(btree_put(tree, i, (uint64_t)(i * 3 + 1)), OS_OK);
    }
    CHECK_ERR(btree_put(tree, 0, 999), OS_EXISTS);
    CHECK(btree_count(tree) == 100);
    CHECK(btree_check_invariants(tree));

    for (i = 0; i < 100; i++) {
        value = 0;
        CHECK_ERR(btree_get(tree, i, &value), OS_OK);
        CHECK(value == (uint64_t)(i * 3 + 1));
    }
    CHECK_ERR(btree_get(tree, -1, &value), OS_NOTFOUND);
    CHECK_ERR(btree_get(tree, 1000, &value), OS_NOTFOUND);

    CHECK_ERR(btree_get_range(tree, 10, 20, &range, &n), OS_OK);
    CHECK(n == 11);
    for (i = 0; i < n; i++) CHECK(range[i] == (uint64_t)((10 + i) * 3 + 1));
    btree_free_range(range);
    range = NULL;
    CHECK_ERR(btree_get_range(tree, 95, 200, &range, &n), OS_OK);
    CHECK(n == 5);
    btree_free_range(range);
    range = NULL;
    CHECK_ERR(btree_get_range(tree, 20, 10, &range, &n), OS_INVAL);

    for (i = 0; i < 100; i += 3) {
        CHECK_ERR(btree_remove(tree, i), OS_OK);
    }
    CHECK_ERR(btree_remove(tree, 0), OS_NOTFOUND);
    CHECK(btree_count(tree) == 66);
    CHECK(btree_check_invariants(tree));
    CHECK_ERR(btree_get(tree, 0, &value), OS_NOTFOUND);
    CHECK_ERR(btree_get(tree, 1, &value), OS_OK);
    CHECK(value == 4);

    CHECK_ERR(btree_close(tree), OS_OK);
    tree = NULL;

    CHECK_ERR(btree_open(vfs, DB_PATH, WAL_PATH, TEST_PAGE_SIZE, TEST_SLOTS,
                         &tree),
              OS_OK);
    CHECK(btree_count(tree) == 66);
    CHECK(btree_check_invariants(tree));
    for (i = 0; i < 100; i++) {
        if (i % 3 == 0) {
            CHECK_ERR(btree_get(tree, i, &value), OS_NOTFOUND);
        } else {
            CHECK_ERR(btree_get(tree, i, &value), OS_OK);
            CHECK(value == (uint64_t)(i * 3 + 1));
        }
    }
    for (i = 100; i < 120; i++) {
        CHECK_ERR(btree_put(tree, i, (uint64_t)(i * 3 + 1)), OS_OK);
    }
    CHECK(btree_check_invariants(tree));
    CHECK_ERR(btree_close(tree), OS_OK);
    tree = NULL;

    CHECK_ERR(btree_open(vfs, DB_PATH, WAL_PATH, TEST_PAGE_SIZE, TEST_SLOTS,
                         &tree),
              OS_OK);
    CHECK(btree_count(tree) == 86);
    CHECK(btree_check_invariants(tree));
    for (i = 100; i < 120; i++) {
        CHECK_ERR(btree_get(tree, i, &value), OS_OK);
        CHECK(value == (uint64_t)(i * 3 + 1));
    }
    CHECK_ERR(btree_close(tree), OS_OK);
    cleanup_all(vfs);
}

static void test_empty_and_page_reuse(const os_vfs *vfs) {
    BTree *tree = NULL;
    uint64_t value = 0;
    int i;

    cleanup_all(vfs);
    CHECK_ERR(btree_create(vfs, DB_PATH, WAL_PATH, TEST_PAGE_SIZE, 2, &tree),
              OS_OK);
    for (i = 0; i < 40; i++) {
        CHECK_ERR(btree_put(tree, i, (uint64_t)(i + 5)), OS_OK);
    }
    CHECK(btree_check_invariants(tree));

    for (i = 0; i < 40; i++) {
        CHECK_ERR(btree_remove(tree, i), OS_OK);
    }
    CHECK(btree_count(tree) == 0);
    CHECK(btree_height(tree) == 1);
    CHECK(btree_check_invariants(tree));
    CHECK_ERR(btree_get(tree, 0, &value), OS_NOTFOUND);

    /* Reinsert after freeing pages to exercise freelist reuse. */
    for (i = 100; i < 140; i++) {
        CHECK_ERR(btree_put(tree, i, (uint64_t)(i + 7)), OS_OK);
    }
    CHECK(btree_check_invariants(tree));
    CHECK_ERR(btree_close(tree), OS_OK);
    tree = NULL;

    CHECK_ERR(btree_open(vfs, DB_PATH, WAL_PATH, TEST_PAGE_SIZE, 2, &tree),
              OS_OK);
    CHECK(btree_count(tree) == 40);
    CHECK(btree_check_invariants(tree));
    for (i = 100; i < 140; i++) {
        CHECK_ERR(btree_get(tree, i, &value), OS_OK);
        CHECK(value == (uint64_t)(i + 7));
    }
    CHECK_ERR(btree_close(tree), OS_OK);
    cleanup_all(vfs);
}

static void test_wal_replay_and_partial_tail(const os_vfs *vfs) {
    BTree *tree = NULL;
    BTree *snapshot = NULL;
    uint64_t value = 0;
    int i;

    cleanup_all(vfs);
    CHECK_ERR(btree_create(vfs, DB_PATH, WAL_PATH, TEST_PAGE_SIZE, TEST_SLOTS,
                           &tree),
              OS_OK);
    for (i = 0; i < 60; i++) {
        CHECK_ERR(btree_put(tree, i, (uint64_t)(i * 10 + 1)), OS_OK);
    }
    for (i = 5; i <= 10; i++) {
        CHECK_ERR(btree_remove(tree, i), OS_OK);
    }

    /* Copy committed WAL + base data file without flushing cache pages. */
    copy_file(vfs, DB_PATH, SNAP_DB);
    copy_file(vfs, WAL_META, SNAP_WAL_META);
    copy_file(vfs, WAL_LOG, SNAP_WAL_LOG);
    append_garbage(vfs, SNAP_WAL_LOG);

    CHECK_ERR(btree_open(vfs, SNAP_DB, SNAP_WAL, TEST_PAGE_SIZE, 4,
                         &snapshot),
              OS_OK);
    CHECK(btree_count(snapshot) == 54);
    CHECK(btree_check_invariants(snapshot));
    for (i = 0; i < 60; i++) {
        if (i >= 5 && i <= 10) {
            CHECK_ERR(btree_get(snapshot, i, &value), OS_NOTFOUND);
        } else {
            CHECK_ERR(btree_get(snapshot, i, &value), OS_OK);
            CHECK(value == (uint64_t)(i * 10 + 1));
        }
    }
    CHECK_ERR(btree_close(snapshot), OS_OK);
    CHECK_ERR(btree_close(tree), OS_OK);
    cleanup_all(vfs);
}

static void test_checkpoint(const os_vfs *vfs) {
    BTree *tree = NULL;
    BTree *snapshot = NULL;
    os_file_info info;
    uint64_t value = 0;
    int i;

    cleanup_all(vfs);
    CHECK_ERR(btree_create(vfs, DB_PATH, WAL_PATH, TEST_PAGE_SIZE, TEST_SLOTS,
                           &tree),
              OS_OK);
    for (i = 0; i < 70; i++) {
        CHECK_ERR(btree_put(tree, i, (uint64_t)(i + 1000)), OS_OK);
    }
    CHECK_ERR(btree_checkpoint(tree), OS_OK);
    CHECK_ERR(vfs->path_info(vfs, WAL_META, &info), OS_OK);
    CHECK(info.size >= 1024);

    for (i = 70; i < 100; i++) {
        CHECK_ERR(btree_put(tree, i, (uint64_t)(i + 1000)), OS_OK);
    }
    CHECK_ERR(btree_checkpoint(tree), OS_OK);

    /* After checkpoint the data file alone must contain the full state; the
     * WAL side files are empty (a missing WAL is now an open error). */
    copy_file(vfs, DB_PATH, SNAP_DB);
    copy_file(vfs, WAL_META, SNAP_WAL_META);
    copy_file(vfs, WAL_LOG, SNAP_WAL_LOG);
    CHECK_ERR(btree_open(vfs, SNAP_DB, SNAP_WAL, TEST_PAGE_SIZE, TEST_SLOTS,
                         &snapshot),
              OS_OK);
    CHECK(btree_count(snapshot) == 100);
    CHECK(btree_check_invariants(snapshot));
    for (i = 0; i < 100; i++) {
        CHECK_ERR(btree_get(snapshot, i, &value), OS_OK);
        CHECK(value == (uint64_t)(i + 1000));
    }
    CHECK_ERR(btree_close(snapshot), OS_OK);

    CHECK_ERR(btree_close(tree), OS_OK);
    tree = NULL;

    CHECK_ERR(btree_open(vfs, DB_PATH, WAL_PATH, TEST_PAGE_SIZE, TEST_SLOTS,
                         &tree),
              OS_OK);
    CHECK(btree_count(tree) == 100);
    CHECK(btree_check_invariants(tree));
    for (i = 0; i < 100; i++) {
        CHECK_ERR(btree_get(tree, i, &value), OS_OK);
        CHECK(value == (uint64_t)(i + 1000));
    }
    CHECK_ERR(btree_close(tree), OS_OK);
    cleanup_all(vfs);
}

int main(void) {
    const os_vfs *vfs = os_default_vfs();
    CHECK(vfs != NULL);
    printf("storage vfs: %s\n", vfs->name);

    test_basic_and_reopen(vfs);
    test_empty_and_page_reuse(vfs);
    test_wal_replay_and_partial_tail(vfs);
    test_checkpoint(vfs);

    if (failures == 0) {
        printf("pager_btree: ALL TESTS PASSED\n");
        return 0;
    }
    printf("pager_btree: %d FAILURES\n", failures);
    return 1;
}
