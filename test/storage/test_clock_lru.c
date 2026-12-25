/*
 * test_clock_lru.c - portable tests for the CLOCK page cache over os_vfs.
 *
 * Most tests use an in-memory mock VFS so reads, writes, syncs, and I/O
 * failures can be observed and injected deterministically. One integration
 * test exercises the real default VFS backend.
 */
#include <os/os.h>
#include <storage/clock_lru.h>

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

#define TEST_PAGE_SIZE 64
#define MOCK_MAX_PAGES 32

typedef struct MockVfs MockVfs;

typedef struct MockFile {
    os_file base;
    MockVfs *mock;
} MockFile;

struct MockVfs {
    os_vfs vfs;
    uint8_t data[TEST_PAGE_SIZE * MOCK_MAX_PAGES];
    int64_t size;
    unsigned reads;
    unsigned writes;
    unsigned syncs;
    int fail_reads;
    int short_reads;
    int fail_writes;
    int fail_sync;
};

static int mock_close(os_file *file);
static int mock_read(os_file *file, void *buf, int amount, int64_t offset);
static int mock_write(os_file *file, const void *buf, int amount,
                      int64_t offset);
static int mock_sync(os_file *file, int flags);

static const os_io_methods mock_io_methods = {
    mock_close,
    mock_read,
    mock_write,
    NULL,
    mock_sync,
    NULL,
    NULL,
    NULL,
    NULL,
    NULL
};

static int mock_open(const os_vfs *vfs, const char *path, os_file *out_file,
                     int flags, int *out_flags) {
    MockFile *file;
    (void)path;
    if (vfs == NULL || out_file == NULL) return OS_ERROR;
    file = (MockFile *)out_file;
    memset(file, 0, sizeof(*file));
    file->base.methods = &mock_io_methods;
    file->mock = (MockVfs *)vfs->app_data;
    if (out_flags != NULL) *out_flags = flags;
    return OS_OK;
}

static int mock_close(os_file *file) {
    (void)file;
    return OS_OK;
}

static int mock_read(os_file *file, void *buf, int amount, int64_t offset) {
    MockFile *mf = (MockFile *)file;
    MockVfs *m = mf->mock;
    int n;

    m->reads++;
    if (m->fail_reads) return OS_IOERR;
    if (buf == NULL || amount < 0 || offset < 0) return OS_ERROR;
    if (amount == 0) return 0;
    if (offset >= m->size) return 0;

    {
        int64_t avail = m->size - offset;
        n = (amount < avail) ? amount : (int)avail;
    }
    if ((size_t)offset + (size_t)n > sizeof(m->data)) return OS_IOERR;
    memcpy(buf, m->data + (size_t)offset, (size_t)n);
    if (m->short_reads && n > 0) return n - 1;
    return n;
}

static int mock_write(os_file *file, const void *buf, int amount,
                      int64_t offset) {
    MockFile *mf = (MockFile *)file;
    MockVfs *m = mf->mock;

    m->writes++;
    if (m->fail_writes) return OS_IOERR;
    if (buf == NULL || amount < 0 || offset < 0) return OS_ERROR;
    if ((size_t)offset + (size_t)amount > sizeof(m->data)) return OS_IOERR;
    memcpy(m->data + (size_t)offset, buf, (size_t)amount);
    if (offset + amount > m->size) m->size = offset + amount;
    return amount;
}

static int mock_sync(os_file *file, int flags) {
    MockFile *mf = (MockFile *)file;
    MockVfs *m = mf->mock;
    (void)flags;
    m->syncs++;
    if (m->fail_sync) return OS_ERROR;
    return OS_OK;
}

static void mock_init(MockVfs *m) {
    memset(m, 0, sizeof(*m));
    m->vfs.name = "mock";
    m->vfs.os_file_size = sizeof(MockFile);
    m->vfs.max_pathname = 256;
    m->vfs.app_data = m;
    m->vfs.open = mock_open;
}

static void mock_put_page(MockVfs *m, uint64_t page_id, uint8_t value) {
    size_t off = (size_t)page_id * TEST_PAGE_SIZE;
    if (page_id >= MOCK_MAX_PAGES) return;
    memset(m->data + off, value, TEST_PAGE_SIZE);
    if (m->size < (int64_t)(off + TEST_PAGE_SIZE)) {
        m->size = (int64_t)(off + TEST_PAGE_SIZE);
    }
}

