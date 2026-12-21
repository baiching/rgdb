/*
 * test_reliability_regressions.c - regression tests asserting the DESIRED
 * durability/recovery semantics. They reproduce current critical bugs and are
 * expected to FAIL on the pre-fix storage layer; they turn green after the
 * pager/WAL recovery fixes without changing the assertions.
 *
 * Each test is independent and uses its own in-memory FaultVfs backing store.
 */
#include "../support/fault_vfs.h"
#include "../support/corruption.h"
#include "../support/crash_harness.h"

#include <storage/format.h>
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

#define TEST_PAGE 256
/* Marker byte inside a formatted data page payload (outside the envelope and
 * free-page next_free field at offset 48). */
#define DATA_MARK_OFFSET 128u

static void wal_log_path(const char *wal_path, char *out, size_t n) {
    /* Flat path: wal.c puts mwal files next to it as
     * <dir>/<prefix>.mwal.log; our FaultStore normalises "./" away. */
    snprintf(out, n, "%s.mwal.log", wal_path);
}

static void put_u16_le(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
}

static void put_u32_le(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static void put_u64_le(uint8_t *p, uint64_t v) {
    int i;
    for (i = 0; i < 8; i++) p[i] = (uint8_t)(v >> (8 * i));
}

/* Build a plausible v2 WAL record header prefix (48 bytes) for torn-tail
 * injection, matching the public layout in storage/wal.h. */
static void make_wal_record_header(uint8_t *hdr, uint64_t lsn, uint32_t count,
                                   uint32_t page_size) {
    uint64_t payload = (uint64_t)count * ((uint64_t)page_size + 8u);
    uint64_t record_len = WAL_RECORD_HEADER_SIZE + payload +
                          WAL_RECORD_TRAILER_SIZE;
    memset(hdr, 0, WAL_RECORD_HEADER_SIZE);
    put_u32_le(hdr + 0, WAL_RECORD_MAGIC);
    put_u16_le(hdr + 4, (uint16_t)WAL_FORMAT_VERSION);
    put_u16_le(hdr + 6, (uint16_t)WAL_RECORD_TYPE_COMMIT);
    put_u64_le(hdr + 8, lsn);
    put_u64_le(hdr + 16, lsn);
    put_u32_le(hdr + 24, count);
    put_u32_le(hdr + 28, page_size);
    put_u64_le(hdr + 32, payload);
    put_u64_le(hdr + 40, record_len);
}

/* Append a torn record header claiming lsn to the persisted mwal window,
 * using the public mwal API over FaultVfs. */
static int inject_torn_wal_header(FaultVfs *v, const char *wal_path,
                                  size_t page_size, uint64_t lsn,
                                  size_t header_bytes) {
    mwal_options_t *opts;
    mwal_t *mwal = NULL;
    uint8_t hdr[WAL_RECORD_HEADER_SIZE];
    size_t n = header_bytes;
    int rc;
    if (n > sizeof(hdr)) n = sizeof(hdr);
    make_wal_record_header(hdr, lsn, 1, (uint32_t)page_size);
    opts = mwal_options_create();
    if (opts == NULL) return OS_NOMEM;
    opts->create_ifNotExist = 0;
    opts->max_file_size = 16u * 1024u * 1024u;
    opts->user_meta_size = 0;
    opts->ring_cache_size = 0;
    opts->cksm_func = NULL;
    opts->log_prefix = wal_path;
    opts->disallow_overwrite = 1;
    rc = mwal_open_vfs(&v->os, ".", opts, &mwal);
    if (rc == 0) {
        rc = mwal_append(mwal, hdr, n);
        if (rc == 0) rc = mwal_sync(mwal);
        (void)mwal_close(mwal);
    }
    mwal_options_destroy(opts);
    if (rc < 0) {
        /* Map common mwal negative errors to OS_IOERR-style failure unless
         * they already are OS_* codes. */
        if (rc <= -100) return OS_IOERR;
    }
    return (rc == 0) ? OS_OK : rc;
}

typedef struct ReplayLog {
    uint64_t lsn[16];
    uint8_t first_byte[16];
    size_t n;
    int fail_at_call;
    size_t calls;
} ReplayLog;

static int replay_record_cb(void *ctx, uint64_t lsn, uint64_t page_id,
                            const uint8_t *data, size_t len) {
    ReplayLog *log = (ReplayLog *)ctx;
    (void)page_id;
    log->calls++;
    if (log->fail_at_call > 0 && (int)log->calls == log->fail_at_call) {
        return OS_IOERR;
    }
    if (log->n < 16) {
        log->lsn[log->n] = lsn;
        log->first_byte[log->n] = (len > 0) ? data[0] : 0;
        log->n++;
    }
    return OS_OK;
}

/* ---------------------------------------------------------------------- */
/* 1. Mid-WAL corruption must not silently discard later committed records */
/* ---------------------------------------------------------------------- */
static void test_mid_wal_corruption(void) {
    FaultVfs v;
    Wal *wal = NULL;
    Wal *reopened = NULL;
    uint8_t p1[TEST_PAGE], p2[TEST_PAGE], p3[TEST_PAGE];
    uint64_t ids[1] = {7};
    const uint8_t *pages[1];
    char logpath[FAULT_VFS_MAX_PATH];
    uint8_t *logbytes = NULL;
    size_t loglen = 0;
    CorruptionWalRecord recs[8];
    int nrec;
    int rc;

    fault_vfs_init(&v);
    memset(p1, 0x11, sizeof(p1));
    memset(p2, 0x22, sizeof(p2));
    memset(p3, 0x33, sizeof(p3));
    wal_log_path("reg_mid.wal", logpath, sizeof(logpath));

    CHECK_ERR(wal_create(&v.os, "reg_mid.wal", TEST_PAGE, &wal), OS_OK);
    pages[0] = p1;
    CHECK_ERR(wal_append_txn(wal, 1, ids, pages, 1), OS_OK);
    CHECK_ERR(wal_sync_to(wal, 1), OS_OK);
    pages[0] = p2;
    CHECK_ERR(wal_append_txn(wal, 2, ids, pages, 1), OS_OK);
    CHECK_ERR(wal_sync_to(wal, 2), OS_OK);
    pages[0] = p3;
    CHECK_ERR(wal_append_txn(wal, 3, ids, pages, 1), OS_OK);
    CHECK_ERR(wal_sync_to(wal, 3), OS_OK);
    CHECK_ERR(wal_close(wal), OS_OK);
    wal = NULL;

    CHECK_ERR(fault_store_read_file(&v.store, logpath, &logbytes, &loglen),
              OS_OK);
    nrec = corruption_scan_wal_records(logbytes, loglen, TEST_PAGE, recs, 8);
    free(logbytes);
    logbytes = NULL;
    CHECK(nrec == 3);
    CHECK(recs[1].lsn == 2);
    if (nrec == 3) {
        /* Corrupt a payload byte of the middle committed record; record 3
         * after it is still intact. */
        CHECK_ERR(corruption_wal_corrupt_payload(&v.store, logpath, &recs[1],
                                                 0x5A),
                  OS_OK);
    }

    rc = wal_open(&v.os, "reg_mid.wal", TEST_PAGE, &reopened);
    if (rc == OS_OK) {
        ReplayLog rl;
        int rrc;
        memset(&rl, 0, sizeof(rl));
        rrc = wal_replay(reopened, replay_record_cb, &rl);
        printf("  observed mid-WAL corruption: wal_open=%d latest_lsn=%llu "
               "wal_replay=%d replayed_records=%zu first_lsn=%llu\n",
               rc, (unsigned long long)wal_latest_lsn(reopened), rrc, rl.n,
               (unsigned long long)(rl.n > 0 ? rl.lsn[0] : 0));
        CHECK(rrc != OS_OK || rl.n >= 3);
        CHECK(wal_latest_lsn(reopened) >= 3);
        wal_close(reopened);
    }
    /* Desired: opening/recovering a WAL with a corrupt committed middle
     * record and later valid records reports an error instead of silently
     * truncating to the prefix (losing lsn 3). */
    CHECK(rc != OS_OK);
    fault_vfs_destroy(&v);
}

/* ---------------------------------------------------------------------- */
/* 2. WAL ring wrap must not silently lose uncheckpointed commits         */
/* ---------------------------------------------------------------------- */
typedef struct SeenCtx {
    uint8_t *seen;
    uint64_t max_lsn;
    size_t pages;
} SeenCtx;

static int seen_cb(void *ctx, uint64_t lsn, uint64_t page_id,
                   const uint8_t *data, size_t len) {
    SeenCtx *s = (SeenCtx *)ctx;
    (void)page_id;
    (void)data;
    (void)len;
    s->pages++;
    if (lsn <= s->max_lsn) s->seen[lsn] = 1;
    return OS_OK;
}

static void test_wal_ring_wrap_coverage(void) {
    FaultVfs v;
    Wal *wal = NULL;
    const size_t pagesize = 4096;
    const uint64_t max_txns = 4200;
    uint8_t page[4096];
    uint64_t id = 7;
    const uint8_t *pages[1];
    uint64_t last_ok = 0;
    uint64_t i;
    int rc;
    Wal *reopened = NULL;
    SeenCtx sc;
    uint64_t missing = 0;
    int rrc;

    fault_vfs_init(&v);
    memset(page, 0x5A, sizeof(page));
    pages[0] = page;
    CHECK_ERR(wal_create(&v.os, "reg_wrap2.wal", pagesize, &wal), OS_OK);
    for (i = 1; i <= max_txns; i++) {
        rc = wal_append_txn(wal, i, &id, pages, 1);
        if (rc != OS_OK) break;
        rc = wal_sync_to(wal, i);
        if (rc != OS_OK) break;
        last_ok = i;
    }
    CHECK(last_ok > 0);
    CHECK_ERR(wal_close(wal), OS_OK);
    wal = NULL;

    rc = wal_open(&v.os, "reg_wrap2.wal", pagesize, &reopened);
    if (rc == OS_OK) {
        memset(&sc, 0, sizeof(sc));
        sc.seen = (uint8_t *)calloc((size_t)max_txns + 1, 1);
        sc.max_lsn = max_txns;
        CHECK(sc.seen != NULL);
        rrc = wal_replay(reopened, seen_cb, &sc);
        for (i = 1; i <= last_ok; i++) {
            if (!sc.seen[i]) missing++;
        }
        printf("  observed WAL ring coverage: acknowledged=%llu replayed="
               "%zu missing=%llu latest_lsn=%llu\n",
               (unsigned long long)last_ok, sc.pages,
               (unsigned long long)missing,
               (unsigned long long)wal_latest_lsn(reopened));
        CHECK(rrc == OS_OK);
        CHECK(missing == 0);
        free(sc.seen);
        wal_close(reopened);
    } else {
        printf("  observed WAL ring coverage: wal_open=%d (error)\n", rc);
    }
    CHECK(rc == OS_OK);
    fault_vfs_destroy(&v);
}

static void test_wal_oversize_record_wrap(void) {
    FaultVfs v;
    Wal *wal = NULL;
    const size_t pagesize = 4096;
    const size_t count = 4100; /* record_len > 16 MiB ring */
    uint8_t page[4096];
    uint8_t *p1 = (uint8_t *)malloc(pagesize);
    uint64_t *ids = (uint64_t *)malloc(count * sizeof(uint64_t));
    const uint8_t **pages = (const uint8_t **)malloc(count *
                                                      sizeof(uint8_t *));
    uint64_t id1 = 7;
    const uint8_t *pages1[1];
    size_t i;
    int rc;
    int src;
    uint64_t rec_len = 40 + (uint64_t)count * (pagesize + 8);

    CHECK(p1 != NULL && ids != NULL && pages != NULL);
    if (p1 == NULL || ids == NULL || pages == NULL) {
        free(p1); free(ids); free(pages);
        return;
    }
    memset(p1, 0x11, pagesize);
    memset(page, 0x22, sizeof(page));
    for (i = 0; i < count; i++) {
        ids[i] = (uint64_t)(i + 1);
        pages[i] = page;
    }
    fault_vfs_init(&v);
    CHECK_ERR(wal_create(&v.os, "reg_over.wal", pagesize, &wal), OS_OK);
    pages1[0] = p1;
    CHECK_ERR(wal_append_txn(wal, 1, &id1, pages1, 1), OS_OK);
    CHECK_ERR(wal_sync_to(wal, 1), OS_OK);

    rc = wal_append_txn(wal, 2, ids, pages, count);
    printf("  observed oversize WAL record_len=%llu (ring=16777216): "
           "wal_append_txn=%d\n", (unsigned long long)rec_len, rc);
    if (rc == OS_OK) {
        src = wal_sync_to(wal, 2);
        printf("  observed oversize wal_sync_to=%d\n", src);
        CHECK_ERR(wal_close(wal), OS_OK);
        wal = NULL;
        {
            Wal *reopened = NULL;
            int orc = wal_open(&v.os, "reg_over.wal", pagesize, &reopened);
            printf("  observed oversize reopen: wal_open=%d latest_lsn=%llu\n",
                   orc, (unsigned long long)(orc == OS_OK
                           ? wal_latest_lsn(reopened) : 0));
            if (orc == OS_OK) {
                ReplayLog rl;
                int rrc;
                memset(&rl, 0, sizeof(rl));
                rrc = wal_replay(reopened, replay_record_cb, &rl);
                printf("  observed oversize replay: rc=%d records=%zu\n",
                       rrc, rl.n);
                wal_close(reopened);
            }
        }
        /* Desired: reject a record larger than the ring capacity instead of
         * silently accepting it and destroying the WAL window. */
        CHECK(rc != OS_OK);
    } else {
        /* Desired when rejected: existing WAL must remain replayable intact. */
        Wal *reopened = NULL;
        ReplayLog rl;
        int rrc;
        CHECK_ERR(wal_close(wal), OS_OK);
        wal = NULL;
        CHECK_ERR(wal_open(&v.os, "reg_over.wal", pagesize, &reopened),
                  OS_OK);
        memset(&rl, 0, sizeof(rl));
        rrc = wal_replay(reopened, replay_record_cb, &rl);
        CHECK_ERR(rrc, OS_OK);
        CHECK(rl.n == 1 && rl.lsn[0] == 1 && rl.first_byte[0] == 0x11);
        wal_close(reopened);
    }
    if (wal != NULL) wal_close(wal);
    fault_vfs_destroy(&v);
    free(p1);
    free(ids);
    free(pages);
}

/* ---------------------------------------------------------------------- */
/* 3. Commit failure after WAL durability (post-durable cache store fail) */
/* ---------------------------------------------------------------------- */
typedef struct DbWriteFailCtx {
    const char *db_path;
    int armed;
    int fired;
} DbWriteFailCtx;

static void db_write_fail_hook(FaultVfs *vfs, FaultOp op, const char *path,
                               int64_t offset, int64_t size, uint64_t call_no,
                               void *ctx, FaultDecision *out) {
    DbWriteFailCtx *c = (DbWriteFailCtx *)ctx;
    (void)vfs;
    (void)offset;
    (void)size;
    (void)call_no;
    if (c->armed && op == FAULT_OP_WRITE && strcmp(path, c->db_path) == 0) {
        c->fired++;
        out->mode = FAULT_MODE_ERROR;
        out->err = OS_IOERR;
        out->crash = 1;
    }
}

typedef struct ReplayWriteFailCtx {
    const char *db_path;
    int fail_on_write;
    int seen;
    int fired;
} ReplayWriteFailCtx;

static void replay_nth_write_fail_hook(FaultVfs *vfs, FaultOp op,
                                       const char *path, int64_t offset,
                                       int64_t size, uint64_t call_no,
                                       void *ctx, FaultDecision *out) {
    ReplayWriteFailCtx *c = (ReplayWriteFailCtx *)ctx;
    (void)vfs;
    (void)offset;
    (void)size;
    (void)call_no;
    if (op == FAULT_OP_WRITE && strcmp(path, c->db_path) == 0) {
        c->seen++;
        if (c->seen == c->fail_on_write) {
            c->fired++;
            out->mode = FAULT_MODE_ERROR;
            out->err = OS_IOERR;
        }
    }
}

static void test_commit_failure_after_wal_durable(void) {
    FaultVfs v;
    Pager *pager = NULL;
    PagerTxn *txn = NULL;
    uint8_t *page = NULL;
    uint64_t pid = 0;
    DbWriteFailCtx hctx;
    FaultStore snap;
    FaultVfs v2;
    Pager *pager2 = NULL;
    uint8_t recovered[512];
    int commit_rc;
    int open_rc;
    int read_rc = OS_ERROR;
    int committed_visible = 0;
    int second_begin_rc;
    PagerTxn *txn2 = NULL;

    fault_vfs_init(&v);
    CHECK_ERR(pager_create(&v.os, "reg_commit.db", "reg_commit.wal", 512, 1,
                           &pager),
              OS_OK);
    /* Txn 1 commits a formatted data page marked 0xAA. With one LRU slot this
     * leaves the page dirty in memory and page 2 (object meta) on disk. */
    CHECK_ERR(pager_txn_begin(pager, &txn), OS_OK);
    CHECK_ERR(pager_txn_alloc_page(txn, &pid, &page), OS_OK);
    CHECK(pid >= RGDB_FIRST_DATA_PAGE_ID);
    page[DATA_MARK_OFFSET] = 0xAA;
    CHECK_ERR(pager_txn_commit(txn), OS_OK);

    /* Txn 2 modifies the same data page to 0xBB. During commit, WAL append+
     * sync happens first (durable LSN 2), then lru_store_page() tries to evict
     * dirty pages and write them to the data file; inject a failure on the DB
     * write. */
    CHECK_ERR(pager_txn_begin(pager, &txn), OS_OK);
    CHECK_ERR(pager_txn_modify_page(txn, pid, &page), OS_OK);
    page[DATA_MARK_OFFSET] = 0xBB;
    hctx.db_path = "reg_commit.db";
    hctx.armed = 1;
    hctx.fired = 0;
    fault_vfs_set_hook(&v, db_write_fail_hook, &hctx);
    commit_rc = pager_txn_commit(txn);
    second_begin_rc = pager_txn_begin(pager, &txn2);
    if (txn2 != NULL) pager_txn_abort(txn2);
    printf("  observed post-durable commit: pager_txn_commit=%d "
           "db_write_faults_fired=%d next_begin=%d\n",
           commit_rc, hctx.fired, second_begin_rc);
    CHECK(hctx.fired >= 1);
    /* SPEC 3.3 step 5 / 3.5: cache install failure after WAL durability must
     * report an error and enter recovery-required (sticky fatal) state, while
     * the transaction remains committed and will be recovered on reopen. */
    CHECK(commit_rc != OS_OK);
    CHECK(second_begin_rc != OS_OK);

    /* Simulate crash/reopen from the persisted bytes only. */
    fault_store_init(&snap);
    CHECK_ERR(fault_vfs_snapshot(&v, &snap), OS_OK);
    /* Do NOT pager_close(pager): it would flush in-memory pages. */
    fault_vfs_destroy(&v);
    pager = NULL;

    fault_vfs_init_from_store(&v2, &snap);
    open_rc = pager_open(&v2.os, "reg_commit.db", "reg_commit.wal", 512, 1,
                         &pager2);
    if (open_rc == OS_OK) {
        memset(recovered, 0, sizeof(recovered));
        read_rc = pager_read_page(pager2, pid, recovered);
        if (read_rc == OS_OK) {
            committed_visible = (recovered[DATA_MARK_OFFSET] == 0xBB);
        }
        pager_close(pager2);
        pager2 = NULL;
    }
    printf("  observed post-durable recovery: pager_open=%d read_page=%d "
           "page[%u]=0x%02X commit_rc=%d\n", open_rc, read_rc,
           DATA_MARK_OFFSET,
           read_rc == OS_OK ? recovered[DATA_MARK_OFFSET] : 0, commit_rc);
    CHECK_ERR(open_rc, OS_OK);
    CHECK(committed_visible);
    fault_vfs_destroy(&v2);
    fault_store_destroy(&snap);
}

/* ---------------------------------------------------------------------- */
/* 4. Crash at every storage mutation during checkpoint must recover      */
/* ---------------------------------------------------------------------- */
typedef struct CheckpointCrashCtx {
    int target;
    int seen;
    int fired;
} CheckpointCrashCtx;

static void checkpoint_crash_hook(FaultVfs *vfs, FaultOp op, const char *path,
                                  int64_t offset, int64_t size,
                                  uint64_t call_no, void *ctx,
                                  FaultDecision *out) {
    CheckpointCrashCtx *c = (CheckpointCrashCtx *)ctx;
    (void)vfs;
    (void)path;
    (void)offset;
    (void)size;
    (void)call_no;
    if (op != FAULT_OP_WRITE && op != FAULT_OP_SYNC &&
        op != FAULT_OP_TRUNCATE && op != FAULT_OP_DIRSYNC) {
        return;
    }
    c->seen++;
    if (c->seen == c->target) {
        c->fired = 1;
        out->mode = FAULT_MODE_ERROR;
        out->err = OS_IOERR;
        out->crash = 1;
    }
}

static void verify_checkpoint_state(FaultVfs *v, Pager *p, int *bad,
                                    const char *where,
                                    const uint64_t *pids, int npids) {
    int i;
    uint8_t buf[512];
    if (pager_meta(p)->count != 5) {
        printf("FAIL checkpoint %s: meta.count=%llu expected=5\n", where,
               (unsigned long long)pager_meta(p)->count);
        (*bad)++;
    }
    for (i = 0; i < npids; i++) {
        int rc = pager_read_page(p, pids[i], buf);
        uint8_t want = (uint8_t)(0x40 + i);
        if (rc != OS_OK || buf[DATA_MARK_OFFSET] != want) {
            printf("FAIL checkpoint %s: page %llu rc=%d byte=0x%02X "
                   "want=0x%02X\n", where,
                   (unsigned long long)pids[i], rc,
                   rc == OS_OK ? buf[DATA_MARK_OFFSET] : 0, want);
            (*bad)++;
        }
    }
    (void)v;
}

static void test_crash_during_checkpoint(void) {
    FaultVfs base;
    Pager *pager = NULL;
    PagerTxn *txn = NULL;
    FaultStore base_snap;
    uint64_t pids[5];
    int i;
    int k;
    int tested_points = 0;

    fault_vfs_init(&base);
    CHECK_ERR(pager_create(&base.os, "reg_ckpt.db", "reg_ckpt.wal", 512, 2,
                           &pager),
              OS_OK);
    for (i = 0; i < 5; i++) {
        uint64_t pid = 0;
        uint8_t *page = NULL;
        CHECK_ERR(pager_txn_begin(pager, &txn), OS_OK);
        CHECK_ERR(pager_txn_alloc_page(txn, &pid, &page), OS_OK);
        CHECK(pid >= RGDB_FIRST_DATA_PAGE_ID);
        pids[i] = pid;
        page[DATA_MARK_OFFSET] = (uint8_t)(0x40 + i);
        pager_txn_meta(txn)->count = (uint64_t)(i + 1);
        CHECK_ERR(pager_txn_commit(txn), OS_OK);
    }
    {
        int bad = 0;
        verify_checkpoint_state(&base, pager, &bad, "before-crash", pids, 5);
        CHECK(bad == 0);
    }
    fault_store_init(&base_snap);
    CHECK_ERR(fault_vfs_snapshot(&base, &base_snap), OS_OK);
    /* Abandon pager without close; destroy old VFS backing store. */
    fault_vfs_destroy(&base);
    pager = NULL;

    for (k = 1; k <= 64; k++) {
        FaultVfs v;
        Pager *p = NULL;
        Pager *p2 = NULL;
        FaultVfs v2;
        FaultStore crashed;
        CheckpointCrashCtx cctx;
        int crc;
        int open_rc;
        int bad = 0;

        fault_vfs_init_from_store(&v, &base_snap);
        open_rc = pager_open(&v.os, "reg_ckpt.db", "reg_ckpt.wal", 512, 2, &p);
        CHECK_ERR(open_rc, OS_OK);
        if (open_rc != OS_OK) {
            fault_vfs_destroy(&v);
            break;
        }
        cctx.target = k;
        cctx.seen = 0;
        cctx.fired = 0;
        fault_vfs_set_hook(&v, checkpoint_crash_hook, &cctx);
        crc = pager_checkpoint(p);

        fault_store_init(&crashed);
        CHECK_ERR(fault_vfs_snapshot(&v, &crashed), OS_OK);
        /* Simulate crash: abandon p and old VFS state. */
        fault_vfs_destroy(&v);
        p = NULL;

        fault_vfs_init_from_store(&v2, &crashed);
        open_rc = pager_open(&v2.os, "reg_ckpt.db", "reg_ckpt.wal", 512, 2,
                             &p2);
        if (open_rc != OS_OK) {
            printf("FAIL checkpoint crash point %d: pager_open=%d after "
                   "checkpoint rc=%d fired=%d\n", k, open_rc, crc,
                   cctx.fired);
            failures++;
        } else {
            verify_checkpoint_state(&v2, p2, &bad, "after-crash", pids, 5);
            failures += bad;
            pager_close(p2);
            p2 = NULL;
        }
        fault_vfs_destroy(&v2);
        fault_store_destroy(&crashed);

        if (cctx.fired) {
            tested_points++;
            /* Injected fault must have surfaced as an error from checkpoint. */
            CHECK(crc != OS_OK);
        } else {
            CHECK(crc == OS_OK);
            break;
        }
    }
    printf("  observed checkpoint crash sweep: tested %d crash points\n",
           tested_points);
    CHECK(tested_points >= 4);
    fault_store_destroy(&base_snap);
}

/* ---------------------------------------------------------------------- */
/* 5. Failed partial replay must not mutate the data file                 */
/* ---------------------------------------------------------------------- */
static void test_partial_replay_does_not_mutate_data_file(void) {
    FaultVfs v;
    Pager *pager = NULL;
    Wal *wal = NULL;
    uint8_t *before = NULL;
    uint8_t *after = NULL;
    size_t before_len = 0;
    size_t after_len = 0;
    uint8_t pg3[512], pg4[512], pg5[512];
    uint64_t ids[3] = {3, 4, 5};
    const uint8_t *pages[3];
    int rc;
    Pager *reopened = NULL;
    ReplayWriteFailCtx wf;

    fault_vfs_init(&v);
    /* Create a valid base data file (superblocks + object meta page) and an
     * empty WAL. */
    CHECK_ERR(pager_create(&v.os, "reg_replay.db", "reg_replay.wal", 512, 1,
                           &pager),
              OS_OK);
    CHECK_ERR(pager_close(pager), OS_OK);
    pager = NULL;

    /* Craft a WAL record with three valid formatted free pages. Phase A
     * validation succeeds; Phase B installs them into a 1-slot cache, so
     * storing pages 4/5 evicts and writes dirty pages to the data file. Fail
     * the second DB write: pager_open must return an error, but the first
     * eviction has already mutated the data file. */
    CHECK_ERR(rgdb_format_free_page_init(pg3, 512, 3, 0, 0), OS_OK);
    CHECK_ERR(rgdb_format_free_page_init(pg4, 512, 4, 0, 0), OS_OK);
    CHECK_ERR(rgdb_format_free_page_init(pg5, 512, 5, 0, 0), OS_OK);
    pages[0] = pg3;
    pages[1] = pg4;
    pages[2] = pg5;
    CHECK_ERR(wal_create(&v.os, "reg_replay.wal", 512, &wal), OS_OK);
    CHECK_ERR(wal_append_txn(wal, 5, ids, pages, 3), OS_OK);
    CHECK_ERR(wal_sync_to(wal, 5), OS_OK);
    CHECK_ERR(wal_close(wal), OS_OK);
    wal = NULL;

    CHECK_ERR(fault_store_read_file(&v.store, "reg_replay.db", &before,
                                    &before_len),
              OS_OK);
    wf.db_path = "reg_replay.db";
    wf.fail_on_write = 2;
    wf.seen = 0;
    wf.fired = 0;
    fault_vfs_set_hook(&v, replay_nth_write_fail_hook, &wf);
    rc = pager_open(&v.os, "reg_replay.db", "reg_replay.wal", 512, 1,
                    &reopened);
    CHECK_ERR(fault_store_read_file(&v.store, "reg_replay.db", &after,
                                    &after_len),
              OS_OK);
    printf("  observed partial replay: pager_open=%d data_size %zu -> %zu "
           "bytes_same=%d write_fail_fired=%d\n", rc, before_len, after_len,
           (before_len == after_len &&
            (before_len == 0 || memcmp(before, after, before_len) == 0)),
           wf.fired);
    CHECK(rc != OS_OK);
    CHECK(wf.fired == 1);
    CHECK(before_len == after_len);
    if (before_len == after_len && before_len > 0) {
        CHECK(memcmp(before, after, before_len) == 0);
    }
    if (reopened != NULL) pager_close(reopened);
    free(before);
    free(after);
    fault_vfs_destroy(&v);
}

/* ---------------------------------------------------------------------- */
/* 6. Torn final WAL record must be ignored safely                        */
/* ---------------------------------------------------------------------- */
static void test_torn_final_wal_record_ignored(void) {
    FaultVfs v;
    Wal *wal = NULL;
    Wal *reopened = NULL;
    mwal_t *mwal = NULL;
    mwal_options_t *opts = NULL;
    uint8_t p1[TEST_PAGE], p2[TEST_PAGE], p3[TEST_PAGE];
    uint64_t id = 7;
    const uint8_t *pages[1];
    char logpath[FAULT_VFS_MAX_PATH];
    uint8_t *logbytes = NULL;
    size_t loglen = 0;
    CorruptionWalRecord recs[4];
    int nrec;
    ReplayLog rl;
    int rc;

    fault_vfs_init(&v);
    memset(p1, 0x11, sizeof(p1));
    memset(p2, 0x22, sizeof(p2));
    memset(p3, 0x33, sizeof(p3));
    wal_log_path("reg_torn.wal", logpath, sizeof(logpath));
    pages[0] = p1;

    CHECK_ERR(wal_create(&v.os, "reg_torn.wal", TEST_PAGE, &wal), OS_OK);
    CHECK_ERR(wal_append_txn(wal, 1, &id, pages, 1), OS_OK);
    CHECK_ERR(wal_sync_to(wal, 1), OS_OK);
    pages[0] = p2;
    CHECK_ERR(wal_append_txn(wal, 2, &id, pages, 1), OS_OK);
    CHECK_ERR(wal_sync_to(wal, 2), OS_OK);
    CHECK_ERR(wal_close(wal), OS_OK);
    wal = NULL;

    /* Simulate a power cut that persisted only 100 bytes of the final valid
     * record into the WAL's logical window: trim the logical end to mid-record
     * through the public mwal API and persist that metadata. */
    CHECK_ERR(fault_store_read_file(&v.store, logpath, &logbytes, &loglen),
              OS_OK);
    nrec = corruption_scan_wal_records(logbytes, loglen, TEST_PAGE, recs, 4);
    free(logbytes);
    logbytes = NULL;
    CHECK(nrec == 2);
    if (nrec != 2) {
        fault_vfs_destroy(&v);
        return;
    }
    opts = mwal_options_create();
    CHECK(opts != NULL);
    opts->create_ifNotExist = 0;
    opts->max_file_size = 16u * 1024u * 1024u;
    opts->user_meta_size = 0;
    opts->ring_cache_size = 0;
    opts->cksm_func = NULL;
    opts->log_prefix = "reg_torn.wal";
    opts->disallow_overwrite = 0;
    CHECK_ERR(mwal_open_vfs(&v.os, ".", opts, &mwal), 0);
    if (mwal != NULL) {
        CHECK_ERR(mwal_trim_tail(mwal, mwal_start_offset(mwal) +
                                          recs[0].length + 100),
                  0);
        CHECK_ERR(mwal_sync_meta(mwal), 0);
        CHECK_ERR(mwal_close(mwal), 0);
        mwal = NULL;
    }
    mwal_options_destroy(opts);

    rc = wal_open(&v.os, "reg_torn.wal", TEST_PAGE, &reopened);
    printf("  observed torn final record: wal_open=%d latest_lsn=%llu\n", rc,
           (unsigned long long)(rc == OS_OK ? wal_latest_lsn(reopened) : 0));
    CHECK_ERR(rc, OS_OK);
    if (rc == OS_OK) {
        CHECK(wal_latest_lsn(reopened) == 1);
        memset(&rl, 0, sizeof(rl));
        CHECK_ERR(wal_replay(reopened, replay_record_cb, &rl), OS_OK);
        CHECK(rl.n == 1 && rl.lsn[0] == 1 && rl.first_byte[0] == 0x11);
        /* Appending after recovery over the torn tail must work. */
        pages[0] = p3;
        CHECK_ERR(wal_append_txn(reopened, 3, &id, pages, 1), OS_OK);
        CHECK_ERR(wal_sync_to(reopened, 3), OS_OK);
        CHECK_ERR(wal_close(reopened), OS_OK);
        reopened = NULL;
        rc = wal_open(&v.os, "reg_torn.wal", TEST_PAGE, &reopened);
        CHECK_ERR(rc, OS_OK);
        if (rc == OS_OK) {
            memset(&rl, 0, sizeof(rl));
            CHECK_ERR(wal_replay(reopened, replay_record_cb, &rl), OS_OK);
            CHECK(rl.n == 2 && rl.lsn[0] == 1 && rl.lsn[1] == 3);
            CHECK(rl.first_byte[0] == 0x11 && rl.first_byte[1] == 0x33);
            wal_close(reopened);
            reopened = NULL;
        }
    }
    if (reopened != NULL) wal_close(reopened);
    fault_vfs_destroy(&v);
}

/* ---------------------------------------------------------------------- */
/* 7. Wave 2 Step 4 semantics: extra fault/crash regression coverage      */
/* ---------------------------------------------------------------------- */

static void test_wal_sync_to_invalid_lsn_faultvfs(void) {
    FaultVfs v;
    Wal *wal = NULL;
    uint8_t page[TEST_PAGE];
    uint64_t id = 7;
    const uint8_t *pages[1];
    uint64_t sync_calls;

    fault_vfs_init(&v);
    memset(page, 0x44, sizeof(page));
    pages[0] = page;
    CHECK_ERR(wal_create(&v.os, "reg_sync_inval.wal", TEST_PAGE, &wal),
              OS_OK);
    /* No record appended yet: syncing LSN 1 is not a legitimate request. */
    sync_calls = fault_vfs_op_calls(&v, FAULT_OP_SYNC);
    CHECK_ERR(wal_sync_to(wal, 1), OS_INVAL);
    CHECK(wal_durable_lsn(wal) == 0);
    CHECK(wal_latest_lsn(wal) == 0);
    CHECK(wal_size(wal) == 0);
    CHECK(wal_is_fatal(wal) == 0);
    CHECK(fault_vfs_op_calls(&v, FAULT_OP_SYNC) == sync_calls);

    /* Pending LSN 1: asking for LSN 2 must fail without consuming/clearing
     * the pending record or touching durable state. */
    CHECK_ERR(wal_append_txn(wal, 1, &id, pages, 1), OS_OK);
    sync_calls = fault_vfs_op_calls(&v, FAULT_OP_SYNC);
    CHECK_ERR(wal_sync_to(wal, 2), OS_INVAL);
    CHECK(wal_durable_lsn(wal) == 0);
    CHECK(wal_latest_lsn(wal) == 0);
    CHECK(wal_is_fatal(wal) == 0);
    CHECK(fault_vfs_op_calls(&v, FAULT_OP_SYNC) == sync_calls);
    CHECK_ERR(wal_sync_to(wal, 1), OS_OK);
    CHECK(wal_durable_lsn(wal) == 1 && wal_latest_lsn(wal) == 1);

    /* No pending record: LSN beyond latest is also invalid and side-effect
     * free. */
    sync_calls = fault_vfs_op_calls(&v, FAULT_OP_SYNC);
    CHECK_ERR(wal_sync_to(wal, 2), OS_INVAL);
    CHECK(wal_durable_lsn(wal) == 1);
    CHECK(wal_latest_lsn(wal) == 1);
    CHECK(wal_is_fatal(wal) == 0);
    CHECK(fault_vfs_op_calls(&v, FAULT_OP_SYNC) == sync_calls);
    CHECK_ERR(wal_append_txn(wal, 2, &id, pages, 1), OS_OK);
    CHECK_ERR(wal_sync_to(wal, 2), OS_OK);
    CHECK_ERR(wal_close(wal), OS_OK);
    fault_vfs_destroy(&v);
}

static void test_wal_torn_tail_high_water_faultvfs(void) {
    FaultVfs v;
    Wal *wal = NULL;
    uint8_t p1[TEST_PAGE], p2[TEST_PAGE];
    uint64_t id = 7;
    const uint8_t *pages[1];
    ReplayLog rl;

    /* ---- WAL layer ---- */
    fault_vfs_init(&v);
    memset(p1, 0x11, sizeof(p1));
    memset(p2, 0x22, sizeof(p2));
    pages[0] = p1;
    CHECK_ERR(wal_create(&v.os, "reg_tornhw.wal", TEST_PAGE, &wal), OS_OK);
    CHECK_ERR(wal_append_txn(wal, 1, &id, pages, 1), OS_OK);
    CHECK_ERR(wal_sync_to(wal, 1), OS_OK);
    pages[0] = p2;
    CHECK_ERR(wal_append_txn(wal, 2, &id, pages, 1), OS_OK);
    CHECK_ERR(wal_sync_to(wal, 2), OS_OK);
    CHECK_ERR(wal_close(wal), OS_OK);
    wal = NULL;

    CHECK_ERR(inject_torn_wal_header(&v, "reg_tornhw.wal", TEST_PAGE, 3,
                                     WAL_RECORD_HEADER_SIZE),
              OS_OK);
    CHECK_ERR(wal_open(&v.os, "reg_tornhw.wal", TEST_PAGE, &wal), OS_OK);
    CHECK(wal_latest_lsn(wal) == 2);
    CHECK(wal_durable_lsn(wal) == 2);
    CHECK(wal_highest_lsn(wal) == 3);
    memset(&rl, 0, sizeof(rl));
    CHECK_ERR(wal_replay(wal, replay_record_cb, &rl), OS_OK);
    CHECK(rl.n == 2 && rl.lsn[0] == 1 && rl.lsn[1] == 2);
    CHECK(rl.first_byte[0] == 0x11 && rl.first_byte[1] == 0x22);
    /* Torn-tail attempted LSN 3 must be rejected; 4 accepted. */
    pages[0] = p1;
    CHECK_ERR(wal_append_txn(wal, 3, &id, pages, 1), OS_INVAL);
    CHECK_ERR(wal_append_txn(wal, 4, &id, pages, 1), OS_OK);
    CHECK_ERR(wal_sync_to(wal, 4), OS_OK);
    CHECK_ERR(wal_close(wal), OS_OK);
    wal = NULL;
    CHECK_ERR(wal_open(&v.os, "reg_tornhw.wal", TEST_PAGE, &wal), OS_OK);
    CHECK(wal_latest_lsn(wal) == 4 && wal_highest_lsn(wal) == 4);
    CHECK_ERR(wal_close(wal), OS_OK);
    fault_vfs_destroy(&v);

    /* ---- Pager layer: next_lsn advances above torn high-water ---- */
    {
        FaultVfs pv;
        Pager *pager = NULL;
        PagerTxn *txn = NULL;
        uint64_t pid = 0;
        uint8_t *pdata = NULL;
        int i;
        fault_vfs_init(&pv);
        CHECK_ERR(pager_create(&pv.os, "reg_tornpager.db",
                               "reg_tornpager.wal", 512, 4, &pager),
                  OS_OK);
        for (i = 0; i < 2; i++) {
            CHECK_ERR(pager_txn_begin(pager, &txn), OS_OK);
            CHECK_ERR(pager_txn_alloc_page(txn, &pid, &pdata), OS_OK);
            CHECK_ERR(pager_txn_commit(txn), OS_OK);
        }
        CHECK(pager_meta(pager) != NULL);
        CHECK(pager_meta(pager)->next_lsn == 3);
        CHECK_ERR(pager_close(pager), OS_OK);
        pager = NULL;

        CHECK_ERR(inject_torn_wal_header(&pv, "reg_tornpager.wal", 512, 3,
                                         WAL_RECORD_HEADER_SIZE),
                  OS_OK);
        CHECK_ERR(pager_open(&pv.os, "reg_tornpager.db",
                             "reg_tornpager.wal", 512, 4, &pager),
                  OS_OK);
        CHECK(pager_meta(pager)->next_lsn >= 4);
        CHECK_ERR(pager_txn_begin(pager, &txn), OS_OK);
        CHECK_ERR(pager_txn_alloc_page(txn, &pid, &pdata), OS_OK);
        CHECK_ERR(pager_txn_commit(txn), OS_OK);
        CHECK(pager_meta(pager)->next_lsn >= 5);
        CHECK_ERR(pager_close(pager), OS_OK);
        pager = NULL;

        /* The transaction committed after recovery must have used LSN >= 4
         * (torn attempted LSN 3 was not reused). */
        CHECK_ERR(wal_open(&pv.os, "reg_tornpager.wal", 512, &wal), OS_OK);
        CHECK(wal_latest_lsn(wal) >= 4);
        CHECK(wal_highest_lsn(wal) >= 4);
        CHECK_ERR(wal_close(wal), OS_OK);
        fault_vfs_destroy(&pv);
    }
}

static void test_wal_create_remove_failure_faultvfs(void) {
    FaultVfs v;
    Wal *wal = NULL;
    Wal *reopened = NULL;
    uint8_t page[TEST_PAGE];
    uint64_t id = 7;
    const uint8_t *pages[1];
    ReplayLog rl;

    fault_vfs_init(&v);
    memset(page, 0x77, sizeof(page));
    pages[0] = page;
    CHECK_ERR(wal_create(&v.os, "reg_wcreate.wal", TEST_PAGE, &wal), OS_OK);
    CHECK_ERR(wal_append_txn(wal, 1, &id, pages, 1), OS_OK);
    CHECK_ERR(wal_sync_to(wal, 1), OS_OK);
    CHECK_ERR(wal_close(wal), OS_OK);
    wal = NULL;
    CHECK(fault_store_exists(&v.store, "reg_wcreate.wal.mwal.meta"));
    CHECK(fault_store_exists(&v.store, "reg_wcreate.wal.mwal.log"));

    /* Make side-file removal fail; wal_create must return the error, leave
     * no open handles, and preserve the old side files byte-for-byte. */
    CHECK_ERR(fault_vfs_fail_after(&v, FAULT_OP_REMOVE, 0, OS_IOERR),
              OS_OK);
    CHECK_ERR(wal_create(&v.os, "reg_wcreate.wal", TEST_PAGE, &wal),
              OS_IOERR);
    CHECK(wal == NULL);
    CHECK(fault_vfs_open_files(&v) == 0);
    CHECK(fault_store_exists(&v.store, "reg_wcreate.wal.mwal.meta"));
    CHECK(fault_store_exists(&v.store, "reg_wcreate.wal.mwal.log"));

    fault_vfs_clear_faults(&v);
    CHECK_ERR(wal_open(&v.os, "reg_wcreate.wal", TEST_PAGE, &reopened),
              OS_OK);
    CHECK(wal_latest_lsn(reopened) == 1);
    CHECK(wal_durable_lsn(reopened) == 1);
    memset(&rl, 0, sizeof(rl));
    CHECK_ERR(wal_replay(reopened, replay_record_cb, &rl), OS_OK);
    CHECK(rl.n == 1 && rl.lsn[0] == 1 && rl.first_byte[0] == 0x77);
    CHECK_ERR(wal_close(reopened), OS_OK);
    fault_vfs_destroy(&v);
}

static void test_pager_close_error_releases_resources_faultvfs(void) {
    FaultVfs v;
    Pager *pager = NULL;
    PagerTxn *txn = NULL;
    uint64_t pid = 0;
    uint8_t *page = NULL;
    DbWriteFailCtx hctx;
    int rc;

    fault_vfs_init(&v);
    CHECK_ERR(pager_create(&v.os, "reg_pclose.db", "reg_pclose.wal", 512, 4,
                           &pager),
              OS_OK);
    CHECK_ERR(pager_txn_begin(pager, &txn), OS_OK);
    CHECK_ERR(pager_txn_alloc_page(txn, &pid, &page), OS_OK);
    page[DATA_MARK_OFFSET] = 0x5A;
    CHECK_ERR(pager_txn_commit(txn), OS_OK);
    CHECK(fault_vfs_open_files(&v) > 0);

    /* Force the data-file flush in pager_close to fail. */
    hctx.db_path = "reg_pclose.db";
    hctx.armed = 1;
    hctx.fired = 0;
    fault_vfs_set_hook(&v, db_write_fail_hook, &hctx);
    rc = pager_close(pager);
    printf("  observed pager_close flush failure: rc=%d fired=%d "
           "open_files=%d\n", rc, hctx.fired, fault_vfs_open_files(&v));
    CHECK(hctx.fired >= 1);
    CHECK(rc == OS_IOERR);
    CHECK(fault_vfs_open_files(&v) == 0);
    fault_vfs_destroy(&v);
}

static void test_pager_fatal_active_txn_semantics_faultvfs(void) {
    FaultVfs v;
    Pager *pager = NULL;
    PagerTxn *txn1 = NULL;
    PagerTxn *txn2 = NULL;
    PagerTxn *txn_new = NULL;
    uint64_t pid = 0;
    uint64_t pid2 = 0;
    uint8_t *pdata = NULL;
    uint8_t *wdata = NULL;
    const uint8_t *rdata = NULL;
    uint8_t pagebuf[512];
    int rc;
    uint64_t next_write;

    fault_vfs_init(&v);
    CHECK_ERR(pager_create(&v.os, "reg_fatal.db", "reg_fatal.wal", 512, 4,
                           &pager),
              OS_OK);
    CHECK_ERR(pager_txn_begin(pager, &txn1), OS_OK);
    CHECK_ERR(pager_txn_read_page(txn1, 0, &rdata), OS_OK);
    CHECK_ERR(pager_txn_begin(pager, &txn2), OS_OK);
    CHECK_ERR(pager_txn_alloc_page(txn2, &pid, &pdata), OS_OK);

    /* Fail the WAL log write during txn2 commit. */
    next_write = fault_vfs_op_calls(&v, FAULT_OP_WRITE) + 1;
    CHECK_ERR(fault_vfs_add_rule(&v, FAULT_OP_WRITE,
                                 "reg_fatal.wal.mwal.log", next_write, 0,
                                 FAULT_MODE_ERROR, OS_IOERR, 0, 0),
              OS_OK);
    rc = pager_txn_commit(txn2);
    printf("  observed fatal txn commit: rc=%d\n", rc);
    CHECK(rc == WAL_ERR_FATAL);

    /* Active txn1 now rejects every operation except abort. */
    CHECK(pager_meta(pager) == NULL);
    CHECK(pager_txn_meta(txn1) == NULL);
    CHECK_ERR(pager_txn_read_page(txn1, 0, &rdata), WAL_ERR_FATAL);
    CHECK_ERR(pager_txn_modify_page(txn1, 0, &wdata), WAL_ERR_FATAL);
    CHECK_ERR(pager_txn_alloc_page(txn1, &pid2, &wdata), WAL_ERR_FATAL);
    CHECK_ERR(pager_txn_free_page(txn1, 1), WAL_ERR_FATAL);
    CHECK_ERR(pager_read_page(pager, 0, pagebuf), WAL_ERR_FATAL);
    pager_txn_abort(txn1);
    txn1 = NULL;

    /* New transactions are refused while fatal. */
    CHECK_ERR(pager_txn_begin(pager, &txn_new), WAL_ERR_FATAL);
    CHECK(txn_new == NULL);

    /* Fatal close releases all handles and reports WAL_ERR_FATAL. */
    rc = pager_close(pager);
    printf("  observed fatal close: rc=%d open_files=%d\n", rc,
           fault_vfs_open_files(&v));
    CHECK(rc == WAL_ERR_FATAL);
    CHECK(fault_vfs_open_files(&v) == 0);
    fault_vfs_destroy(&v);
}

static void test_wal_sync_failure_fatal_faultvfs(void) {
    FaultVfs v;
    Wal *wal = NULL;
    Wal *reopened = NULL;
    uint8_t p1[TEST_PAGE], p2[TEST_PAGE];
    uint64_t id = 7;
    const uint8_t *pages[1];
    char logpath[FAULT_VFS_MAX_PATH];
    uint64_t next_sync;
    ReplayLog rl;

    fault_vfs_init(&v);
    memset(p1, 0x11, sizeof(p1));
    memset(p2, 0x22, sizeof(p2));
    wal_log_path("reg_wsync.wal", logpath, sizeof(logpath));
    pages[0] = p1;
    CHECK_ERR(wal_create(&v.os, "reg_wsync.wal", TEST_PAGE, &wal), OS_OK);
    CHECK_ERR(wal_append_txn(wal, 1, &id, pages, 1), OS_OK);
    CHECK_ERR(wal_sync_to(wal, 1), OS_OK);
    pages[0] = p2;
    CHECK_ERR(wal_append_txn(wal, 2, &id, pages, 1), OS_OK);

    /* Fault-inject the WAL-log fsync of txn 2. */
    next_sync = fault_vfs_op_calls(&v, FAULT_OP_SYNC) + 1;
    CHECK_ERR(fault_vfs_add_rule(&v, FAULT_OP_SYNC, logpath, next_sync, 0,
                                 FAULT_MODE_ERROR, OS_IOERR, 0, 0),
              OS_OK);
    CHECK_ERR(wal_sync_to(wal, 2), WAL_ERR_FATAL);
    /* Sync failure is terminal on this handle: pending cleared, committed
     * LSNs unchanged, attempted LSN high-water retained. */
    CHECK(wal_is_fatal(wal) == 1);
    CHECK(wal_latest_lsn(wal) == 1);
    CHECK(wal_durable_lsn(wal) == 1);
    CHECK(wal_highest_lsn(wal) == 2);
    pages[0] = p1;
    CHECK_ERR(wal_append_txn(wal, 3, &id, pages, 1), WAL_ERR_FATAL);
    CHECK_ERR(wal_sync_to(wal, 3), WAL_ERR_FATAL);
    memset(&rl, 0, sizeof(rl));
    CHECK_ERR(wal_replay(wal, replay_record_cb, &rl), WAL_ERR_FATAL);
    CHECK_ERR(wal_truncate_empty(wal), WAL_ERR_FATAL);
    CHECK_ERR(wal_close(wal), OS_OK);
    wal = NULL;

    /* Reopen: only the synced record 1 is committed/playable. */
    CHECK_ERR(wal_open(&v.os, "reg_wsync.wal", TEST_PAGE, &reopened), OS_OK);
    CHECK(wal_latest_lsn(reopened) == 1);
    CHECK(wal_durable_lsn(reopened) == 1);
    memset(&rl, 0, sizeof(rl));
    CHECK_ERR(wal_replay(reopened, replay_record_cb, &rl), OS_OK);
    CHECK(rl.n == 1 && rl.lsn[0] == 1 && rl.first_byte[0] == 0x11);
    CHECK_ERR(wal_close(reopened), OS_OK);
    fault_vfs_destroy(&v);
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    printf("== reliability regressions (desired semantics) ==\n");
    test_mid_wal_corruption();
    test_wal_ring_wrap_coverage();
    test_wal_oversize_record_wrap();
    test_commit_failure_after_wal_durable();
    test_crash_during_checkpoint();
    test_partial_replay_does_not_mutate_data_file();
    test_torn_final_wal_record_ignored();
    test_wal_sync_to_invalid_lsn_faultvfs();
    test_wal_torn_tail_high_water_faultvfs();
    test_wal_create_remove_failure_faultvfs();
    test_pager_close_error_releases_resources_faultvfs();
    test_pager_fatal_active_txn_semantics_faultvfs();
    test_wal_sync_failure_fatal_faultvfs();

    if (failures == 0) {
        printf("test_reliability_regressions: ALL TESTS PASSED\n");
        return 0;
    }
    printf("test_reliability_regressions: %d FAILURES\n", failures);
    return 1;
}
