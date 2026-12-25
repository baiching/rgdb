/* test_mwal.c - VFS-backed mwal port tests. */
#include <os/os.h>
#include <storage/mwal.h>
#include <storage/pager.h>
#include <storage/wal.h>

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

typedef struct Collector {
    uint8_t buf[4096];
    size_t len;
    size_t max_chunk;
} Collector;

static size_t collect_cb(const void* log, size_t len, void* data) {
    Collector* c = (Collector*)data;
    size_t take = len;
    if (c->max_chunk > 0 && take > c->max_chunk) take = c->max_chunk;
    if (c->len + take <= sizeof(c->buf)) {
        memcpy(c->buf + c->len, log, take);
    }
    c->len += take;
    return take;
}

static uint64_t test_cksm(uint64_t cksm, const unsigned char* log, uint64_t len) {
    uint64_t i;
    for (i = 0; i < len; i++) {
        cksm ^= (uint64_t)log[i];
        cksm *= 1099511628211ULL;
    }
    return cksm;
}

static void make_paths(const char* prefix, char* meta, size_t meta_n,
                       char* log, size_t log_n) {
    snprintf(meta, meta_n, "%s.mwal.meta", prefix);
    snprintf(log, log_n, "%s.mwal.log", prefix);
}

static void remove_prefix(const os_vfs* vfs, const char* prefix) {
    char meta[128], log[128];
    make_paths(prefix, meta, sizeof(meta), log, sizeof(log));
    (void)vfs->remove(vfs, meta, 0);
    (void)vfs->remove(vfs, log, 0);
    /* Tolerate stale empty test directories left by interrupted runs. */
    if (vfs->rmdir != NULL) {
        (void)vfs->rmdir(vfs, meta);
        (void)vfs->rmdir(vfs, log);
    }
}

static void fill_pattern(uint8_t* buf, size_t len, uint8_t base) {
    size_t i;
    for (i = 0; i < len; i++) buf[i] = (uint8_t)(base + (i % 251));
}

static void corrupt_or_truncate_file(const os_vfs* vfs, const char* path,
                                     int truncate_to, int corrupt) {
    os_file* file = os_alloc_file(vfs);
    CHECK(file != NULL);
    if (file == NULL) return;
    CHECK_ERR(vfs->open(vfs, path, file, OS_OPEN_READWRITE, NULL), OS_OK);
    if (corrupt) {
        uint8_t b = 0;
        CHECK_ERR(file->methods->read(file, &b, 1, 0), 1);
        b ^= 0x5A;
        CHECK_ERR(file->methods->write(file, &b, 1, 0), 1);
    } else {
        CHECK_ERR(file->methods->truncate(file, truncate_to), OS_OK);
    }
    CHECK_ERR(file->methods->close(file), OS_OK);
    os_free_file(file);
}

static void test_wrap_replay_cache_partial(const os_vfs* vfs) {
    const char* prefix = "test_mwal_a";
    char meta[128], log[128];
    mwal_options_t* opts = mwal_options_create();
    mwal_t* wal = NULL;
    Collector c;
    uint8_t data1[100], data2[300], combined[400];
    uint8_t last256[256];
    uint8_t data2_44[256];

    remove_prefix(vfs, prefix);
    make_paths(prefix, meta, sizeof(meta), log, sizeof(log));
    CHECK(opts != NULL);
    opts->max_file_size = 256;
    opts->user_meta_size = 16;
    opts->ring_cache_size = 64;
    opts->log_prefix = prefix;

    fill_pattern(data1, sizeof(data1), 1);
    fill_pattern(data2, sizeof(data2), 101);
    memcpy(combined, data1, sizeof(data1));
    memcpy(combined + sizeof(data1), data2, sizeof(data2));
    memcpy(last256, combined + 144, sizeof(last256));
    memcpy(data2_44, data2 + 44, sizeof(data2_44));

    CHECK_ERR(mwal_open_vfs(vfs, ".", opts, &wal), 0);
    CHECK(wal != NULL);
    CHECK(mwal_user_meta(wal) != NULL);
    memset(mwal_user_meta(wal), 0x3C, 16);
    CHECK_ERR(mwal_sync_meta(wal), 0);

    CHECK_ERR(mwal_append(wal, data1, sizeof(data1)), 0);
    CHECK(mwal_start_offset(wal) == 0);
    CHECK(mwal_end_offset(wal) == 100);
    memset(&c, 0, sizeof(c));
    CHECK_ERR(mwal_replay(wal, 0, -1, collect_cb, &c), 0);
    CHECK(c.len == 100 && memcmp(c.buf, data1, 100) == 0);

    memset(&c, 0, sizeof(c));
    CHECK_ERR(mwal_replay(wal, 50, 30, collect_cb, &c), 0);
    CHECK(c.len == 30 && memcmp(c.buf, data1 + 50, 30) == 0);

    memset(&c, 0, sizeof(c));
    CHECK_ERR(mwal_replay(wal, 0, 0, collect_cb, &c), 0);
    CHECK(c.len == 0);
    memset(&c, 0, sizeof(c));
    CHECK_ERR(mwal_replay(wal, 0, 10, collect_cb, &c), 0);
    CHECK(c.len == 10 && memcmp(c.buf, data1, 10) == 0);
    CHECK_ERR(mwal_replay(wal, 101, 0, collect_cb, &c), MWAL_ERR_INVALID_OFFSET);

    memset(&c, 0, sizeof(c));
    c.max_chunk = 3;
    CHECK_ERR(mwal_replay(wal, 0, -1, collect_cb, &c), 0);
    CHECK(c.len == 100 && memcmp(c.buf, data1, 100) == 0);
    CHECK(mwal_clear_replay_cache(wal) == 0);

    CHECK_ERR(mwal_append(wal, data2, sizeof(data2)), 0);
    CHECK(mwal_start_offset(wal) == 144);
    CHECK(mwal_end_offset(wal) == 400);
    memset(&c, 0, sizeof(c));
    CHECK_ERR(mwal_replay(wal, 144, -1, collect_cb, &c), 0);
    CHECK(c.len == 256 && memcmp(c.buf, last256, 256) == 0);

    /* Replay from the ring-cache portion. */
    memset(&c, 0, sizeof(c));
    CHECK_ERR(mwal_replay(wal, 336, 64, collect_cb, &c), 0);
    CHECK(c.len == 64 && memcmp(c.buf, data2 + 236, 64) == 0);

    CHECK_ERR(mwal_sync(wal), 0);
    CHECK_ERR(mwal_close(wal), 0);
    wal = NULL;

    /* Reopen and verify metadata/user area/offsets. */
    CHECK_ERR(mwal_open_vfs(vfs, ".", opts, &wal), 0);
    CHECK(mwal_start_offset(wal) == 144);
    CHECK(mwal_end_offset(wal) == 400);
    {
        uint8_t* um = (uint8_t*)mwal_user_meta(wal);
        int i;
        for (i = 0; i < 16; i++) CHECK(um[i] == 0x3C);
    }
    memset(&c, 0, sizeof(c));
    CHECK_ERR(mwal_replay(wal, 144, 256, collect_cb, &c), 0);
    CHECK(c.len == 256 && memcmp(c.buf, data2_44, 256) == 0);
    CHECK_ERR(mwal_close(wal), 0);
    wal = NULL;

    /* Reopen with ring cache disabled. */
    opts->ring_cache_size = 0;
    CHECK_ERR(mwal_open_vfs(vfs, ".", opts, &wal), 0);
    memset(&c, 0, sizeof(c));
    CHECK_ERR(mwal_replay(wal, 144, 256, collect_cb, &c), 0);
    CHECK(c.len == 256 && memcmp(c.buf, data2_44, 256) == 0);
    CHECK_ERR(mwal_close(wal), 0);

    mwal_options_destroy(opts);
    remove_prefix(vfs, prefix);
}

static void test_reset(const os_vfs* vfs) {
    const char* prefix = "test_mwal_b";
    mwal_options_t* opts = mwal_options_create();
    mwal_t* wal = NULL;
    uint8_t data[50];
    Collector c;

    remove_prefix(vfs, prefix);
    opts->max_file_size = 128;
    opts->log_prefix = prefix;
    fill_pattern(data, sizeof(data), 7);
    CHECK_ERR(mwal_open_vfs(vfs, ".", opts, &wal), 0);
    CHECK_ERR(mwal_append(wal, data, 40), 0);
    CHECK_ERR(mwal_reset(wal, 1000, 0x123ULL), 0);
    CHECK(mwal_start_offset(wal) == 1000);
    CHECK(mwal_end_offset(wal) == 1000);
    CHECK(mwal_cksm(wal) == 0x123ULL);
    CHECK_ERR(mwal_append(wal, data, sizeof(data)), 0);
    CHECK(mwal_start_offset(wal) == 1000);
    CHECK(mwal_end_offset(wal) == 1050);
    memset(&c, 0, sizeof(c));
    CHECK_ERR(mwal_replay(wal, 1000, -1, collect_cb, &c), 0);
    CHECK(c.len == 50 && memcmp(c.buf, data, 50) == 0);
    CHECK_ERR(mwal_close(wal), 0);
    mwal_options_destroy(opts);
    remove_prefix(vfs, prefix);
}