static int mock_page_all(const MockVfs *m, uint64_t page_id, uint8_t value) {
    size_t off = (size_t)page_id * TEST_PAGE_SIZE;
    size_t i;
    for (i = 0; i < TEST_PAGE_SIZE; i++) {
        if (m->data[off + i] != value) return 0;
    }
    return 1;
}

static void test_miss_load_and_hit(void) {
    MockVfs m;
    Lru *lru = NULL;
    LruFrame *f = NULL;

    mock_init(&m);
    mock_put_page(&m, 3, 0x33);

    CHECK_ERR(lru_open(&m.vfs, "db", TEST_PAGE_SIZE, 2, &lru), OS_OK);
    CHECK(lru != NULL);

    CHECK_ERR(lru_fetch(lru, 3, &f), OS_OK);
    CHECK(f != NULL);
    CHECK(f->valid);
    CHECK(!f->dirty);
    CHECK(f->pin_count == 1);
    CHECK(f->page_id == 3);
    CHECK(memcmp(f->data, m.data + 3 * TEST_PAGE_SIZE, TEST_PAGE_SIZE) == 0);
    CHECK(m.reads == 1);

    CHECK_ERR(lru_unpin(lru, f, false), OS_OK);
    CHECK(f->pin_count == 0);

    CHECK_ERR(lru_fetch(lru, 3, &f), OS_OK);
    CHECK(f->pin_count == 1);
    CHECK(m.reads == 1);   /* Resident hit: no additional read. */
    CHECK_ERR(lru_unpin(lru, f, false), OS_OK);

    CHECK_ERR(lru_close(lru), OS_OK);
}

static void test_dirty_eviction_writeback(void) {
    MockVfs m;
    Lru *lru = NULL;
    LruFrame *f = NULL;

    mock_init(&m);
    mock_put_page(&m, 0, 0x10);
    mock_put_page(&m, 1, 0x11);
    mock_put_page(&m, 2, 0x12);

    CHECK_ERR(lru_open(&m.vfs, "db", TEST_PAGE_SIZE, 2, &lru), OS_OK);
    CHECK_ERR(lru_fetch(lru, 0, &f), OS_OK);
    memset(f->data, 0xA5, TEST_PAGE_SIZE);
    CHECK_ERR(lru_unpin(lru, f, true), OS_OK);

    CHECK_ERR(lru_fetch(lru, 1, &f), OS_OK);
    CHECK_ERR(lru_unpin(lru, f, false), OS_OK);
    CHECK(m.writes == 0);

    /* Evicts dirty page 0 (after CLOCK gives it its second chance). */
    CHECK_ERR(lru_fetch(lru, 2, &f), OS_OK);
    CHECK(f->page_id == 2);
    CHECK(m.writes == 1);
    CHECK(mock_page_all(&m, 0, 0xA5));
    CHECK_ERR(lru_unpin(lru, f, false), OS_OK);

    CHECK_ERR(lru_invalidate_all(lru), OS_OK);
    CHECK(lru_lookup(lru, 0) < 0);
    CHECK_ERR(lru_fetch(lru, 0, &f), OS_OK);
    CHECK(mock_page_all(&m, 0, 0xA5));
    CHECK(memcmp(f->data, m.data, TEST_PAGE_SIZE) == 0);
    CHECK_ERR(lru_unpin(lru, f, false), OS_OK);
    CHECK_ERR(lru_close(lru), OS_OK);
}

static void test_clean_eviction_no_write(void) {
    MockVfs m;
    Lru *lru = NULL;
    LruFrame *f = NULL;

    mock_init(&m);
    mock_put_page(&m, 0, 0x20);
    mock_put_page(&m, 1, 0x21);
    mock_put_page(&m, 2, 0x22);

    CHECK_ERR(lru_open(&m.vfs, "db", TEST_PAGE_SIZE, 2, &lru), OS_OK);
    CHECK_ERR(lru_fetch(lru, 0, &f), OS_OK);
    CHECK_ERR(lru_unpin(lru, f, false), OS_OK);
    CHECK_ERR(lru_fetch(lru, 1, &f), OS_OK);
    CHECK_ERR(lru_unpin(lru, f, false), OS_OK);
    CHECK_ERR(lru_fetch(lru, 2, &f), OS_OK);
    CHECK_ERR(lru_unpin(lru, f, false), OS_OK);
    CHECK(m.writes == 0);
    CHECK_ERR(lru_close(lru), OS_OK);
    CHECK(m.writes == 0);
}

static void test_pins_and_exhaustion(void) {
    MockVfs m;
    Lru *lru = NULL;
    LruFrame *f = NULL;
    LruFrame *pinned = NULL;
    LruFrame *pinned0 = NULL;

    /* A pinned frame is skipped; an unpinned dirty frame is evicted. */
    mock_init(&m);
    mock_put_page(&m, 0, 0x30);
    mock_put_page(&m, 1, 0x31);
    mock_put_page(&m, 2, 0x32);
    CHECK_ERR(lru_open(&m.vfs, "db", TEST_PAGE_SIZE, 2, &lru), OS_OK);
    CHECK_ERR(lru_fetch(lru, 0, &f), OS_OK);
    memset(f->data, 0xB6, TEST_PAGE_SIZE);
    CHECK_ERR(lru_unpin(lru, f, true), OS_OK);
    CHECK_ERR(lru_fetch(lru, 1, &pinned), OS_OK);
    CHECK_ERR(lru_fetch(lru, 2, &f), OS_OK);
    CHECK(pinned->page_id == 1);
    CHECK(pinned->valid && pinned->pin_count == 1);
    CHECK(f->page_id == 2);
    CHECK(m.writes == 1);
    CHECK_ERR(lru_unpin(lru, f, false), OS_OK);
    CHECK_ERR(lru_unpin(lru, pinned, false), OS_OK);
    CHECK_ERR(lru_close(lru), OS_OK);

    /* All frames pinned: exhaustion is reported without spinning or evicting. */
    mock_init(&m);
    mock_put_page(&m, 0, 0x40);
    mock_put_page(&m, 1, 0x41);
    mock_put_page(&m, 2, 0x42);
    CHECK_ERR(lru_open(&m.vfs, "db", TEST_PAGE_SIZE, 2, &lru), OS_OK);
    CHECK_ERR(lru_fetch(lru, 0, &f), OS_OK);
    memset(f->data, 0xC7, TEST_PAGE_SIZE);
    CHECK_ERR(lru_unpin(lru, f, true), OS_OK);
    CHECK_ERR(lru_fetch(lru, 0, &pinned0), OS_OK); /* Pin dirty page 0. */
    CHECK_ERR(lru_fetch(lru, 1, &pinned), OS_OK);  /* Pin page 1. */
    CHECK_ERR(lru_fetch(lru, 2, &f), OS_BUSY);
    CHECK(m.reads == 2);   /* 0 and 1 loaded; failed fetch read nothing. */
    CHECK(m.writes == 0);
    CHECK(lru_lookup(lru, 0) >= 0);
    CHECK(lru_lookup(lru, 1) >= 0);
    CHECK(lru_lookup(lru, 2) < 0);
    CHECK_ERR(lru_unpin(lru, pinned, false), OS_OK);
    CHECK_ERR(lru_unpin(lru, pinned0, false), OS_OK);
    CHECK_ERR(lru_fetch(lru, 2, &pinned), OS_OK);
    CHECK(pinned->page_id == 2);
    CHECK(m.writes == 1);   /* Dirty page 0 flushed during successful eviction. */
    CHECK(mock_page_all(&m, 0, 0xC7));
    CHECK_ERR(lru_unpin(lru, pinned, false), OS_OK);
    CHECK_ERR(lru_close(lru), OS_OK);
}