static void test_truncation_meta_corruption_checksum(const os_vfs* vfs) {
    const char* pc = "test_mwal_c";
    const char* pd = "test_mwal_d";
    const char* pe = "test_mwal_e";
    char meta[128], log[128];
    mwal_options_t* opts = mwal_options_create();
    mwal_t* wal = NULL;
    uint8_t data[100];
    Collector c;

    fill_pattern(data, sizeof(data), 11);

    /* Corrupt metadata magic. */
    remove_prefix(vfs, pc);
    make_paths(pc, meta, sizeof(meta), log, sizeof(log));
    opts->max_file_size = 256;
    opts->log_prefix = pc;
    CHECK_ERR(mwal_open_vfs(vfs, ".", opts, &wal), 0);
    CHECK_ERR(mwal_append(wal, data, 80), 0);
    CHECK_ERR(mwal_sync(wal), 0);
    CHECK_ERR(mwal_close(wal), 0);
    corrupt_or_truncate_file(vfs, meta, 0, 1);
    CHECK_ERR(mwal_open_vfs(vfs, ".", opts, &wal), MWAL_ERR_CORRUPT_META);
    remove_prefix(vfs, pc);

    /* Externally truncated log. */
    remove_prefix(vfs, pd);
    make_paths(pd, meta, sizeof(meta), log, sizeof(log));
    opts->log_prefix = pd;
    CHECK_ERR(mwal_open_vfs(vfs, ".", opts, &wal), 0);
    CHECK_ERR(mwal_append(wal, data, 80), 0);
    CHECK_ERR(mwal_sync(wal), 0);
    CHECK_ERR(mwal_close(wal), 0);
    corrupt_or_truncate_file(vfs, log, 128, 0);
    CHECK_ERR(mwal_open_vfs(vfs, ".", opts, &wal),
              MWAL_ERR_MISMATCH_LOG_SIZE);
    remove_prefix(vfs, pd);

    /* Retained-window checksum verification. */
    remove_prefix(vfs, pe);
    make_paths(pe, meta, sizeof(meta), log, sizeof(log));
    opts->log_prefix = pe;
    opts->cksm_func = test_cksm;
    CHECK_ERR(mwal_open_vfs(vfs, ".", opts, &wal), 0);
    CHECK_ERR(mwal_append(wal, data, 80), 0);
    CHECK_ERR(mwal_sync(wal), 0);
    CHECK_ERR(mwal_close(wal), 0);
    CHECK_ERR(mwal_open_vfs(vfs, ".", opts, &wal), 0);
    memset(&c, 0, sizeof(c));
    CHECK_ERR(mwal_replay(wal, 0, -1, collect_cb, &c), 0);
    CHECK(c.len == 80 && memcmp(c.buf, data, 80) == 0);
    CHECK_ERR(mwal_close(wal), 0);
    corrupt_or_truncate_file(vfs, log, 0, 1);
    CHECK_ERR(mwal_open_vfs(vfs, ".", opts, &wal), MWAL_ERR_CORRUPT_LOG);
    remove_prefix(vfs, pe);

    mwal_options_destroy(opts);
}

#define WAL_TEST_PAGE_SIZE 512u
#define WAL_TEST_RING_SIZE (16u * 1024u * 1024u)

typedef struct WalCollector {
    uint64_t last_lsn;
    uint64_t pages;
    uint8_t values[64];
    int ordering_ok;
} WalCollector;

static int wal_collect_cb(void* ctx, uint64_t lsn, uint64_t page_id,
                          const uint8_t* data, size_t len) {
    WalCollector* c = (WalCollector*)ctx;
    if (len != WAL_TEST_PAGE_SIZE) return OS_INVAL;
    if (lsn < c->last_lsn) c->ordering_ok = 0;
    c->last_lsn = lsn;
    if (page_id < sizeof(c->values)) c->values[page_id] = data[0];
    c->pages++;
    return OS_OK;
}

static void remove_wal_prefix(const os_vfs* vfs, const char* prefix) {
    remove_prefix(vfs, prefix);
}

static void test_put_u16(uint8_t* p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
}