static void test_clock_reference_bit(void) {
    MockVfs m;
    Lru *lru = NULL;
    LruFrame *f = NULL;

    mock_init(&m);
    mock_put_page(&m, 0, 0x50);
    mock_put_page(&m, 1, 0x51);
    mock_put_page(&m, 2, 0x52);
    mock_put_page(&m, 3, 0x53);
    mock_put_page(&m, 4, 0x54);

    CHECK_ERR(lru_open(&m.vfs, "db", TEST_PAGE_SIZE, 3, &lru), OS_OK);
    CHECK_ERR(lru_fetch(lru, 0, &f), OS_OK);
    CHECK_ERR(lru_unpin(lru, f, false), OS_OK);
    CHECK_ERR(lru_fetch(lru, 1, &f), OS_OK);
    CHECK_ERR(lru_unpin(lru, f, false), OS_OK);
    CHECK_ERR(lru_fetch(lru, 2, &f), OS_OK);
    CHECK_ERR(lru_unpin(lru, f, false), OS_OK);

    /* Filling page 3 clears the initial ref bits and evicts page 0. */
    CHECK_ERR(lru_fetch(lru, 3, &f), OS_OK);
    CHECK_ERR(lru_unpin(lru, f, false), OS_OK);
    CHECK(lru_lookup(lru, 0) < 0);
    CHECK(lru_lookup(lru, 1) >= 0);
    CHECK(lru_lookup(lru, 2) >= 0);

    /* Re-reference page 1 so it gets a second chance over page 2. */
    CHECK_ERR(lru_fetch(lru, 1, &f), OS_OK);
    CHECK_ERR(lru_unpin(lru, f, false), OS_OK);
    CHECK_ERR(lru_fetch(lru, 4, &f), OS_OK);
    CHECK_ERR(lru_unpin(lru, f, false), OS_OK);
    CHECK(lru_lookup(lru, 1) >= 0);
    CHECK(lru_lookup(lru, 2) < 0);
    CHECK(lru_lookup(lru, 4) >= 0);

    CHECK_ERR(lru_close(lru), OS_OK);
}

static void test_write_failure_preserves_dirty(void) {
    MockVfs m;
    Lru *lru = NULL;
    LruFrame *f = NULL;
    const LruFrame *resident;

    mock_init(&m);
    mock_put_page(&m, 0, 0x60);
    mock_put_page(&m, 1, 0x61);

    CHECK_ERR(lru_open(&m.vfs, "db", TEST_PAGE_SIZE, 1, &lru), OS_OK);
    CHECK_ERR(lru_fetch(lru, 0, &f), OS_OK);
    memset(f->data, 0x0D, TEST_PAGE_SIZE);
    CHECK_ERR(lru_unpin(lru, f, true), OS_OK);

    m.fail_writes = 1;
    CHECK_ERR(lru_fetch(lru, 1, &f), OS_IOERR);
    CHECK(f == NULL);
    CHECK(lru_lookup(lru, 0) >= 0);
    resident = lru_frame_at(lru, (size_t)lru_lookup(lru, 0));
    CHECK(resident != NULL);
    CHECK(resident->valid);
    CHECK(resident->dirty);
    CHECK(mock_page_all(&m, 0, 0x60));
    {
        size_t i;
        int intact = 1;
        for (i = 0; i < TEST_PAGE_SIZE; i++) {
            if (((const uint8_t *)resident->data)[i] != 0x0D) intact = 0;
        }
        CHECK(intact);
    }

    m.fail_writes = 0;
    CHECK_ERR(lru_fetch(lru, 1, &f), OS_OK);
    CHECK(f->page_id == 1);
    CHECK(m.writes == 2);   /* One failed attempt + one successful retry. */
    CHECK(mock_page_all(&m, 0, 0x0D));
    CHECK_ERR(lru_unpin(lru, f, false), OS_OK);
    CHECK_ERR(lru_close(lru), OS_OK);
}

static void test_read_failure_leaves_frame_invalid(void) {
    MockVfs m;
    Lru *lru = NULL;
    LruFrame *f = NULL;

    mock_init(&m);
    mock_put_page(&m, 0, 0x70);

    CHECK_ERR(lru_open(&m.vfs, "db", TEST_PAGE_SIZE, 1, &lru), OS_OK);

    m.fail_reads = 1;
    CHECK_ERR(lru_fetch(lru, 0, &f), OS_IOERR);
    CHECK(f == NULL);
    CHECK(lru_lookup(lru, 0) < 0);
    CHECK(lru_frame_at(lru, 0) != NULL);
    CHECK(!lru_frame_at(lru, 0)->valid);

    /* A short read is also an error and does not validate the frame. */
    m.fail_reads = 0;
    m.short_reads = 1;
    CHECK_ERR(lru_fetch(lru, 0, &f), OS_IOERR);
    CHECK(lru_lookup(lru, 0) < 0);
    CHECK(!lru_frame_at(lru, 0)->valid);

    m.short_reads = 0;
    CHECK_ERR(lru_fetch(lru, 0, &f), OS_OK);
    CHECK(f->valid);
    CHECK(memcmp(f->data, m.data, TEST_PAGE_SIZE) == 0);
    CHECK_ERR(lru_unpin(lru, f, false), OS_OK);
    CHECK_ERR(lru_close(lru), OS_OK);
}

static void test_flush_all_and_sync(void) {
    MockVfs m;
    Lru *lru = NULL;
    LruFrame *f = NULL;

    mock_init(&m);
    mock_put_page(&m, 0, 0x80);
    mock_put_page(&m, 1, 0x81);
    mock_put_page(&m, 2, 0x82);

    CHECK_ERR(lru_open(&m.vfs, "db", TEST_PAGE_SIZE, 3, &lru), OS_OK);
    CHECK_ERR(lru_fetch(lru, 0, &f), OS_OK);
    CHECK_ERR(lru_unpin(lru, f, false), OS_OK);
    CHECK_ERR(lru_fetch(lru, 1, &f), OS_OK);
    CHECK_ERR(lru_unpin(lru, f, false), OS_OK);
    CHECK_ERR(lru_fetch(lru, 2, &f), OS_OK);
    CHECK_ERR(lru_unpin(lru, f, false), OS_OK);

    CHECK_ERR(lru_fetch(lru, 0, &f), OS_OK);
    memset(f->data, 0x91, TEST_PAGE_SIZE);
    CHECK_ERR(lru_unpin(lru, f, true), OS_OK);
    CHECK_ERR(lru_fetch(lru, 1, &f), OS_OK);
    memset(f->data, 0x92, TEST_PAGE_SIZE);
    CHECK_ERR(lru_unpin(lru, f, true), OS_OK);

    m.writes = 0;
    m.syncs = 0;
    CHECK_ERR(lru_flush_all(lru, false), OS_OK);
    CHECK(m.writes == 2);
    CHECK(m.syncs == 0);
    CHECK(mock_page_all(&m, 0, 0x91));
    CHECK(mock_page_all(&m, 1, 0x92));
    CHECK(mock_page_all(&m, 2, 0x82));

    CHECK_ERR(lru_flush_all(lru, false), OS_OK);
    CHECK(m.writes == 2);   /* Clean frames are not rewritten. */

    CHECK_ERR(lru_fetch(lru, 0, &f), OS_OK);
    memset(f->data, 0x93, TEST_PAGE_SIZE);
    CHECK_ERR(lru_unpin(lru, f, true), OS_OK);
    CHECK_ERR(lru_flush_all(lru, true), OS_OK);
    CHECK(m.writes == 3);
    CHECK(m.syncs == 1);
    CHECK(mock_page_all(&m, 0, 0x93));
    CHECK_ERR(lru_close(lru), OS_OK);
}

static void test_close_failure_keeps_dirty_data(void) {
    MockVfs m;
    Lru *lru = NULL;
    LruFrame *f = NULL;
    const LruFrame *resident;

    mock_init(&m);
    mock_put_page(&m, 0, 0xA0);

    CHECK_ERR(lru_open(&m.vfs, "db", TEST_PAGE_SIZE, 1, &lru), OS_OK);
    CHECK_ERR(lru_fetch(lru, 0, &f), OS_OK);
    memset(f->data, 0xE1, TEST_PAGE_SIZE);
    CHECK_ERR(lru_unpin(lru, f, true), OS_OK);

    m.fail_writes = 1;
    CHECK_ERR(lru_close(lru), OS_IOERR);
    CHECK(lru_lookup(lru, 0) >= 0);
    resident = lru_frame_at(lru, (size_t)lru_lookup(lru, 0));
    CHECK(resident->valid && resident->dirty);
    CHECK(mock_page_all(&m, 0, 0xA0));

    m.fail_writes = 0;
    CHECK_ERR(lru_close(lru), OS_OK);
    CHECK(mock_page_all(&m, 0, 0xE1));
}