static void test_put_u32(uint8_t* p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static void test_put_u64(uint8_t* p, uint64_t v) {
    int i;
    for (i = 0; i < 8; i++) p[i] = (uint8_t)(v >> (8 * i));
}

/* Build a plausible v2 WAL record header prefix (48 bytes) for torn-tail
 * injection. */
static void make_wal_header(uint8_t* hdr, uint64_t lsn, uint32_t count,
                            uint32_t page_size) {
    uint64_t payload = (uint64_t)count * ((uint64_t)page_size + 8u);
    uint64_t record_len = WAL_RECORD_HEADER_SIZE + payload +
                          WAL_RECORD_TRAILER_SIZE;
    memset(hdr, 0, WAL_RECORD_HEADER_SIZE);
    test_put_u32(hdr + 0, WAL_RECORD_MAGIC);
    test_put_u16(hdr + 4, (uint16_t)WAL_FORMAT_VERSION);
    test_put_u16(hdr + 6, (uint16_t)WAL_RECORD_TYPE_COMMIT);
    test_put_u64(hdr + 8, lsn);
    test_put_u64(hdr + 16, lsn);
    test_put_u32(hdr + 24, count);
    test_put_u32(hdr + 28, page_size);
    test_put_u64(hdr + 32, payload);
    test_put_u64(hdr + 40, record_len);
}

static void inject_torn_header(const os_vfs* vfs, const char* prefix,
                               uint64_t lsn, size_t bytes) {
    mwal_options_t* opts = mwal_options_create();
    mwal_t* mwal = NULL;
    uint8_t hdr[WAL_RECORD_HEADER_SIZE];
    size_t n = bytes;
    if (n > sizeof(hdr)) n = sizeof(hdr);
    make_wal_header(hdr, lsn, 1, WAL_TEST_PAGE_SIZE);
    CHECK(opts != NULL);
    opts->max_file_size = WAL_TEST_RING_SIZE;
    opts->log_prefix = prefix;
    opts->disallow_overwrite = 1;
    CHECK_ERR(mwal_open_vfs(vfs, ".", opts, &mwal), 0);
    CHECK_ERR(mwal_append(mwal, hdr, n), 0);
    CHECK_ERR(mwal_sync(mwal), 0);
    CHECK_ERR(mwal_close(mwal), 0);
    mwal_options_destroy(opts);
}

/* Small fault-injecting VFS wrapper over the default VFS used by tests for
 * remove/write failure paths. Only the operations used by the storage layer
 * are wrapped; everything else forwards to the base vfs/file methods. */
typedef struct WrapVfs WrapVfs;

typedef struct WrapFile {
    uint8_t storage[1024]; /* Holds the concrete base os_file. */
    const os_io_methods* real;
    WrapVfs* owner;
    char path[256];
} WrapFile;

struct WrapVfs {
    os_vfs os;
    const os_vfs* base;
    int fail_remove;
    int fail_write;
    char fail_path[128];
    int open_count;
    int track_order;
    int order_violation;
    int log_sync_count;
    int meta_write_count;
};

static int wrap_write_fails(const WrapFile* wf) {
    return wf->owner->fail_write &&
           strstr(wf->path, wf->owner->fail_path) != NULL;
}

static int wrap_close(os_file* f) {
    WrapFile* wf = (WrapFile*)f;
    int rc = wf->real->close(f);
    if (rc == OS_OK) wf->owner->open_count--;
    return rc;
}

static int wrap_read(os_file* f, void* buf, int amount, int64_t offset) {
    WrapFile* wf = (WrapFile*)f;
    return wf->real->read(f, buf, amount, offset);
}

static int wrap_write(os_file* f, const void* buf, int amount,
                      int64_t offset) {
    WrapFile* wf = (WrapFile*)f;
    if (wrap_write_fails(wf)) return OS_IOERR;
    if (wf->owner->track_order && strstr(wf->path, ".mwal.meta") != NULL) {
        if (wf->owner->log_sync_count == 0) {
            wf->owner->order_violation = 1;
        }
        wf->owner->meta_write_count++;
    }
    return wf->real->write(f, buf, amount, offset);
}

static int wrap_truncate(os_file* f, int64_t size) {
    WrapFile* wf = (WrapFile*)f;
    return wf->real->truncate(f, size);
}

static int wrap_sync(os_file* f, int flags) {
    WrapFile* wf = (WrapFile*)f;
    if (wf->owner->track_order && strstr(wf->path, ".mwal.log") != NULL) {
        wf->owner->log_sync_count++;
    }
    return wf->real->sync(f, flags);
}

static int wrap_file_size(os_file* f, int64_t* out_size) {
    WrapFile* wf = (WrapFile*)f;
    return wf->real->file_size(f, out_size);
}

static int wrap_file_info(os_file* f, os_file_info* out_info) {
    WrapFile* wf = (WrapFile*)f;
    return wf->real->file_info(f, out_info);
}

static int wrap_lock(os_file* f, int lock_type) {
    WrapFile* wf = (WrapFile*)f;
    return wf->real->lock(f, lock_type);
}

static int wrap_unlock(os_file* f, int lock_type) {
    WrapFile* wf = (WrapFile*)f;
    return wf->real->unlock(f, lock_type);
}

static const os_io_methods wrap_io_methods = {
    wrap_close, wrap_read, wrap_write, wrap_truncate, wrap_sync,
    wrap_file_size, wrap_file_info, wrap_lock, wrap_unlock, NULL
};

static int wrap_open(const os_vfs* vfs, const char* path, os_file* out_file,
                     int flags, int* out_flags) {
    WrapVfs* wv = (WrapVfs*)vfs;
    WrapFile* wf = (WrapFile*)out_file;
    int rc = wv->base->open(wv->base, path, out_file, flags, out_flags);
    if (rc != OS_OK) return rc;
    wf->real = out_file->methods;
    wf->owner = wv;
    strncpy(wf->path, path, sizeof(wf->path) - 1);
    wf->path[sizeof(wf->path) - 1] = '\0';
    out_file->methods = &wrap_io_methods;
    wv->open_count++;
    return OS_OK;
}

static int wrap_remove(const os_vfs* vfs, const char* path, int sync_dir) {
    WrapVfs* wv = (WrapVfs*)vfs;
    if (wv->fail_remove) return OS_IOERR;
    return wv->base->remove(wv->base, path, sync_dir);
}

static void wrap_init(WrapVfs* wv, const os_vfs* base) {
    memset(wv, 0, sizeof(*wv));
    wv->os = *base;
    wv->base = base;
    wv->os.os_file_size = sizeof(WrapFile);
    wv->os.open = wrap_open;
    wv->os.remove = wrap_remove;
}

static void cleanup_wrap_paths(const os_vfs* vfs, const char* db_path,
                               const char* wal_prefix) {
    char meta[128], log[128];
    make_paths(wal_prefix, meta, sizeof(meta), log, sizeof(log));
    (void)vfs->remove(vfs, db_path, 0);
    (void)vfs->remove(vfs, meta, 0);
    (void)vfs->remove(vfs, log, 0);
}

static void flip_byte_at(const os_vfs* vfs, const char* path, int64_t off) {
    os_file* file = os_alloc_file(vfs);
    uint8_t b = 0;
    CHECK(file != NULL);
    if (file == NULL) return;
    CHECK_ERR(vfs->open(vfs, path, file, OS_OPEN_READWRITE, NULL), OS_OK);
    CHECK_ERR(file->methods->read(file, &b, 1, off), 1);
    b ^= 0x5A;
    CHECK_ERR(file->methods->write(file, &b, 1, off), 1);
    CHECK_ERR(file->methods->close(file), OS_OK);
    os_free_file(file);
}

static void test_wal_roundtrip_torn_tail_and_replay(const os_vfs* vfs) {
    const char* prefix = "test_wal_a";
    char meta[128], log[128];
    Wal* wal = NULL;
    uint8_t p1[WAL_TEST_PAGE_SIZE], p2[WAL_TEST_PAGE_SIZE];
    const uint8_t* pages1[1];
    const uint8_t* pages2[2];
    uint64_t ids1[1], ids2[2], ids3[1];
    WalCollector c;
    mwal_options_t* opts;
    mwal_t* mwal = NULL;
    uint8_t torn[20];
    int i;

    remove_wal_prefix(vfs, prefix);
    make_paths(prefix, meta, sizeof(meta), log, sizeof(log));
    memset(p1, 0x11, sizeof(p1));
    memset(p2, 0x22, sizeof(p2));
    pages1[0] = p1;
    pages2[0] = p1;
    pages2[1] = p2;
    ids1[0] = 1;
    ids2[0] = 3;
    ids2[1] = 2;
    ids3[0] = 4;

    CHECK_ERR(wal_create(vfs, prefix, WAL_TEST_PAGE_SIZE, &wal), OS_OK);
    CHECK(wal != NULL);
    CHECK_ERR(wal_append_txn(wal, 1, ids1, pages1, 1), OS_OK);
    CHECK_ERR(wal_sync_to(wal, 1), OS_OK);
    CHECK(wal_latest_lsn(wal) == 1 && wal_durable_lsn(wal) == 1);
    CHECK_ERR(wal_append_txn(wal, 2, ids2, pages2, 2), OS_OK);
    CHECK_ERR(wal_sync_to(wal, 2), OS_OK);
    CHECK(wal_latest_lsn(wal) == 2 && wal_durable_lsn(wal) == 2);
    CHECK(wal_size(wal) > 0);

    memset(&c, 0, sizeof(c));
    c.ordering_ok = 1;
    CHECK_ERR(wal_replay(wal, wal_collect_cb, &c), OS_OK);
    CHECK(c.pages == 3 && c.last_lsn == 2 && c.ordering_ok);
    CHECK(c.values[1] == 0x11 && c.values[2] == 0x22 && c.values[3] == 0x11);
    /* Repeated replay is deterministic and idempotent. */
    memset(&c, 0, sizeof(c));
    c.ordering_ok = 1;
    CHECK_ERR(wal_replay(wal, wal_collect_cb, &c), OS_OK);
    CHECK(c.pages == 3 && c.last_lsn == 2 && c.ordering_ok);
    CHECK_ERR(wal_close(wal), OS_OK);
    wal = NULL;

    /* Simulate a torn final record inside the logical WAL window. */
    opts = mwal_options_create();
    CHECK(opts != NULL);
    opts->max_file_size = WAL_TEST_RING_SIZE;
    opts->log_prefix = prefix;
    opts->disallow_overwrite = 1;
    CHECK_ERR(mwal_open_vfs(vfs, ".", opts, &mwal), 0);
    for (i = 0; i < (int)sizeof(torn); i++) torn[i] = (uint8_t)(0xE0 + i);
    CHECK_ERR(mwal_append(mwal, torn, sizeof(torn)), 0);
    CHECK_ERR(mwal_sync(mwal), 0);
    CHECK_ERR(mwal_close(mwal), 0);
    mwal_options_destroy(opts);

    /* Open must ignore the torn tail, replay the valid prefix, and a new
     * append must overwrite only the torn tail while preserving the prefix. */
    CHECK_ERR(wal_open(vfs, prefix, WAL_TEST_PAGE_SIZE, &wal), OS_OK);
    CHECK(wal_latest_lsn(wal) == 2 && wal_durable_lsn(wal) == 2);
    memset(&c, 0, sizeof(c));
    c.ordering_ok = 1;
    CHECK_ERR(wal_replay(wal, wal_collect_cb, &c), OS_OK);
    CHECK(c.pages == 3 && c.last_lsn == 2 && c.ordering_ok);
    CHECK_ERR(wal_append_txn(wal, 3, ids3, pages1, 1), OS_OK);
    CHECK_ERR(wal_sync_to(wal, 3), OS_OK);
    CHECK_ERR(wal_close(wal), OS_OK);
    wal = NULL;

    CHECK_ERR(wal_open(vfs, prefix, WAL_TEST_PAGE_SIZE, &wal), OS_OK);
    CHECK(wal_latest_lsn(wal) == 3);
    memset(&c, 0, sizeof(c));
    c.ordering_ok = 1;
    CHECK_ERR(wal_replay(wal, wal_collect_cb, &c), OS_OK);
    CHECK(c.pages == 4 && c.last_lsn == 3 && c.ordering_ok);
    CHECK(c.values[1] == 0x11 && c.values[2] == 0x22 && c.values[4] == 0x11);
    CHECK_ERR(wal_close(wal), OS_OK);
    remove_wal_prefix(vfs, prefix);
}

static void test_wal_corruption_and_missing(const os_vfs* vfs) {
    const char* prefix = "test_wal_b";
    const char* missing = "test_wal_missing";
    char meta[128], log[128];
    os_file_info info;
    Wal* wal = NULL;
    uint8_t page[WAL_TEST_PAGE_SIZE];
    const uint8_t* pages[1];
    uint64_t ids[1];
    uint64_t size = 0;

    remove_wal_prefix(vfs, prefix);
    remove_wal_prefix(vfs, missing);
    make_paths(prefix, meta, sizeof(meta), log, sizeof(log));
    memset(page, 0x33, sizeof(page));
    pages[0] = page;
    ids[0] = 1;

    CHECK_ERR(wal_create(vfs, prefix, WAL_TEST_PAGE_SIZE, &wal), OS_OK);
    CHECK_ERR(wal_append_txn(wal, 1, ids, pages, 1), OS_OK);
    CHECK_ERR(wal_sync_to(wal, 1), OS_OK);
    CHECK_ERR(wal_append_txn(wal, 2, ids, pages, 1), OS_OK);
    CHECK_ERR(wal_sync_to(wal, 2), OS_OK);
    size = wal_size(wal);
    CHECK_ERR(wal_close(wal), OS_OK);
    wal = NULL;

    /* Missing WAL must fail and must not silently create empty side files. */
    CHECK_ERR(wal_open(vfs, missing, WAL_TEST_PAGE_SIZE, &wal),
              OS_CANTOPEN);
    CHECK(wal == NULL);
    CHECK(vfs->path_info(vfs, "test_wal_missing.mwal.meta", &info) != OS_OK);
    CHECK(vfs->path_info(vfs, "test_wal_missing.mwal.log", &info) != OS_OK);

    /* Corrupt a payload byte inside the first record: interior corruption. */
    flip_byte_at(vfs, log, 60);
    CHECK_ERR(wal_open(vfs, prefix, WAL_TEST_PAGE_SIZE, &wal),
              WAL_ERR_CORRUPT);
    CHECK(wal == NULL);
    /* Failed open must not delete or rewrite the WAL. */
    CHECK_ERR(vfs->path_info(vfs, meta, &info), OS_OK);
    CHECK(info.size >= 1024);
    CHECK_ERR(vfs->path_info(vfs, log, &info), OS_OK);
    CHECK_ERR(wal_open(vfs, prefix, WAL_TEST_PAGE_SIZE, &wal),
              WAL_ERR_CORRUPT);
    remove_wal_prefix(vfs, prefix);

    /* Corrupt the final record's trailer: also corruption, not torn tail. */
    CHECK_ERR(wal_create(vfs, prefix, WAL_TEST_PAGE_SIZE, &wal), OS_OK);
    CHECK_ERR(wal_append_txn(wal, 1, ids, pages, 1), OS_OK);
    CHECK_ERR(wal_sync_to(wal, 1), OS_OK);
    size = wal_size(wal);
    CHECK_ERR(wal_close(wal), OS_OK);
    wal = NULL;
    flip_byte_at(vfs, log, (int64_t)size - 1);
    CHECK_ERR(wal_open(vfs, prefix, WAL_TEST_PAGE_SIZE, &wal),
              WAL_ERR_CORRUPT);
    remove_wal_prefix(vfs, prefix);
}

static void test_wal_append_validation(const os_vfs* vfs) {
    const char* prefix = "test_wal_c";
    Wal* wal = NULL;
    uint8_t page[WAL_TEST_PAGE_SIZE];
    const uint8_t* pages1[1];
    const uint8_t* pages_bad[2];
    uint64_t ids_bad[2];
    uint64_t ids[1];
    size_t big_count;
    uint64_t* big_ids;
    const uint8_t** big_pages;
    size_t i;
    int rc;

    remove_wal_prefix(vfs, prefix);
    memset(page, 0x44, sizeof(page));
    pages1[0] = page;
    pages_bad[0] = page;
    pages_bad[1] = page;
    ids[0] = 5;
    ids_bad[0] = 7;
    ids_bad[1] = 7;

    CHECK_ERR(wal_create(vfs, prefix, WAL_TEST_PAGE_SIZE, &wal), OS_OK);
    /* Cannot sync an LSN that has never been appended. */
    CHECK_ERR(wal_sync_to(wal, 1), OS_INVAL);
    CHECK(wal_durable_lsn(wal) == 0);
    CHECK_ERR(wal_append_txn(wal, 0, ids, pages1, 1), OS_INVAL);
    CHECK_ERR(wal_append_txn(wal, 1, ids_bad, pages_bad, 2), OS_INVAL);
    CHECK_ERR(wal_append_txn(wal, 1, ids, pages1, 1), OS_OK);
    CHECK_ERR(wal_append_txn(wal, 1, ids, pages1, 1), OS_BUSY);
    /* Cannot acknowledge beyond the pending record's LSN; pending remains. */
    CHECK_ERR(wal_sync_to(wal, 2), OS_INVAL);
    CHECK(wal_durable_lsn(wal) == 0);
    CHECK_ERR(wal_sync_to(wal, 1), OS_OK);
    CHECK(wal_durable_lsn(wal) == 1);
    CHECK_ERR(wal_sync_to(wal, 2), OS_INVAL);
    CHECK(wal_durable_lsn(wal) == 1);
    CHECK(wal_latest_lsn(wal) == 1);
    /* Duplicate / out-of-order LSN after commit. */
    CHECK_ERR(wal_append_txn(wal, 1, ids, pages1, 1), OS_INVAL);
    CHECK(wal_is_fatal(wal) == 0);

    /* A record larger than the bounded WAL can never fit. */
    big_count = (WAL_TEST_RING_SIZE / (WAL_TEST_PAGE_SIZE + 8u)) + 2u;
    big_ids = (uint64_t*)malloc(big_count * sizeof(uint64_t));
    big_pages = (const uint8_t**)malloc(big_count * sizeof(uint8_t*));
    CHECK(big_ids != NULL && big_pages != NULL);
    if (big_ids != NULL && big_pages != NULL) {
        for (i = 0; i < big_count; i++) {
            big_ids[i] = (uint64_t)i + 1;
            big_pages[i] = page;
        }
        rc = wal_append_txn(wal, 2, big_ids, big_pages, big_count);
        CHECK_ERR(rc, WAL_ERR_FULL);
        CHECK(wal_is_fatal(wal) == 0);
    }
    free(big_ids);
    free(big_pages);
    /* WAL_ERR_FULL is a clean refusal; a fitting append still works. */
    CHECK_ERR(wal_append_txn(wal, 2, ids, pages1, 1), OS_OK);
    CHECK_ERR(wal_sync_to(wal, 2), OS_OK);
    CHECK(wal_latest_lsn(wal) == 2);
    CHECK_ERR(wal_close(wal), OS_OK);
    remove_wal_prefix(vfs, prefix);
}

static void test_wal_full_refuses_wrap(const os_vfs* vfs) {
    const char* prefix = "test_wal_d";
    Wal* wal = NULL;
    uint8_t page[WAL_TEST_PAGE_SIZE];
    size_t count = 16500;
    uint64_t* ids;
    const uint8_t** pages;
    size_t i;
    WalCollector c;
    int rc;

    remove_wal_prefix(vfs, prefix);
    memset(page, 0x55, sizeof(page));
    ids = (uint64_t*)malloc(count * sizeof(uint64_t));
    pages = (const uint8_t**)malloc(count * sizeof(uint8_t*));
    CHECK(ids != NULL && pages != NULL);
    if (ids == NULL || pages == NULL) {
        free(ids);
        free(pages);
        return;
    }
    for (i = 0; i < count; i++) {
        ids[i] = (uint64_t)i + 1;
        pages[i] = page;
    }
    CHECK_ERR(wal_create(vfs, prefix, WAL_TEST_PAGE_SIZE, &wal), OS_OK);
    CHECK_ERR(wal_append_txn(wal, 1, ids, pages, count), OS_OK);
    CHECK_ERR(wal_sync_to(wal, 1), OS_OK);
    /* Would overwrite/silently wrap uncheckpointed record: refuse. */
    rc = wal_append_txn(wal, 2, ids, pages, count);
    CHECK_ERR(rc, WAL_ERR_FULL);
    CHECK(wal_is_fatal(wal) == 0);
    CHECK(wal_latest_lsn(wal) == 1);
    memset(&c, 0, sizeof(c));
    c.ordering_ok = 1;
    CHECK_ERR(wal_replay(wal, wal_collect_cb, &c), OS_OK);
    CHECK(c.pages == count && c.last_lsn == 1 && c.ordering_ok);

    /* Checkpoint-style truncation reclaims space; continuation still works. */
    CHECK_ERR(wal_truncate_empty(wal), OS_OK);
    CHECK(wal_size(wal) == 0 && wal_latest_lsn(wal) == 0);
    CHECK_ERR(wal_append_txn(wal, 2, ids, pages, count), OS_OK);
    CHECK_ERR(wal_sync_to(wal, 2), OS_OK);
    CHECK(wal_latest_lsn(wal) == 2);
    CHECK_ERR(wal_close(wal), OS_OK);
    free(ids);
    free(pages);
    remove_wal_prefix(vfs, prefix);
}

static void test_wal_torn_tail_lsn_high_water(const os_vfs* vfs) {
    const char* prefix = "test_wal_e";
    Wal* wal = NULL;
    uint8_t page[WAL_TEST_PAGE_SIZE];
    const uint8_t* pages[1];
    uint64_t ids[1];
    WalCollector c;

    remove_wal_prefix(vfs, prefix);
    memset(page, 0x66, sizeof(page));
    pages[0] = page;
    ids[0] = 1;
    CHECK_ERR(wal_create(vfs, prefix, WAL_TEST_PAGE_SIZE, &wal), OS_OK);
    CHECK_ERR(wal_append_txn(wal, 1, ids, pages, 1), OS_OK);
    CHECK_ERR(wal_sync_to(wal, 1), OS_OK);
    CHECK_ERR(wal_append_txn(wal, 2, ids, pages, 1), OS_OK);
    CHECK_ERR(wal_sync_to(wal, 2), OS_OK);
    CHECK_ERR(wal_close(wal), OS_OK);
    wal = NULL;

    /* Torn record with a valid header prefix claiming LSN 3. */
    inject_torn_header(vfs, prefix, 3, WAL_RECORD_HEADER_SIZE);

    CHECK_ERR(wal_open(vfs, prefix, WAL_TEST_PAGE_SIZE, &wal), OS_OK);
    CHECK(wal_latest_lsn(wal) == 2);
    CHECK(wal_durable_lsn(wal) == 2);
    CHECK(wal_highest_lsn(wal) == 3);
    memset(&c, 0, sizeof(c));
    c.ordering_ok = 1;
    CHECK_ERR(wal_replay(wal, wal_collect_cb, &c), OS_OK);
    CHECK(c.pages == 2 && c.last_lsn == 2 && c.ordering_ok);
    /* Attempted LSN 3 must not be reused; next accepted LSN is 4. */
    CHECK_ERR(wal_append_txn(wal, 3, ids, pages, 1), OS_INVAL);
    CHECK_ERR(wal_append_txn(wal, 4, ids, pages, 1), OS_OK);
    CHECK_ERR(wal_sync_to(wal, 4), OS_OK);
    CHECK_ERR(wal_close(wal), OS_OK);
    wal = NULL;
    CHECK_ERR(wal_open(vfs, prefix, WAL_TEST_PAGE_SIZE, &wal), OS_OK);
    CHECK(wal_latest_lsn(wal) == 4 && wal_highest_lsn(wal) == 4);
    CHECK_ERR(wal_close(wal), OS_OK);
    remove_wal_prefix(vfs, prefix);
}

static void test_pager_torn_tail_advances_next_lsn(const os_vfs* vfs) {
    const char* db = "test_wal_pager.dat";
    const char* prefix = "test_wal_pager";
    Pager* pager = NULL;
    PagerTxn* txn = NULL;
    uint64_t page_id = 0;
    uint8_t* data = NULL;

    cleanup_wrap_paths(vfs, db, prefix);
    CHECK_ERR(pager_create(vfs, db, prefix, WAL_TEST_PAGE_SIZE, 4, &pager),
              OS_OK);
    CHECK_ERR(pager_txn_begin(pager, &txn), OS_OK);
    CHECK_ERR(pager_txn_alloc_page(txn, &page_id, &data), OS_OK);
    CHECK_ERR(pager_txn_commit(txn), OS_OK);
    CHECK(pager_meta(pager)->next_lsn == 2);
    CHECK_ERR(pager_close(pager), OS_OK);
    pager = NULL;

    /* Torn record claims LSN 2 (the next LSN pager would otherwise reuse). */
    inject_torn_header(vfs, prefix, 2, WAL_RECORD_HEADER_SIZE);

    CHECK_ERR(pager_open(vfs, db, prefix, WAL_TEST_PAGE_SIZE, 4, &pager),
              OS_OK);
    CHECK(pager_meta(pager)->next_lsn >= 3);
    CHECK_ERR(pager_txn_begin(pager, &txn), OS_OK);
    CHECK_ERR(pager_txn_alloc_page(txn, &page_id, &data), OS_OK);
    CHECK_ERR(pager_txn_commit(txn), OS_OK);
    CHECK(pager_meta(pager)->next_lsn >= 4);
    CHECK_ERR(pager_close(pager), OS_OK);
    cleanup_wrap_paths(vfs, db, prefix);
}

static void test_wal_create_remove_failure(const os_vfs* vfs) {
    const char* prefix = "test_wal_remove";
    WrapVfs wv;
    Wal* wal = NULL;
    uint8_t page[WAL_TEST_PAGE_SIZE];
    const uint8_t* pages[1];
    uint64_t ids[1];
    WalCollector c;

    remove_wal_prefix(vfs, prefix);
    memset(page, 0x77, sizeof(page));
    pages[0] = page;
    ids[0] = 2;
    CHECK_ERR(wal_create(vfs, prefix, WAL_TEST_PAGE_SIZE, &wal), OS_OK);
    CHECK_ERR(wal_append_txn(wal, 1, ids, pages, 1), OS_OK);
    CHECK_ERR(wal_sync_to(wal, 1), OS_OK);
    CHECK_ERR(wal_close(wal), OS_OK);
    wal = NULL;

    wrap_init(&wv, vfs);
    wv.fail_remove = 1;
    CHECK_ERR(wal_create(&wv.os, prefix, WAL_TEST_PAGE_SIZE, &wal), OS_IOERR);
    CHECK(wal == NULL);
    CHECK(wv.open_count == 0);
    /* Stale side files must still be intact and openable as the old WAL. */
    CHECK_ERR(wal_open(vfs, prefix, WAL_TEST_PAGE_SIZE, &wal), OS_OK);
    CHECK(wal_latest_lsn(wal) == 1);
    memset(&c, 0, sizeof(c));
    c.ordering_ok = 1;
    CHECK_ERR(wal_replay(wal, wal_collect_cb, &c), OS_OK);
    CHECK(c.pages == 1 && c.last_lsn == 1);
    CHECK_ERR(wal_close(wal), OS_OK);
    remove_wal_prefix(vfs, prefix);
}

static void test_pager_close_failure_releases_resources(const os_vfs* vfs) {
    const char* db = "test_wrap_close.dat";
    const char* prefix = "test_wrap_close";
    WrapVfs wv;
    Pager* pager = NULL;
    PagerTxn* txn = NULL;
    uint64_t page_id = 0;
    uint8_t* data = NULL;
    int rc;

    cleanup_wrap_paths(vfs, db, prefix);
    wrap_init(&wv, vfs);
    CHECK_ERR(pager_create(&wv.os, db, prefix, WAL_TEST_PAGE_SIZE, 8, &pager),
              OS_OK);
    CHECK_ERR(pager_txn_begin(pager, &txn), OS_OK);
    CHECK_ERR(pager_txn_alloc_page(txn, &page_id, &data), OS_OK);
    CHECK_ERR(pager_txn_commit(txn), OS_OK);
    CHECK(wv.open_count > 0);

    wv.fail_write = 1;
    strncpy(wv.fail_path, db, sizeof(wv.fail_path) - 1);
    rc = pager_close(pager);
    CHECK(rc != OS_OK);
    CHECK(wv.open_count == 0);
    cleanup_wrap_paths(vfs, db, prefix);
}

static void test_pager_active_txn_fails_after_fatal(const os_vfs* vfs) {
    const char* db = "test_wrap_fatal.dat";
    const char* prefix = "test_wrap_fatal";
    WrapVfs wv;
    Pager* pager = NULL;
    PagerTxn* txn1 = NULL;
    PagerTxn* txn2 = NULL;
    uint64_t page_id = 0;
    uint64_t page_id2 = 0;
    uint8_t* data = NULL;
    uint8_t* wdata = NULL;
    const uint8_t* rdata = NULL;
    int rc;

    cleanup_wrap_paths(vfs, db, prefix);
    wrap_init(&wv, vfs);
    CHECK_ERR(pager_create(&wv.os, db, prefix, WAL_TEST_PAGE_SIZE, 8, &pager),
              OS_OK);
    CHECK_ERR(pager_txn_begin(pager, &txn1), OS_OK);
    CHECK_ERR(pager_txn_read_page(txn1, 0, &rdata), OS_OK);
    CHECK_ERR(pager_txn_begin(pager, &txn2), OS_OK);
    CHECK_ERR(pager_txn_alloc_page(txn2, &page_id, &data), OS_OK);

    /* Fail the WAL log write during txn2 commit: txn2 fails fatally (WAL is
     * already fatal), pager enters recovery-required state. */
    wv.fail_write = 1;
    strncpy(wv.fail_path, ".mwal.log", sizeof(wv.fail_path) - 1);
    rc = pager_txn_commit(txn2);
    CHECK_ERR(rc, WAL_ERR_FATAL);

    /* txn1 was begun before the fatal transition and must now reject every
     * operation except abort, including cached metadata accessors. */
    CHECK(pager_meta(pager) == NULL);
    CHECK(pager_txn_meta(txn1) == NULL);
    CHECK_ERR(pager_txn_read_page(txn1, 0, &rdata), WAL_ERR_FATAL);
    CHECK_ERR(pager_txn_modify_page(txn1, 0, &wdata), WAL_ERR_FATAL);
    CHECK_ERR(pager_txn_alloc_page(txn1, &page_id2, &wdata), WAL_ERR_FATAL);
    CHECK_ERR(pager_txn_free_page(txn1, 1), WAL_ERR_FATAL);
    pager_txn_abort(txn1);

    rc = pager_close(pager);
    CHECK_ERR(rc, WAL_ERR_FATAL);
    CHECK(wv.open_count == 0);
    cleanup_wrap_paths(vfs, db, prefix);
}

typedef struct WalValueCollector {
    uint64_t last_lsn;
    uint64_t pages;
    int ok;
    uint8_t expected[32];
    size_t lsn_count;
    uint64_t lsns[8];
} WalValueCollector;

static int wal_value_cb(void* ctx, uint64_t lsn, uint64_t page_id,
                        const uint8_t* data, size_t len) {
    WalValueCollector* c = (WalValueCollector*)ctx;
    (void)page_id;
    if (len != WAL_TEST_PAGE_SIZE || lsn >= 32 || data[0] != c->expected[lsn]) {
        c->ok = 0;
    }
    if (lsn != c->last_lsn) {
        if (c->lsn_count < 8) c->lsns[c->lsn_count] = lsn;
        c->lsn_count++;
    }
    c->last_lsn = lsn;
    c->pages++;
    return OS_OK;
}

static void test_wal_replay_from_checkpoint(const os_vfs* vfs) {
    const char* prefix = "test_wal_cp";
    Wal* wal = NULL;
    uint8_t p1[WAL_TEST_PAGE_SIZE], p2[WAL_TEST_PAGE_SIZE],
        p3[WAL_TEST_PAGE_SIZE];
    const uint8_t* pages1[1];
    const uint8_t* pages2[1];
    const uint8_t* pages3[1];
    uint64_t ids1[1], ids2[1], ids3[1];
    WalCollector c;

    remove_wal_prefix(vfs, prefix);
    memset(p1, 0xA1, sizeof(p1));
    memset(p2, 0xA2, sizeof(p2));
    memset(p3, 0xA3, sizeof(p3));
    pages1[0] = p1;
    pages2[0] = p2;
    pages3[0] = p3;
    ids1[0] = 1;
    ids2[0] = 2;
    ids3[0] = 3;

    CHECK_ERR(wal_create(vfs, prefix, WAL_TEST_PAGE_SIZE, &wal), OS_OK);
    CHECK_ERR(wal_append_txn(wal, 1, ids1, pages1, 1), OS_OK);
    CHECK_ERR(wal_sync_to(wal, 1), OS_OK);
    CHECK_ERR(wal_append_txn(wal, 2, ids2, pages2, 1), OS_OK);
    CHECK_ERR(wal_sync_to(wal, 2), OS_OK);
    CHECK_ERR(wal_append_txn(wal, 3, ids3, pages3, 1), OS_OK);
    CHECK_ERR(wal_sync_to(wal, 3), OS_OK);

    /* checkpoint 1: skip lsn 1, apply 2 and 3. */
    memset(&c, 0, sizeof(c));
    c.ordering_ok = 1;
    CHECK_ERR(wal_replay_from(wal, 1, wal_collect_cb, &c), OS_OK);
    CHECK(c.pages == 2 && c.last_lsn == 3 && c.ordering_ok);
    CHECK(c.values[1] == 0 && c.values[2] == 0xA2 && c.values[3] == 0xA3);

    /* checkpoint 2: apply only lsn 3. */
    memset(&c, 0, sizeof(c));
    c.ordering_ok = 1;
    CHECK_ERR(wal_replay_from(wal, 2, wal_collect_cb, &c), OS_OK);
    CHECK(c.pages == 1 && c.last_lsn == 3 && c.ordering_ok);
    CHECK(c.values[2] == 0 && c.values[3] == 0xA3);

    /* checkpoint at/above latest: validate everything, apply nothing. */
    memset(&c, 0, sizeof(c));
    c.ordering_ok = 1;
    CHECK_ERR(wal_replay_from(wal, 3, wal_collect_cb, &c), OS_OK);
    CHECK(c.pages == 0 && c.ordering_ok);
    memset(&c, 0, sizeof(c));
    c.ordering_ok = 1;
    CHECK_ERR(wal_replay_from(wal, 99, wal_collect_cb, &c), OS_OK);
    CHECK(c.pages == 0 && c.ordering_ok);

    /* Legacy wrapper still applies all records. */
    memset(&c, 0, sizeof(c));
    c.ordering_ok = 1;
    CHECK_ERR(wal_replay(wal, wal_collect_cb, &c), OS_OK);
    CHECK(c.pages == 3 && c.last_lsn == 3 && c.ordering_ok);
    CHECK(c.values[1] == 0xA1 && c.values[2] == 0xA2 &&
          c.values[3] == 0xA3);
    CHECK_ERR(wal_close(wal), OS_OK);
    remove_wal_prefix(vfs, prefix);
}

static void test_wal_space_accounting_and_reclaim(const os_vfs* vfs) {
    const char* prefix = "test_wal_sp";
    Wal* wal = NULL;
    uint8_t p1[WAL_TEST_PAGE_SIZE], p2[WAL_TEST_PAGE_SIZE],
        p3[WAL_TEST_PAGE_SIZE], p4[WAL_TEST_PAGE_SIZE],
        p5[WAL_TEST_PAGE_SIZE], p6[WAL_TEST_PAGE_SIZE],
        p7[WAL_TEST_PAGE_SIZE];
    const uint8_t* pages1[1];
    const uint8_t* pages2[1];
    const uint8_t* pages3[1];
    const uint8_t* pages4[1];
    const uint8_t* pages5[1];
    const uint8_t* pages6[1];
    const uint8_t* pages7[1];
    uint64_t ids1[1], ids2[1], ids3[1], ids4[1], ids5[1], ids6[1], ids7[1];
    uint64_t cap, used1, used2, used3;
    const uint64_t rec_len = WAL_RECORD_HEADER_SIZE +
                             (uint64_t)WAL_TEST_PAGE_SIZE + 8u +
                             WAL_RECORD_TRAILER_SIZE;
    WalCollector c;

    remove_wal_prefix(vfs, prefix);
    memset(p1, 0xB1, sizeof(p1));
    memset(p2, 0xB2, sizeof(p2));
    memset(p3, 0xB3, sizeof(p3));
    memset(p4, 0xB4, sizeof(p4));
    memset(p5, 0xB5, sizeof(p5));
    memset(p6, 0xB6, sizeof(p6));
    memset(p7, 0xB7, sizeof(p7));
    pages1[0] = p1;
    pages2[0] = p2;
    pages3[0] = p3;
    pages4[0] = p4;
    pages5[0] = p5;
    pages6[0] = p6;
    pages7[0] = p7;
    ids1[0] = 1;
    ids2[0] = 2;
    ids3[0] = 3;
    ids4[0] = 4;
    ids5[0] = 5;
    ids6[0] = 6;
    ids7[0] = 7;

    CHECK_ERR(wal_create(vfs, prefix, WAL_TEST_PAGE_SIZE, &wal), OS_OK);
    cap = wal_capacity(wal);
    CHECK(cap == WAL_TEST_RING_SIZE);
    CHECK(wal_bytes_used(wal) == 0);
    CHECK(wal_bytes_remaining(wal) == cap);
    CHECK(wal_size(wal) == 0);
    CHECK(wal_can_fit(wal, 1) == 1);
    CHECK(wal_can_fit(wal, 0) == 0);
    CHECK(wal_can_fit(wal, (size_t)(cap / (WAL_TEST_PAGE_SIZE + 8u)) + 2u)
          == 0);
    CHECK(wal_needs_checkpoint(wal, 1) == 0);
    CHECK(wal_reclaim(wal, 0) == OS_OK);
    /* Checkpoint beyond retained/durable coverage is rejected, not clamped. */
    CHECK_ERR(wal_reclaim(wal, 99), OS_INVAL);
    CHECK(wal_bytes_used(wal) == 0);
    CHECK(wal_latest_lsn(wal) == 0 && wal_durable_lsn(wal) == 0);
    CHECK(wal_is_fatal(wal) == 0);

    CHECK_ERR(wal_append_txn(wal, 1, ids1, pages1, 1), OS_OK);
    CHECK_ERR(wal_sync_to(wal, 1), OS_OK);
    used1 = wal_bytes_used(wal);
    CHECK(used1 == rec_len && wal_size(wal) == rec_len);
    CHECK(wal_bytes_remaining(wal) == cap - rec_len);
    CHECK(wal_needs_checkpoint(wal, used1) == 1);
    CHECK(wal_needs_checkpoint(wal, used1 + 1) == 0);
    CHECK(wal_can_fit(wal, 1) == 1);
    CHECK_ERR(wal_append_txn(wal, 2, ids2, pages2, 1), OS_OK);
    CHECK_ERR(wal_sync_to(wal, 2), OS_OK);
    used2 = wal_bytes_used(wal);
    CHECK(used2 == 2 * rec_len);
    CHECK_ERR(wal_append_txn(wal, 3, ids3, pages3, 1), OS_OK);
    CHECK_ERR(wal_sync_to(wal, 3), OS_OK);
    used3 = wal_bytes_used(wal);
    CHECK(used3 == 3 * rec_len);

    /* cp beyond latest/durable on non-empty WAL: OS_INVAL, WAL unchanged. */
    CHECK_ERR(wal_reclaim(wal, 4), OS_INVAL);
    CHECK_ERR(wal_reclaim(wal, 99), OS_INVAL);
    CHECK(wal_bytes_used(wal) == used3);
    CHECK(wal_latest_lsn(wal) == 3 && wal_durable_lsn(wal) == 3);
    CHECK(wal_is_fatal(wal) == 0);
    memset(&c, 0, sizeof(c));
    c.ordering_ok = 1;
    CHECK_ERR(wal_replay(wal, wal_collect_cb, &c), OS_OK);
    CHECK(c.pages == 3 && c.last_lsn == 3 && c.ordering_ok);
    CHECK(c.values[1] == 0xB1 && c.values[2] == 0xB2 &&
          c.values[3] == 0xB3);

    /* cp=0 is a no-op; cp=1 drops only lsn 1. */
    CHECK(wal_reclaim(wal, 0) == OS_OK);
    CHECK(wal_bytes_used(wal) == used3);
    CHECK(wal_reclaim(wal, 1) == OS_OK);
    CHECK(wal_bytes_used(wal) == 2 * rec_len);
    CHECK(wal_latest_lsn(wal) == 3 && wal_durable_lsn(wal) == 3);
    CHECK(wal_bytes_remaining(wal) == cap - 2 * rec_len);
    memset(&c, 0, sizeof(c));
    c.ordering_ok = 1;
    CHECK_ERR(wal_replay_from(wal, 0, wal_collect_cb, &c), OS_OK);
    CHECK(c.pages == 2 && c.last_lsn == 3 && c.ordering_ok);
    CHECK(c.values[1] == 0 && c.values[2] == 0xB2 && c.values[3] == 0xB3);

    /* Reuse reclaimed prefix with new append. */
    CHECK_ERR(wal_append_txn(wal, 4, ids4, pages4, 1), OS_OK);
    CHECK_ERR(wal_sync_to(wal, 4), OS_OK);
    CHECK(wal_bytes_used(wal) == 3 * rec_len);
    memset(&c, 0, sizeof(c));
    c.ordering_ok = 1;
    CHECK_ERR(wal_replay_from(wal, 1, wal_collect_cb, &c), OS_OK);
    CHECK(c.pages == 3 && c.last_lsn == 4 && c.ordering_ok);
    CHECK(c.values[2] == 0xB2 && c.values[3] == 0xB3 &&
          c.values[4] == 0xB4);

    /* Reclaim through wrapped cp=3 keeps lsn 4. */
    CHECK(wal_reclaim(wal, 3) == OS_OK);
    CHECK(wal_bytes_used(wal) == rec_len);
    CHECK(wal_latest_lsn(wal) == 4 && wal_durable_lsn(wal) == 4);
    memset(&c, 0, sizeof(c));
    c.ordering_ok = 1;
    CHECK_ERR(wal_replay_from(wal, 3, wal_collect_cb, &c), OS_OK);
    CHECK(c.pages == 1 && c.last_lsn == 4 && c.ordering_ok);
    CHECK(c.values[4] == 0xB4);

    /* Reclaim everything: empty window, high-water retained. */
    CHECK(wal_reclaim(wal, 4) == OS_OK);
    CHECK(wal_bytes_used(wal) == 0);
    CHECK(wal_latest_lsn(wal) == 0 && wal_durable_lsn(wal) == 0);
    CHECK(wal_highest_lsn(wal) == 4);
    CHECK_ERR(wal_append_txn(wal, 4, ids4, pages4, 1), OS_INVAL);
    CHECK_ERR(wal_append_txn(wal, 5, ids5, pages5, 1), OS_OK);
    CHECK_ERR(wal_sync_to(wal, 5), OS_OK);

    /* Pending append rejects reclaim without poisoning the WAL. */
    CHECK_ERR(wal_append_txn(wal, 6, ids6, pages6, 1), OS_OK);
    CHECK_ERR(wal_reclaim(wal, 5), OS_BUSY);
    CHECK(wal_is_fatal(wal) == 0);
    CHECK_ERR(wal_sync_to(wal, 6), OS_OK);
    CHECK(wal_reclaim(wal, 5) == OS_OK);
    CHECK(wal_bytes_used(wal) == rec_len && wal_latest_lsn(wal) == 6);

    /* Reopen preserves reclaimed prefix and retained record. */
    CHECK_ERR(wal_close(wal), OS_OK);
    wal = NULL;
    CHECK_ERR(wal_open(vfs, prefix, WAL_TEST_PAGE_SIZE, &wal), OS_OK);
    CHECK(wal_latest_lsn(wal) == 6 && wal_durable_lsn(wal) == 6);
    CHECK(wal_highest_lsn(wal) == 6);
    CHECK(wal_reclaim(wal, 6) == OS_OK);
    CHECK(wal_bytes_used(wal) == 0);
    CHECK_ERR(wal_append_txn(wal, 7, ids7, pages7, 1), OS_OK);
    CHECK_ERR(wal_sync_to(wal, 7), OS_OK);
    CHECK_ERR(wal_close(wal), OS_OK);
    remove_wal_prefix(vfs, prefix);
}

static void test_wal_reclaim_wrap_reuse(const os_vfs* vfs) {
    const char* prefix = "test_wal_wrap";
    Wal* wal = NULL;
    WrapVfs wv;
    size_t count = 11000;
    uint64_t* ids;
    const uint8_t** pages;
    uint8_t page[WAL_TEST_PAGE_SIZE];
    size_t i;
    uint64_t rec_size;
    WalValueCollector vc;
    int rc;

    remove_wal_prefix(vfs, prefix);
    ids = (uint64_t*)malloc(count * sizeof(uint64_t));
    pages = (const uint8_t**)malloc(count * sizeof(uint8_t*));
    CHECK(ids != NULL && pages != NULL);
    if (ids == NULL || pages == NULL) {
        free(ids);
        free(pages);
        return;
    }
    for (i = 0; i < count; i++) {
        ids[i] = (uint64_t)i + 1;
        pages[i] = page;
    }
    rec_size = WAL_RECORD_HEADER_SIZE + (uint64_t)count *
               ((uint64_t)WAL_TEST_PAGE_SIZE + 8u) +
               WAL_RECORD_TRAILER_SIZE;
    CHECK(2 * rec_size <= WAL_TEST_RING_SIZE);
    CHECK(3 * rec_size > WAL_TEST_RING_SIZE);

    wrap_init(&wv, vfs);
    CHECK_ERR(wal_create(&wv.os, prefix, WAL_TEST_PAGE_SIZE, &wal), OS_OK);
    memset(page, 0x11, sizeof(page));
    CHECK_ERR(wal_append_txn(wal, 1, ids, pages, count), OS_OK);
    CHECK_ERR(wal_sync_to(wal, 1), OS_OK);
    memset(page, 0x22, sizeof(page));
    CHECK_ERR(wal_append_txn(wal, 2, ids, pages, count), OS_OK);
    CHECK_ERR(wal_sync_to(wal, 2), OS_OK);
    memset(page, 0x33, sizeof(page));
    rc = wal_append_txn(wal, 3, ids, pages, count);
    CHECK_ERR(rc, WAL_ERR_FULL);
    CHECK(wal_is_fatal(wal) == 0);
    CHECK(wal_can_fit(wal, count) == 0);
    CHECK(wal_bytes_used(wal) == 2 * rec_size);

    /* Reclaim lsn 1; verify log sync precedes metadata write and space is
     * reusable across the ring wrap boundary. */
    wv.track_order = 1;
    wv.order_violation = 0;
    wv.log_sync_count = 0;
    wv.meta_write_count = 0;
    CHECK(wal_reclaim(wal, 1) == OS_OK);
    CHECK(wv.order_violation == 0);
    CHECK(wv.log_sync_count >= 1);
    CHECK(wv.meta_write_count >= 1);
    wv.track_order = 0;
    CHECK(wal_bytes_used(wal) == rec_size);
    CHECK(wal_bytes_remaining(wal) == WAL_TEST_RING_SIZE - rec_size);
    CHECK(wal_can_fit(wal, count) == 1);
    CHECK_ERR(wal_append_txn(wal, 3, ids, pages, count), OS_OK);
    CHECK_ERR(wal_sync_to(wal, 3), OS_OK);
    CHECK(wal_bytes_used(wal) == 2 * rec_size);
    CHECK(wal_latest_lsn(wal) == 3);

    memset(&vc, 0, sizeof(vc));
    vc.ok = 1;
    vc.expected[2] = 0x22;
    vc.expected[3] = 0x33;
    CHECK_ERR(wal_replay_from(wal, 1, wal_value_cb, &vc), OS_OK);
    CHECK(vc.ok && vc.pages == 2 * count && vc.last_lsn == 3);
    CHECK(vc.lsn_count == 2 && vc.lsns[0] == 2 && vc.lsns[1] == 3);

    CHECK_ERR(wal_close(wal), OS_OK);
    wal = NULL;

    /* Reopen through the default VFS: retained records survived wrap reuse. */
    CHECK_ERR(wal_open(vfs, prefix, WAL_TEST_PAGE_SIZE, &wal), OS_OK);
    CHECK(wal_latest_lsn(wal) == 3 && wal_highest_lsn(wal) == 3);
    memset(&vc, 0, sizeof(vc));
    vc.ok = 1;
    vc.expected[2] = 0x22;
    vc.expected[3] = 0x33;
    CHECK_ERR(wal_replay_from(wal, 1, wal_value_cb, &vc), OS_OK);
    CHECK(vc.ok && vc.pages == 2 * count && vc.last_lsn == 3);
    CHECK(vc.lsn_count == 2 && vc.lsns[0] == 2 && vc.lsns[1] == 3);

    /* Reclaim lsn 2; lsn 3 remains intact. */
    CHECK(wal_reclaim(wal, 2) == OS_OK);
    CHECK(wal_bytes_used(wal) == rec_size);
    CHECK(wal_latest_lsn(wal) == 3);
    memset(&vc, 0, sizeof(vc));
    vc.ok = 1;
    vc.expected[3] = 0x33;
    CHECK_ERR(wal_replay_from(wal, 0, wal_value_cb, &vc), OS_OK);
    CHECK(vc.ok && vc.pages == count && vc.last_lsn == 3);
    CHECK(vc.lsn_count == 1 && vc.lsns[0] == 3);
    CHECK_ERR(wal_close(wal), OS_OK);
    free(ids);
    free(pages);
    remove_wal_prefix(vfs, prefix);
}

static void test_wal_reclaim_failure_fatal(const os_vfs* vfs) {
    const char* prefix = "test_wal_fail";
    Wal* wal = NULL;
    WrapVfs wv;
    uint8_t page[WAL_TEST_PAGE_SIZE];
    const uint8_t* pages[1];
    uint64_t ids[1];
    WalCollector c;

    remove_wal_prefix(vfs, prefix);
    memset(page, 0xC1, sizeof(page));
    pages[0] = page;
    ids[0] = 1;
    CHECK_ERR(wal_create(vfs, prefix, WAL_TEST_PAGE_SIZE, &wal), OS_OK);
    CHECK_ERR(wal_append_txn(wal, 1, ids, pages, 1), OS_OK);
    CHECK_ERR(wal_sync_to(wal, 1), OS_OK);
    CHECK_ERR(wal_append_txn(wal, 2, ids, pages, 1), OS_OK);
    CHECK_ERR(wal_sync_to(wal, 2), OS_OK);
    CHECK_ERR(wal_close(wal), OS_OK);
    wal = NULL;

    /* Fail metadata write during prefix reclaim: fatal, reopen recovers old
     * intact WAL (metadata was not updated). */
    wrap_init(&wv, vfs);
    CHECK_ERR(wal_open(&wv.os, prefix, WAL_TEST_PAGE_SIZE, &wal), OS_OK);
    wv.fail_write = 1;
    strncpy(wv.fail_path, ".mwal.meta", sizeof(wv.fail_path) - 1);
    CHECK_ERR(wal_reclaim(wal, 1), WAL_ERR_FATAL);
    CHECK(wal_is_fatal(wal) == 1);
    CHECK_ERR(wal_reclaim(wal, 1), WAL_ERR_FATAL);
    CHECK_ERR(wal_append_txn(wal, 3, ids, pages, 1), WAL_ERR_FATAL);
    CHECK_ERR(wal_replay(wal, wal_collect_cb, &c), WAL_ERR_FATAL);
    CHECK_ERR(wal_close(wal), OS_OK);
    wal = NULL;

    CHECK_ERR(wal_open(vfs, prefix, WAL_TEST_PAGE_SIZE, &wal), OS_OK);
    CHECK(wal_latest_lsn(wal) == 2 && wal_bytes_used(wal) == 2 * 576u);
    memset(&c, 0, sizeof(c));
    c.ordering_ok = 1;
    CHECK_ERR(wal_replay(wal, wal_collect_cb, &c), OS_OK);
    CHECK(c.pages == 2 && c.last_lsn == 2 && c.ordering_ok);
    CHECK_ERR(wal_close(wal), OS_OK);
    remove_wal_prefix(vfs, prefix);
}

static void test_mwal_reclaim_prefix(const os_vfs* vfs) {
    const char* prefix = "test_mwal_g";
    mwal_options_t* opts = mwal_options_create();
    mwal_t* wal = NULL;
    uint8_t d1[100], d2[100], d3[100], expected[200];
    Collector c;

    remove_prefix(vfs, prefix);
    opts->max_file_size = 256;
    opts->log_prefix = prefix;
    opts->cksm_func = test_cksm;
    opts->disallow_overwrite = 1;
    fill_pattern(d1, sizeof(d1), 3);
    fill_pattern(d2, sizeof(d2), 33);
    fill_pattern(d3, sizeof(d3), 63);
    CHECK_ERR(mwal_open_vfs(vfs, ".", opts, &wal), 0);
    CHECK_ERR(mwal_append(wal, d1, sizeof(d1)), 0);
    CHECK_ERR(mwal_append(wal, d2, sizeof(d2)), 0);
    CHECK_ERR(mwal_sync(wal), 0);
    CHECK_ERR(mwal_reclaim_prefix(wal, 100), 0);
    CHECK(mwal_start_offset(wal) == 100);
    CHECK(mwal_end_offset(wal) == 200);
    memset(&c, 0, sizeof(c));
    CHECK_ERR(mwal_replay(wal, 100, -1, collect_cb, &c), 0);
    CHECK(c.len == 100 && memcmp(c.buf, d2, 100) == 0);
    CHECK_ERR(mwal_reclaim_prefix(wal, 100), 0);
    CHECK_ERR(mwal_reclaim_prefix(wal, 99), MWAL_ERR_INVALID_OFFSET);
    CHECK_ERR(mwal_reclaim_prefix(wal, 201), MWAL_ERR_INVALID_OFFSET);
    /* Reuse reclaimed prefix across the file wrap boundary. */
    CHECK_ERR(mwal_append(wal, d3, sizeof(d3)), 0);
    CHECK_ERR(mwal_sync(wal), 0);
    CHECK(mwal_start_offset(wal) == 100);
    CHECK(mwal_end_offset(wal) == 300);
    memcpy(expected, d2, 100);
    memcpy(expected + 100, d3, 100);
    memset(&c, 0, sizeof(c));
    CHECK_ERR(mwal_replay(wal, 100, 200, collect_cb, &c), 0);
    CHECK(c.len == 200 && memcmp(c.buf, expected, 200) == 0);
    CHECK_ERR(mwal_close(wal), 0);
    /* Reopen re-verifies the rolling checksum over the reclaimed window. */
    CHECK_ERR(mwal_open_vfs(vfs, ".", opts, &wal), 0);
    CHECK(mwal_start_offset(wal) == 100 && mwal_end_offset(wal) == 300);
    memset(&c, 0, sizeof(c));
    CHECK_ERR(mwal_replay(wal, 100, 200, collect_cb, &c), 0);
    CHECK(c.len == 200 && memcmp(c.buf, expected, 200) == 0);
    CHECK_ERR(mwal_close(wal), 0);
    mwal_options_destroy(opts);
    remove_prefix(vfs, prefix);
}

static void test_mwal_disallow_overwrite(const os_vfs* vfs) {
    const char* prefix = "test_mwal_f";
    mwal_options_t* opts = mwal_options_create();
    mwal_t* wal = NULL;
    uint8_t data[100];
    Collector c;

    remove_prefix(vfs, prefix);
    opts->max_file_size = 128;
    opts->log_prefix = prefix;
    opts->disallow_overwrite = 1;
    fill_pattern(data, sizeof(data), 9);
    CHECK_ERR(mwal_open_vfs(vfs, ".", opts, &wal), 0);
    CHECK_ERR(mwal_append(wal, data, 100), 0);
    CHECK_ERR(mwal_append(wal, data, 50), MWAL_ERR_FULL);
    CHECK_ERR(mwal_append(wal, data, 28), 0);
    CHECK_ERR(mwal_append(wal, data, 1), MWAL_ERR_FULL);
    CHECK(mwal_start_offset(wal) == 0);
    CHECK(mwal_end_offset(wal) == 128);
    memset(&c, 0, sizeof(c));
    CHECK_ERR(mwal_replay(wal, 0, -1, collect_cb, &c), 0);
    CHECK(c.len == 128);
    CHECK_ERR(mwal_close(wal), 0);
    mwal_options_destroy(opts);
    remove_prefix(vfs, prefix);
}

int main(void) {
    const os_vfs* vfs = os_default_vfs();
    CHECK(vfs != NULL);
    printf("mwal vfs: %s\n", vfs->name);

    test_wrap_replay_cache_partial(vfs);
    test_reset(vfs);
    test_truncation_meta_corruption_checksum(vfs);
    test_mwal_disallow_overwrite(vfs);
    test_wal_roundtrip_torn_tail_and_replay(vfs);
    test_wal_corruption_and_missing(vfs);
    test_wal_append_validation(vfs);
    test_wal_full_refuses_wrap(vfs);
    test_wal_torn_tail_lsn_high_water(vfs);
    test_pager_torn_tail_advances_next_lsn(vfs);
    test_wal_create_remove_failure(vfs);
    test_pager_close_failure_releases_resources(vfs);
    test_pager_active_txn_fails_after_fatal(vfs);
    test_wal_replay_from_checkpoint(vfs);
    test_wal_space_accounting_and_reclaim(vfs);
    test_wal_reclaim_wrap_reuse(vfs);
    test_wal_reclaim_failure_fatal(vfs);
    test_mwal_reclaim_prefix(vfs);

    if (failures == 0) {
        printf("mwal: ALL TESTS PASSED\n");
        return 0;
    }
    printf("mwal: %d FAILURES\n", failures);
    return 1;
}