static void test_configured_slot_count_and_invalidate(void) {
    MockVfs m;
    Lru *lru = NULL;
    LruFrame *f = NULL;
    int i;

    mock_init(&m);
    for (i = 0; i < 8; i++) mock_put_page(&m, (uint64_t)i, (uint8_t)(0xB0 + i));

    CHECK_ERR(lru_open(&m.vfs, "db", TEST_PAGE_SIZE, 8, &lru), OS_OK);
    CHECK(lru_slot_count(lru) == 8);
    for (i = 0; i < 8; i++) {
        CHECK_ERR(lru_fetch(lru, (uint64_t)i, &f), OS_OK);
        CHECK(f->page_id == (uint64_t)i);
        CHECK_ERR(lru_unpin(lru, f, false), OS_OK);
        CHECK(lru_lookup(lru, (uint64_t)i) >= 0);
        CHECK(lru_frame_at(lru, (size_t)i) != NULL);
    }

    CHECK_ERR(lru_invalidate_all(lru), OS_OK);
    for (i = 0; i < 8; i++) CHECK(lru_lookup(lru, (uint64_t)i) < 0);
    CHECK(lru_lookup(lru, 999) < 0);

    /* Pinned frames block invalidate_all and dirty invalidate flushes first. */
    CHECK_ERR(lru_fetch(lru, 0, &f), OS_OK);
    memset(f->data, 0xF2, TEST_PAGE_SIZE);
    CHECK_ERR(lru_unpin(lru, f, true), OS_OK);
    m.fail_writes = 1;
    CHECK_ERR(lru_invalidate(lru, 0), OS_IOERR);
    CHECK(lru_lookup(lru, 0) >= 0);
    m.fail_writes = 0;
    CHECK_ERR(lru_invalidate(lru, 0), OS_OK);
    CHECK(lru_lookup(lru, 0) < 0);
    CHECK(mock_page_all(&m, 0, 0xF2));

    CHECK_ERR(lru_fetch(lru, 1, &f), OS_OK);
    CHECK_ERR(lru_invalidate_all(lru), OS_BUSY);
    CHECK(lru_lookup(lru, 1) >= 0);
    CHECK_ERR(lru_unpin(lru, f, false), OS_OK);
    CHECK_ERR(lru_invalidate_all(lru), OS_OK);
    CHECK_ERR(lru_close(lru), OS_OK);
}

typedef struct GateCtx {
    uint64_t durable;
    unsigned calls;
} GateCtx;

static int test_gate_cb(void *ctx, uint64_t page_id, uint64_t lsn) {
    GateCtx *g = (GateCtx *)ctx;
    (void)page_id;
    g->calls++;
    return (lsn <= g->durable) ? OS_OK : OS_BUSY;
}

static void test_write_gate_and_store_page(void) {
    MockVfs m;
    Lru *lru = NULL;
    LruFrame *f = NULL;
    GateCtx gate;
    uint8_t image[TEST_PAGE_SIZE];
    int rc;

    mock_init(&m);
    CHECK_ERR(lru_open(&m.vfs, "db", TEST_PAGE_SIZE, 1, &lru), OS_OK);
    gate.durable = 3;
    gate.calls = 0;
    CHECK_ERR(lru_set_write_gate(lru, test_gate_cb, &gate), OS_OK);

    memset(image, 0x5C, sizeof(image));
    CHECK_ERR(lru_store_page(lru, 0, image, 5), OS_OK);
    CHECK_ERR(lru_fetch(lru, 0, &f), OS_OK);
    CHECK(f->valid && f->dirty && f->lsn == 5);
    CHECK(memcmp(f->data, image, sizeof(image)) == 0);
    CHECK_ERR(lru_set_frame_lsn(lru, f, 5), OS_OK);
    CHECK_ERR(lru_unpin(lru, f, false), OS_OK);

    rc = lru_flush_all(lru, false);
    CHECK(rc == OS_BUSY);
    CHECK(gate.calls == 1);
    CHECK(m.writes == 0);
    CHECK(lru_frame_at(lru, 0)->dirty);

    gate.durable = 5;
    CHECK_ERR(lru_flush_all(lru, false), OS_OK);
    CHECK(gate.calls == 2);
    CHECK(m.writes == 1);
    CHECK(mock_page_all(&m, 0, 0x5C));
    CHECK(!lru_frame_at(lru, 0)->dirty);
    CHECK_ERR(lru_close(lru), OS_OK);
}

static void test_real_vfs(void) {
    const os_vfs *vfs = os_default_vfs();
    const char *path = "test_clock_lru_file.dat";
    const size_t page_size = 512;
    os_file *file;
    os_file_info info;
    Lru *lru = NULL;
    LruFrame *frame = NULL;
    char page[512];
    char buf[512];
    size_t i;

    CHECK(vfs != NULL);
    (void)vfs->path_info(vfs, ".", &info);

    (void)vfs->remove(vfs, path, 0);

    memset(page, 0x5A, sizeof(page));
    file = os_alloc_file(vfs);
    CHECK(file != NULL);
    CHECK_ERR(vfs->open(vfs, path, file,
                        OS_OPEN_CREATE | OS_OPEN_READWRITE, NULL), OS_OK);
    CHECK_ERR(file->methods->write(file, page, (int)sizeof(page), 0),
              (int)sizeof(page));
    memset(page, 0x6B, sizeof(page));
    CHECK_ERR(file->methods->write(file, page, (int)sizeof(page),
                                   (int64_t)sizeof(page)),
              (int)sizeof(page));
    CHECK_ERR(file->methods->close(file), OS_OK);

    CHECK_ERR(lru_open(vfs, path, page_size, 2, &lru), OS_OK);
    CHECK_ERR(lru_fetch(lru, 0, &frame), OS_OK);
    CHECK(frame->valid);
    for (i = 0; i < page_size; i++) CHECK(((uint8_t *)frame->data)[i] == 0x5A);
    memset(frame->data, 0x7E, page_size);
    CHECK_ERR(lru_unpin(lru, frame, true), OS_OK);

    CHECK_ERR(lru_fetch(lru, 1, &frame), OS_OK);
    for (i = 0; i < page_size; i++) CHECK(((uint8_t *)frame->data)[i] == 0x6B);
    CHECK_ERR(lru_unpin(lru, frame, false), OS_OK);
    CHECK_ERR(lru_close(lru), OS_OK);

    CHECK_ERR(vfs->open(vfs, path, file, OS_OPEN_READONLY, NULL), OS_OK);
    memset(buf, 0, sizeof(buf));
    CHECK_ERR(file->methods->read(file, buf, (int)sizeof(buf), 0),
              (int)sizeof(buf));
    for (i = 0; i < page_size; i++) CHECK((uint8_t)buf[i] == 0x7E);
    CHECK_ERR(file->methods->close(file), OS_OK);
    os_free_file(file);

    /* Opening a missing cache file fails rather than creating it. */
    {
        Lru *missing = NULL;
        CHECK(lru_open(vfs, "definitely_missing_clock_lru.dat",
                       page_size, 2, &missing) != OS_OK);
        CHECK(missing == NULL);
    }

    CHECK_ERR(vfs->remove(vfs, path, 0), OS_OK);
}

int main(void) {
    test_miss_load_and_hit();
    test_dirty_eviction_writeback();
    test_clean_eviction_no_write();
    test_pins_and_exhaustion();
    test_clock_reference_bit();
    test_write_failure_preserves_dirty();
    test_read_failure_leaves_frame_invalid();
    test_flush_all_and_sync();
    test_close_failure_keeps_dirty_data();
    test_configured_slot_count_and_invalidate();
    test_write_gate_and_store_page();
    test_real_vfs();

    if (failures == 0) {
        printf("clock_lru: ALL TESTS PASSED\n");
        return 0;
    }
    printf("clock_lru: %d FAILURES\n", failures);
    return 1;
}
