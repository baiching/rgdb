/*
 * test_harness.c - self-tests for the storage verification infrastructure:
 *   - fault-injecting VFS and persistent backing store
 *   - short/zero/torn I/O, per-call faults, counters, operation log
 *   - corruption utilities
 *   - reference ordered map
 *   - crash harness (snapshot -> abandon -> fresh VFS -> recovery -> compare)
 *
 * These tests exercise only the harness and the currently-working persistence
 * path. They are intended to PASS before the pager/WAL fixes.
 */
#include "../support/fault_vfs.h"
#include "../support/corruption.h"
#include "../support/ref_model.h"
#include "../support/crash_harness.h"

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

static int schedule_next(FaultVfs *v, FaultOp op, FaultMode mode,
                         int32_t param) {
    return fault_vfs_add_rule(v, op, NULL, fault_vfs_op_calls(v, op) + 1, 0,
                              mode, 0, param, 0);
}

static void test_ref_model(void) {
    RefModel a;
    RefModel b;
    RefModel c;
    uint64_t val = 0;
    int64_t key = 0;
    size_t i;

    ref_model_init(&a);
    CHECK(ref_model_size(&a) == 0);
    CHECK_ERR(ref_model_put(&a, 5, 50), OS_OK);
    CHECK_ERR(ref_model_put(&a, 1, 10), OS_OK);
    CHECK_ERR(ref_model_put(&a, 9, 90), OS_OK);
    CHECK_ERR(ref_model_put(&a, 3, 30), OS_OK);
    CHECK(ref_model_size(&a) == 4);
    for (i = 0; i < 4; i++) {
        ref_model_at(&a, i, &key, &val);
        CHECK(val == (uint64_t)(key * 10));
    }
    CHECK_ERR(ref_model_at(&a, 0, &key, &val), OS_OK);
    CHECK(key == 1);
    CHECK_ERR(ref_model_at(&a, 3, &key, &val), OS_OK);
    CHECK(key == 9);

    CHECK_ERR(ref_model_put(&a, 3, 33), OS_OK);
    CHECK(ref_model_size(&a) == 4);
    CHECK_ERR(ref_model_get(&a, 3, &val), OS_OK);
    CHECK(val == 33);
    CHECK_ERR(ref_model_get(&a, 4, &val), OS_NOTFOUND);

    CHECK_ERR(ref_model_remove(&a, 5), OS_OK);
    CHECK(ref_model_size(&a) == 3);
    CHECK_ERR(ref_model_remove(&a, 5), OS_NOTFOUND);

    CHECK_ERR(ref_model_clone(&a, &b), OS_OK);
    CHECK(ref_model_equal(&a, &b));
    CHECK_ERR(ref_model_put(&b, 7, 70), OS_OK);
    CHECK(!ref_model_equal(&a, &b));
    CHECK_ERR(ref_model_put(&a, 7, 70), OS_OK);
    CHECK(ref_model_equal(&a, &b));

    /* Deep clone: destroying original does not affect clone. */
    CHECK_ERR(ref_model_clone(&b, &c), OS_OK);
    ref_model_destroy(&b);
    CHECK(ref_model_size(&c) == 4);
    CHECK_ERR(ref_model_get(&c, 7, &val), OS_OK);
    CHECK(val == 70);

    ref_model_destroy(&a);
    ref_model_destroy(&c);
}

static void test_fault_store_and_vfs_basic(void) {
    FaultVfs v;
    os_file *f = NULL;
    uint8_t buf[32];
    int64_t size = 0;
    FaultStore snap;

    fault_vfs_init(&v);
    f = os_alloc_file(&v.os);
    CHECK(f != NULL);

    /* Missing file semantics. */
    CHECK_ERR(v.os.open(&v.os, "a.bin", f, OS_OPEN_READWRITE, NULL),
              OS_NOTFOUND);
    CHECK_ERR(v.os.open(&v.os, "a.bin", f,
                        OS_OPEN_READONLY | OS_OPEN_READWRITE, NULL),
              OS_INVAL);
    CHECK_ERR(v.os.open(&v.os, "a.bin", f,
                        OS_OPEN_CREATE | OS_OPEN_READWRITE |
                            OS_OPEN_EXCLUSIVE,
                        NULL),
              OS_OK);
    CHECK(fault_vfs_open_files(&v) == 1);
    /* Re-open existing exclusive fails. */
    {
        os_file *g = os_alloc_file(&v.os);
        CHECK(g != NULL);
        CHECK_ERR(v.os.open(&v.os, "a.bin", g,
                            OS_OPEN_CREATE | OS_OPEN_READWRITE |
                                OS_OPEN_EXCLUSIVE,
                            NULL),
                  OS_EXISTS);
        CHECK(fault_vfs_open_files(&v) == 1);
        os_free_file(g);
    }

    CHECK_ERR(f->methods->write(f, "hello world", 11, 0), 11);
    CHECK_ERR(f->methods->file_size(f, &size), OS_OK);
    CHECK(size == 11);
    memset(buf, 0, sizeof(buf));
    CHECK_ERR(f->methods->read(f, buf, 5, 6), 5);
    CHECK(memcmp(buf, "world", 5) == 0);
    CHECK_ERR(f->methods->read(f, buf, 5, 11), 0);   /* EOF */
    CHECK_ERR(f->methods->read(f, buf, 5, 100), 0);  /* past EOF */
    CHECK_ERR(f->methods->sync(f, OS_SYNC_FULL), OS_OK);
    CHECK_ERR(f->methods->truncate(f, 5), OS_OK);
    CHECK_ERR(f->methods->file_size(f, &size), OS_OK);
    CHECK(size == 5);
    memset(buf, 0xFF, sizeof(buf));
    CHECK_ERR(f->methods->read(f, buf, 5, 0), 5);
    CHECK(memcmp(buf, "hello", 5) == 0);
    /* Sparse gap is zero filled. */
    CHECK_ERR(f->methods->write(f, "xyz", 3, 10), 3);
    CHECK_ERR(f->methods->file_size(f, &size), OS_OK);
    CHECK(size == 13);
    memset(buf, 0xFF, sizeof(buf));
    CHECK_ERR(f->methods->read(f, buf, 13, 0), 13);
    CHECK(memcmp(buf, "hello", 5) == 0);
    CHECK(buf[5] == 0 && buf[6] == 0 && buf[7] == 0 && buf[8] == 0 &&
          buf[9] == 0);
    CHECK(memcmp(buf + 10, "xyz", 3) == 0);
    CHECK_ERR(f->methods->close(f), OS_OK);
    CHECK(fault_vfs_open_files(&v) == 0);
    /* Closing twice is idempotent and does not underflow the counter. */
    CHECK_ERR(f->methods->close(f), OS_OK);
    CHECK(fault_vfs_open_files(&v) == 0);
    os_free_file(f);
    f = NULL;

    /* Operation log ordering/content. */
    fault_vfs_clear_log(&v);
    f = os_alloc_file(&v.os);
    CHECK(f != NULL);
    CHECK_ERR(v.os.open(&v.os, "a.bin", f, OS_OPEN_READWRITE, NULL), OS_OK);
    CHECK_ERR(f->methods->write(f, "AB", 2, 1), 2);
    CHECK_ERR(f->methods->sync(f, OS_SYNC_FULL), OS_OK);
    CHECK_ERR(f->methods->truncate(f, 2), OS_OK);
    {
        size_t n = fault_vfs_log_count(&v);
        const FaultOpLogEntry *e0 = fault_vfs_log_at(&v, 0);
        const FaultOpLogEntry *e1 = fault_vfs_log_at(&v, 1);
        const FaultOpLogEntry *e2 = fault_vfs_log_at(&v, 2);
        const FaultOpLogEntry *e3 = fault_vfs_log_at(&v, 3);
        CHECK(n == 4);
        CHECK(e0 != NULL && e0->op == FAULT_OP_OPEN &&
              strcmp(e0->path, "a.bin") == 0 && e0->result == OS_OK);
        CHECK(e1 != NULL && e1->op == FAULT_OP_WRITE &&
              e1->offset == 1 && e1->size == 2 && e1->result == 2);
        CHECK(e2 != NULL && e2->op == FAULT_OP_SYNC &&
              e2->flags == OS_SYNC_FULL && e2->result == OS_OK);
        CHECK(e3 != NULL && e3->op == FAULT_OP_TRUNCATE &&
              e3->size == 2 && e3->result == OS_OK);
        CHECK(fault_vfs_log_has(&v, FAULT_OP_WRITE, "a.bin", 1, 2, 2));
        CHECK(!fault_vfs_log_has(&v, FAULT_OP_WRITE, "b.bin", -1, -1, -1));
    }
    CHECK_ERR(f->methods->close(f), OS_OK);
    os_free_file(f);

    /* Snapshot / reopen through a fresh VFS preserves persisted bytes. */
    fault_store_init(&snap);
    CHECK_ERR(fault_vfs_snapshot(&v, &snap), OS_OK);
    fault_vfs_destroy(&v);

    fault_vfs_init_from_store(&v, &snap);
    f = os_alloc_file(&v.os);
    CHECK(f != NULL);
    CHECK_ERR(v.os.open(&v.os, "a.bin", f, OS_OPEN_READONLY, NULL), OS_OK);
    memset(buf, 0, sizeof(buf));
    CHECK_ERR(f->methods->read(f, buf, 2, 0), 2);
    CHECK(memcmp(buf, "hA", 2) == 0);
    CHECK_ERR(f->methods->write(f, "zz", 2, 0), OS_READONLY);
    CHECK_ERR(f->methods->close(f), OS_OK);
    os_free_file(f);
    /* Clone is independent of the live VFS store. */
    {
        FaultStore snap2;
        size_t size1 = 0;
        fault_store_init(&snap2);
        CHECK_ERR(fault_vfs_snapshot(&v, &snap2), OS_OK);
        CHECK_ERR(fault_store_file_size(&v.store, "a.bin", &size1), OS_OK);
        CHECK(size1 == 2);
        CHECK_ERR(fault_store_file_size(&snap, "a.bin", &size1), OS_OK);
        CHECK(size1 == 2);
        fault_store_destroy(&snap2);
    }
    CHECK_ERR(v.os.remove(&v.os, "a.bin", 0), OS_OK);
    CHECK(!fault_store_exists(&v.store, "a.bin"));
    fault_vfs_destroy(&v);
    fault_store_destroy(&snap);
}

static void test_fault_counters_and_errors(void) {
    FaultVfs v;
    os_file *f;
    uint8_t data[64];
    uint8_t buf[64];
    uint64_t before_calls;
    uint64_t before_success;
    size_t i;
    int rc;

    for (i = 0; i < sizeof(data); i++) data[i] = (uint8_t)i;
    fault_vfs_init(&v);
    f = os_alloc_file(&v.os);
    CHECK_ERR(v.os.open(&v.os, "f.bin", f,
                        OS_OPEN_CREATE | OS_OPEN_READWRITE, NULL),
              OS_OK);
    CHECK_ERR(f->methods->write(f, data, 64, 0), 64);
    CHECK_ERR(f->methods->close(f), OS_OK);

    f = os_alloc_file(&v.os);
    CHECK_ERR(v.os.open(&v.os, "f.bin", f, OS_OPEN_READWRITE, NULL), OS_OK);

    /* Fail after N successful reads, persistently. */
    before_calls = fault_vfs_op_calls(&v, FAULT_OP_READ);
    before_success = fault_vfs_op_success(&v, FAULT_OP_READ);
    CHECK_ERR(fault_vfs_fail_after(&v, FAULT_OP_READ, 2, OS_IOERR), OS_OK);
    CHECK_ERR(f->methods->read(f, buf, 8, 0), 8);
    CHECK_ERR(f->methods->read(f, buf, 8, 8), 8);
    CHECK_ERR(f->methods->read(f, buf, 8, 16), OS_IOERR);
    CHECK_ERR(f->methods->read(f, buf, 8, 24), OS_IOERR);
    CHECK(fault_vfs_op_calls(&v, FAULT_OP_READ) == before_calls + 4);
    CHECK(fault_vfs_op_success(&v, FAULT_OP_READ) == before_success + 2);
    fault_vfs_clear_faults(&v);
    CHECK_ERR(f->methods->read(f, buf, 8, 16), 8);

    /* fail_after counts successful operations, not failed attempts. */
    CHECK_ERR(fault_vfs_fail_once(&v, FAULT_OP_READ,
                                  fault_vfs_op_calls(&v, FAULT_OP_READ) + 1,
                                  OS_IOERR),
              OS_OK);
    CHECK_ERR(f->methods->read(f, buf, 8, 0), OS_IOERR);
    before_success = fault_vfs_op_success(&v, FAULT_OP_READ);
    CHECK_ERR(fault_vfs_fail_after(&v, FAULT_OP_READ, 2, OS_IOERR), OS_OK);
    CHECK_ERR(f->methods->read(f, buf, 8, 0), 8);
    CHECK_ERR(f->methods->read(f, buf, 8, 8), 8);
    CHECK_ERR(f->methods->read(f, buf, 8, 16), OS_IOERR);
    CHECK(fault_vfs_op_success(&v, FAULT_OP_READ) == before_success + 2);
    fault_vfs_clear_faults(&v);

    /* Per-call one-shot fault plus lock/unlock/sync/truncate/dirsync. */
    CHECK_ERR(fault_vfs_fail_once(&v, FAULT_OP_LOCK,
                                  fault_vfs_op_calls(&v, FAULT_OP_LOCK) + 1,
                                  OS_BUSY),
              OS_OK);
    CHECK_ERR(f->methods->lock(f, OS_LOCK_EXCLUSIVE), OS_BUSY);
    CHECK_ERR(f->methods->lock(f, OS_LOCK_EXCLUSIVE), OS_OK);
    CHECK_ERR(fault_vfs_fail_once(&v, FAULT_OP_UNLOCK,
                                  fault_vfs_op_calls(&v, FAULT_OP_UNLOCK) + 1,
                                  OS_IOERR),
              OS_OK);
    CHECK_ERR(f->methods->unlock(f, OS_LOCK_NONE), OS_IOERR);
    CHECK_ERR(f->methods->unlock(f, OS_LOCK_NONE), OS_OK);
    CHECK_ERR(fault_vfs_fail_once(&v, FAULT_OP_SYNC,
                                  fault_vfs_op_calls(&v, FAULT_OP_SYNC) + 1,
                                  OS_IOERR),
              OS_OK);
    CHECK_ERR(f->methods->sync(f, OS_SYNC_FULL), OS_IOERR);
    CHECK_ERR(f->methods->sync(f, OS_SYNC_FULL), OS_OK);
    CHECK_ERR(fault_vfs_fail_once(&v, FAULT_OP_TRUNCATE,
                                  fault_vfs_op_calls(&v, FAULT_OP_TRUNCATE) + 1,
                                  OS_IOERR),
              OS_OK);
    CHECK_ERR(f->methods->truncate(f, 10), OS_IOERR);
    CHECK_ERR(fault_vfs_fail_once(&v, FAULT_OP_DIRSYNC,
                                  fault_vfs_op_calls(&v, FAULT_OP_DIRSYNC) + 1,
                                  OS_IOERR),
              OS_OK);
    CHECK_ERR(v.os.sync_dir(&v.os, "."), OS_IOERR);
    CHECK_ERR(v.os.sync_dir(&v.os, "."), OS_OK);

    /* ENOSPC on write leaves file intact. */
    {
        int64_t sz = 0;
        CHECK_ERR(f->methods->file_size(f, &sz), OS_OK);
        CHECK(sz == 64);
        CHECK_ERR(fault_vfs_add_rule(&v, FAULT_OP_WRITE, NULL,
                                     fault_vfs_op_calls(&v, FAULT_OP_WRITE) + 1,
                                     0, FAULT_MODE_ENOSPC, 0, 0, 0),
                  OS_OK);
        memset(buf, 0xEE, 8);
        CHECK_ERR(f->methods->write(f, buf, 8, 0), OS_NOSPC);
        CHECK_ERR(f->methods->file_size(f, &sz), OS_OK);
        CHECK(sz == 64);
        memset(buf, 0, 8);
        CHECK_ERR(f->methods->read(f, buf, 8, 0), 8);
        CHECK(memcmp(buf, data, 8) == 0);
    }
    fault_vfs_clear_faults(&v);

    /* Path-filtered fault: only "b.bin" write fails at global write call 2. */
    fault_vfs_destroy(&v);
    fault_vfs_init(&v);
    {
        os_file *fa = os_alloc_file(&v.os);
        os_file *fb = os_alloc_file(&v.os);
        CHECK(fa != NULL && fb != NULL);
        CHECK_ERR(v.os.open(&v.os, "a.bin", fa,
                            OS_OPEN_CREATE | OS_OPEN_READWRITE, NULL),
                  OS_OK);
        CHECK_ERR(v.os.open(&v.os, "b.bin", fb,
                            OS_OPEN_CREATE | OS_OPEN_READWRITE, NULL),
                  OS_OK);
        CHECK_ERR(fault_vfs_add_rule(&v, FAULT_OP_WRITE, "b.bin", 2, 0,
                                     FAULT_MODE_ERROR, OS_IOERR, 0, 0),
                  OS_OK);
        CHECK_ERR(fa->methods->write(fa, "11", 2, 0), 2);   /* call 1 */
        CHECK_ERR(fb->methods->write(fb, "22", 2, 0), OS_IOERR); /* call 2 */
        CHECK_ERR(fa->methods->write(fa, "33", 2, 0), 2);   /* call 3 */
        os_free_file(fa);
        os_free_file(fb);
    }
    fault_vfs_clear_faults(&v);

    /* Crash point sets crashed flag and returns error. */
    f = os_alloc_file(&v.os);
    CHECK_ERR(v.os.open(&v.os, "c.bin", f,
                        OS_OPEN_CREATE | OS_OPEN_READWRITE, NULL),
              OS_OK);
    CHECK_ERR(fault_vfs_crash_at(&v, FAULT_OP_WRITE, "c.bin",
                                 fault_vfs_op_calls(&v, FAULT_OP_WRITE) + 1),
              OS_OK);
    rc = f->methods->write(f, "x", 1, 0);
    CHECK(rc != OS_OK);
    CHECK(fault_vfs_crashed(&v));
    fault_vfs_clear_faults(&v);
    CHECK(!fault_vfs_crashed(&v));
    os_free_file(f);
    fault_vfs_destroy(&v);
}

typedef struct CrashOnlyHookCtx {
    int hits;
} CrashOnlyHookCtx;

static void crash_only_hook(FaultVfs *vfs, FaultOp op, const char *path,
                            int64_t offset, int64_t size, uint64_t call_no,
                            void *ctx, FaultDecision *out) {
    CrashOnlyHookCtx *c = (CrashOnlyHookCtx *)ctx;
    (void)vfs;
    (void)path;
    (void)offset;
    (void)size;
    (void)call_no;
    if (op == FAULT_OP_WRITE) {
        c->hits++;
        out->crash = 1; /* intentionally no mode/error */
    }
}

static void test_crash_only_hook_stops_write(void) {
    FaultVfs v;
    os_file *f;
    uint8_t buf[4];
    int64_t size = 0;
    CrashOnlyHookCtx ctx;
    int rc;

    fault_vfs_init(&v);
    f = os_alloc_file(&v.os);
    CHECK_ERR(v.os.open(&v.os, "crash.bin", f,
                        OS_OPEN_CREATE | OS_OPEN_READWRITE, NULL),
              OS_OK);
    CHECK_ERR(f->methods->write(f, "abcd", 4, 0), 4);
    CHECK_ERR(f->methods->file_size(f, &size), OS_OK);
    CHECK(size == 4);

    ctx.hits = 0;
    fault_vfs_set_hook(&v, crash_only_hook, &ctx);
    rc = f->methods->write(f, "ZZZZ", 4, 0);
    CHECK(rc == OS_IOERR);
    CHECK(ctx.hits == 1);
    CHECK(fault_vfs_crashed(&v));
    /* Write must not have executed. */
    CHECK_ERR(f->methods->file_size(f, &size), OS_OK);
    CHECK(size == 4);
    memset(buf, 0, sizeof(buf));
    CHECK_ERR(f->methods->read(f, buf, 4, 0), 4);
    CHECK(memcmp(buf, "abcd", 4) == 0);

    /* Rule with crash=1 and no error mode behaves the same. */
    fault_vfs_clear_faults(&v);
    CHECK_ERR(fault_vfs_add_rule(&v, FAULT_OP_WRITE, "crash.bin",
                                 fault_vfs_op_calls(&v, FAULT_OP_WRITE) + 1,
                                 0, FAULT_MODE_NONE, 0, 0, 1),
              OS_OK);
    rc = f->methods->write(f, "QRST", 4, 0);
    CHECK(rc == OS_IOERR);
    CHECK(fault_vfs_crashed(&v));
    CHECK_ERR(f->methods->file_size(f, &size), OS_OK);
    CHECK(size == 4);
    memset(buf, 0, sizeof(buf));
    CHECK_ERR(f->methods->read(f, buf, 4, 0), 4);
    CHECK(memcmp(buf, "abcd", 4) == 0);

    os_free_file(f);
    fault_vfs_destroy(&v);
}

static void test_remove_sync_dir_semantics(void) {
    FaultVfs v;
    os_file *f;
    size_t log_before;
    const FaultOpLogEntry *e;
    size_t i;

    fault_vfs_init(&v);
    f = os_alloc_file(&v.os);
    CHECK_ERR(v.os.open(&v.os, "rm1.bin", f,
                        OS_OPEN_CREATE | OS_OPEN_READWRITE, NULL),
              OS_OK);
    CHECK_ERR(f->methods->write(f, "x", 1, 0), 1);
    CHECK_ERR(f->methods->close(f), OS_OK);
    os_free_file(f);

    fault_vfs_clear_log(&v);
    CHECK_ERR(fault_vfs_add_rule(&v, FAULT_OP_DIRSYNC, ".",
                                 fault_vfs_op_calls(&v, FAULT_OP_DIRSYNC) + 1,
                                 0, FAULT_MODE_ERROR, OS_IOERR, 0, 0),
              OS_OK);
    CHECK_ERR(v.os.remove(&v.os, "rm1.bin", 1), OS_IOERR);
    CHECK(!fault_store_exists(&v.store, "rm1.bin"));
    CHECK(fault_vfs_op_calls(&v, FAULT_OP_DIRSYNC) == 1);
    CHECK(fault_vfs_op_success(&v, FAULT_OP_DIRSYNC) == 0);
    /* Ordered log: remove succeeded, then parent-dir sync failed. */
    {
        size_t n = fault_vfs_log_count(&v);
        int saw_remove = 0;
        int saw_dirsync_fail = 0;
        for (i = 0; i < n; i++) {
            e = fault_vfs_log_at(&v, i);
            if (e != NULL && e->op == FAULT_OP_REMOVE &&
                strcmp(e->path, "rm1.bin") == 0 && e->flags == 1 &&
                e->result == OS_OK) {
                saw_remove = 1;
            }
            if (saw_remove && e != NULL && e->op == FAULT_OP_DIRSYNC &&
                strcmp(e->path, ".") == 0 && e->result == OS_IOERR &&
                e->fault == FAULT_MODE_ERROR) {
                saw_dirsync_fail = 1;
            }
        }
        CHECK(saw_remove);
        CHECK(saw_dirsync_fail);
    }
    fault_vfs_clear_faults(&v);

    /* Successful remove with sync_dir=1 logs a successful DIRSYNC. */
    f = os_alloc_file(&v.os);
    CHECK_ERR(v.os.open(&v.os, "rm2.bin", f,
                        OS_OPEN_CREATE | OS_OPEN_READWRITE, NULL),
              OS_OK);
    CHECK_ERR(f->methods->close(f), OS_OK);
    os_free_file(f);
    fault_vfs_clear_log(&v);
    log_before = fault_vfs_op_calls(&v, FAULT_OP_DIRSYNC);
    CHECK_ERR(v.os.remove(&v.os, "rm2.bin", 1), OS_OK);
    CHECK(fault_vfs_op_calls(&v, FAULT_OP_DIRSYNC) == log_before + 1);
    CHECK(fault_vfs_op_success(&v, FAULT_OP_DIRSYNC) == 1);
    CHECK(fault_vfs_log_has(&v, FAULT_OP_DIRSYNC, ".", -1, -1, OS_OK));

    /* sync_dir=0 must not emit DIRSYNC. */
    f = os_alloc_file(&v.os);
    CHECK_ERR(v.os.open(&v.os, "rm3.bin", f,
                        OS_OPEN_CREATE | OS_OPEN_READWRITE, NULL),
              OS_OK);
    CHECK_ERR(f->methods->close(f), OS_OK);
    os_free_file(f);
    log_before = fault_vfs_op_calls(&v, FAULT_OP_DIRSYNC);
    CHECK_ERR(v.os.remove(&v.os, "rm3.bin", 0), OS_OK);
    CHECK(fault_vfs_op_calls(&v, FAULT_OP_DIRSYNC) == log_before);
    fault_vfs_destroy(&v);
}

static const FaultOpLogEntry *last_log_op(const FaultVfs *v, FaultOp op) {
    size_t i = fault_vfs_log_count(v);
    while (i > 0) {
        const FaultOpLogEntry *e = fault_vfs_log_at(v, --i);
        if (e != NULL && e->op == op) return e;
    }
    return NULL;
}

static void make_mock_file(FaultVfs *v, const char *path,
                           const char *content) {
    os_file *f = os_alloc_file(&v->os);
    size_t len = strlen(content);
    CHECK(f != NULL);
    CHECK_ERR(v->os.open(&v->os, path, f,
                         OS_OPEN_CREATE | OS_OPEN_READWRITE, NULL),
              OS_OK);
    CHECK_ERR(f->methods->write(f, content, (int)len, 0), (int)len);
    CHECK_ERR(f->methods->close(f), OS_OK);
    os_free_file(f);
}

static void expect_mock_file(FaultVfs *v, const char *path,
                             const char *expected) {
    os_file *f = os_alloc_file(&v->os);
    uint8_t buf[64];
    size_t len = strlen(expected);
    CHECK(f != NULL);
    CHECK_ERR(v->os.open(&v->os, path, f, OS_OPEN_READONLY, NULL), OS_OK);
    memset(buf, 0, sizeof(buf));
    CHECK_ERR(f->methods->read(f, buf, (int)len, 0), (int)len);
    CHECK(memcmp(buf, expected, len) == 0);
    CHECK_ERR(f->methods->close(f), OS_OK);
    os_free_file(f);
}

static void test_rename_and_sync_parent_dir(void) {
    FaultVfs v;
    uint64_t rename_calls;
    uint64_t dirsync_calls;
    size_t log_before;
    const FaultOpLogEntry *e;
    int saw_rename = 0;
    int saw_dirsync = 0;
    size_t i;

    fault_vfs_init(&v);
    CHECK_ERR(v.os.mkdir(&v.os, "dir1"), OS_OK);
    CHECK_ERR(v.os.mkdir(&v.os, "dir2"), OS_OK);
    CHECK_ERR(v.os.mkdir(&v.os, "dir1"), OS_EXISTS);
    CHECK_ERR(v.os.mkdir(&v.os, "spdir"), OS_OK);
    CHECK_ERR(v.os.mkdir(&v.os, "pre"), OS_OK);

    make_mock_file(&v, "r1.txt", "AAA");
    make_mock_file(&v, "r2.txt", "BBB");

    /* Invalid arguments/flags are rejected before counting/logging. */
    rename_calls = fault_vfs_op_calls(&v, FAULT_OP_RENAME);
    CHECK_ERR(v.os.rename(&v.os, NULL, "x", 0), OS_INVAL);
    CHECK_ERR(v.os.rename(&v.os, "r1.txt", NULL, 0), OS_INVAL);
    CHECK_ERR(v.os.rename(&v.os, "", "x", 0), OS_INVAL);
    CHECK_ERR(v.os.rename(&v.os, "r1.txt", "", 0), OS_INVAL);
    CHECK_ERR(v.os.rename(&v.os, "r1.txt", "x", 0x80), OS_INVAL);
    CHECK(fault_vfs_op_calls(&v, FAULT_OP_RENAME) == rename_calls);

    /* No-replace collision leaves both files intact. */
    fault_vfs_clear_log(&v);
    rename_calls = fault_vfs_op_calls(&v, FAULT_OP_RENAME);
    CHECK_ERR(v.os.rename(&v.os, "r1.txt", "r2.txt", 0), OS_EXISTS);
    expect_mock_file(&v, "r1.txt", "AAA");
    expect_mock_file(&v, "r2.txt", "BBB");
    CHECK(fault_vfs_op_calls(&v, FAULT_OP_RENAME) == rename_calls + 1);
    CHECK(!fault_vfs_log_has(&v, FAULT_OP_RENAME, NULL, -1, -1, OS_OK));

    /* Missing source leaves destination untouched, even with REPLACE. */
    CHECK_ERR(v.os.rename(&v.os, "missing.txt", "r2.txt",
                          OS_RENAME_REPLACE),
              OS_NOTFOUND);
    expect_mock_file(&v, "r2.txt", "BBB");

    /* No-replace success. */
    CHECK_ERR(v.os.rename(&v.os, "r1.txt", "r3.txt", 0), OS_OK);
    CHECK(!fault_store_exists(&v.store, "r1.txt"));
    expect_mock_file(&v, "r3.txt", "AAA");
    {
        e = last_log_op(&v, FAULT_OP_RENAME);
        CHECK(e != NULL && e->op == FAULT_OP_RENAME &&
              strcmp(e->path, "r1.txt") == 0 &&
              strcmp(e->path2, "r3.txt") == 0 &&
              e->flags == 0 && e->result == OS_OK);
    }

    /* Atomic replace. */
    make_mock_file(&v, "r4.txt", "NEW");
    CHECK_ERR(v.os.rename(&v.os, "r4.txt", "r2.txt", OS_RENAME_REPLACE),
              OS_OK);
    CHECK(!fault_store_exists(&v.store, "r4.txt"));
    expect_mock_file(&v, "r2.txt", "NEW");

    /* Fault injection by source path and destination path. */
    make_mock_file(&v, "r5.txt", "FIVE");
    CHECK_ERR(fault_vfs_add_rule(&v, FAULT_OP_RENAME, "r5.txt",
                                 fault_vfs_op_calls(&v, FAULT_OP_RENAME) + 1,
                                 0, FAULT_MODE_ERROR, OS_IOERR, 0, 0),
              OS_OK);
    CHECK_ERR(v.os.rename(&v.os, "r5.txt", "r6.txt", 0), OS_IOERR);
    expect_mock_file(&v, "r5.txt", "FIVE");
    CHECK(!fault_store_exists(&v.store, "r6.txt"));
    {
        e = last_log_op(&v, FAULT_OP_RENAME);
        CHECK(e != NULL && e->op == FAULT_OP_RENAME &&
              e->fault == FAULT_MODE_ERROR && e->result == OS_IOERR);
    }
    fault_vfs_clear_faults(&v);

    make_mock_file(&v, "src7.txt", "SEVEN");
    CHECK_ERR(fault_vfs_add_rule(&v, FAULT_OP_RENAME, "dst7.txt",
                                 fault_vfs_op_calls(&v, FAULT_OP_RENAME) + 1,
                                 0, FAULT_MODE_ENOSPC, 0, 0, 0),
              OS_OK);
    CHECK_ERR(v.os.rename(&v.os, "src7.txt", "dst7.txt", 0), OS_NOSPC);
    expect_mock_file(&v, "src7.txt", "SEVEN");
    CHECK(!fault_store_exists(&v.store, "dst7.txt"));
    fault_vfs_clear_faults(&v);
    CHECK_ERR(fault_vfs_add_rule(&v, FAULT_OP_RENAME, NULL, 1, 0,
                                 FAULT_MODE_SHORT, 0, 0, 0),
              OS_INVAL);

    /* Rename with SYNC_DIR flushes same parent once, deduplicated. */
    make_mock_file(&v, "m1.txt", "M1");
    fault_vfs_clear_log(&v);
    dirsync_calls = fault_vfs_op_calls(&v, FAULT_OP_DIRSYNC);
    CHECK_ERR(v.os.rename(&v.os, "m1.txt", "m3.txt",
                          OS_RENAME_SYNC_DIR),
              OS_OK);
    CHECK(fault_vfs_op_calls(&v, FAULT_OP_DIRSYNC) == dirsync_calls + 1);
    saw_rename = 0;
    saw_dirsync = 0;
    {
        size_t n = fault_vfs_log_count(&v);
        for (i = 0; i < n; i++) {
            e = fault_vfs_log_at(&v, i);
            if (e != NULL && e->op == FAULT_OP_RENAME &&
                strcmp(e->path, "m1.txt") == 0 &&
                e->flags == OS_RENAME_SYNC_DIR && e->result == OS_OK) {
                saw_rename = 1;
            }
            if (saw_rename && e != NULL && e->op == FAULT_OP_DIRSYNC &&
                strcmp(e->path, ".") == 0 && e->result == OS_OK) {
                saw_dirsync = 1;
            }
        }
    }
    CHECK(saw_rename && saw_dirsync);

    /* Different parents -> two DIRSYNC entries. */
    make_mock_file(&v, "dir1/a.txt", "A");
    fault_vfs_clear_log(&v);
    dirsync_calls = fault_vfs_op_calls(&v, FAULT_OP_DIRSYNC);
    CHECK_ERR(v.os.rename(&v.os, "dir1/a.txt", "dir2/b.txt",
                          OS_RENAME_SYNC_DIR),
              OS_OK);
    CHECK(fault_vfs_op_calls(&v, FAULT_OP_DIRSYNC) == dirsync_calls + 2);
    saw_rename = 0;
    saw_dirsync = 0;
    {
        int saw_d1 = 0, saw_d2 = 0;
        size_t n = fault_vfs_log_count(&v);
        for (i = 0; i < n; i++) {
            e = fault_vfs_log_at(&v, i);
            if (e != NULL && e->op == FAULT_OP_RENAME &&
                e->result == OS_OK) {
                saw_rename++;
            }
            if (saw_rename && e != NULL && e->op == FAULT_OP_DIRSYNC) {
                if (strcmp(e->path, "dir1") == 0) saw_d1++;
                if (strcmp(e->path, "dir2") == 0) saw_d2++;
            }
        }
        CHECK(saw_d1 == 1 && saw_d2 == 1);
    }

    /* Parent DIRSYNC failure after rename returns durability error and stops
     * after the first failed parent flush. File move already happened. */
    make_mock_file(&v, "dir1/c.txt", "C");
    fault_vfs_clear_log(&v);
    dirsync_calls = fault_vfs_op_calls(&v, FAULT_OP_DIRSYNC);
    CHECK_ERR(fault_vfs_add_rule(&v, FAULT_OP_DIRSYNC, "dir1",
                                 dirsync_calls + 1, 0, FAULT_MODE_ERROR,
                                 OS_IOERR, 0, 0),
              OS_OK);
    CHECK_ERR(v.os.rename(&v.os, "dir1/c.txt", "dir2/d.txt",
                          OS_RENAME_SYNC_DIR),
              OS_IOERR);
    CHECK(!fault_store_exists(&v.store, "dir1/c.txt"));
    expect_mock_file(&v, "dir2/d.txt", "C");
    CHECK(fault_vfs_op_calls(&v, FAULT_OP_DIRSYNC) == dirsync_calls + 1);
    fault_vfs_clear_faults(&v);

    /* Invalid parent for rename destination leaves source in place. */
    make_mock_file(&v, "orphan.txt", "O");
    make_mock_file(&v, "plain.txt", "P");
    CHECK_ERR(v.os.rename(&v.os, "orphan.txt", "ghost/child.txt", 0),
              OS_NOTFOUND);
    CHECK_ERR(v.os.rename(&v.os, "orphan.txt", "plain.txt/child.txt", 0),
              OS_NOTDIR);
    expect_mock_file(&v, "orphan.txt", "O");

    /* ---- sync_parent_dir semantics ---- */
    fault_vfs_clear_log(&v);
    log_before = fault_vfs_log_count(&v);
    {
        uint64_t pcalls = fault_vfs_op_calls(&v, FAULT_OP_SYNC_PARENT_DIR);
        uint64_t psucc = fault_vfs_op_success(&v, FAULT_OP_SYNC_PARENT_DIR);
        /* Missing target with existing parent succeeds. */
        CHECK_ERR(v.os.sync_parent_dir(&v.os, "spdir/newfile"), OS_OK);
        CHECK(fault_vfs_op_calls(&v, FAULT_OP_SYNC_PARENT_DIR) == pcalls + 1);
        CHECK(fault_vfs_op_success(&v, FAULT_OP_SYNC_PARENT_DIR) ==
              psucc + 1);
        e = fault_vfs_log_at(&v, log_before);
        CHECK(e != NULL && e->op == FAULT_OP_SYNC_PARENT_DIR &&
              strcmp(e->path, "spdir/newfile") == 0 &&
              e->result == OS_OK);

        /* Flat missing target in cwd has existing "." parent. */
        CHECK_ERR(v.os.sync_parent_dir(&v.os, "no-such-file"), OS_OK);
        /* Missing parent fails with OS_NOTFOUND. */
        CHECK_ERR(v.os.sync_parent_dir(&v.os, "ghostdir/file"), OS_NOTFOUND);
        CHECK(fault_vfs_op_success(&v, FAULT_OP_SYNC_PARENT_DIR) ==
              psucc + 2);
        /* Non-directory parent fails with OS_NOTDIR. */
        CHECK_ERR(v.os.sync_parent_dir(&v.os, "plain.txt/child"), OS_NOTDIR);
        /* Root/null/empty are invalid and do not count. */
        pcalls = fault_vfs_op_calls(&v, FAULT_OP_SYNC_PARENT_DIR);
        CHECK_ERR(v.os.sync_parent_dir(&v.os, NULL), OS_INVAL);
        CHECK_ERR(v.os.sync_parent_dir(&v.os, ""), OS_INVAL);
        CHECK_ERR(v.os.sync_parent_dir(&v.os, "/"), OS_INVAL);
        CHECK_ERR(v.os.sync_parent_dir(&v.os, "\\"), OS_INVAL);
        CHECK_ERR(v.os.sync_parent_dir(&v.os, "C:\\"), OS_INVAL);
        CHECK(fault_vfs_op_calls(&v, FAULT_OP_SYNC_PARENT_DIR) == pcalls);
    }
    /* sync_parent_dir fault injection: ERROR/ENOSPC work, others rejected. */
    CHECK_ERR(fault_vfs_add_rule(&v, FAULT_OP_SYNC_PARENT_DIR,
                                 "spdir/newfile",
                                 fault_vfs_op_calls(&v,
                                     FAULT_OP_SYNC_PARENT_DIR) + 1,
                                 0, FAULT_MODE_ERROR, OS_IOERR, 0, 0),
              OS_OK);
    CHECK_ERR(v.os.sync_parent_dir(&v.os, "spdir/newfile"), OS_IOERR);
    fault_vfs_clear_faults(&v);
    CHECK_ERR(fault_vfs_add_rule(&v, FAULT_OP_SYNC_PARENT_DIR, NULL,
                                 fault_vfs_op_calls(&v,
                                     FAULT_OP_SYNC_PARENT_DIR) + 1,
                                 0, FAULT_MODE_ENOSPC, 0, 0, 0),
              OS_OK);
    CHECK_ERR(v.os.sync_parent_dir(&v.os, "spdir/newfile"), OS_NOSPC);
    fault_vfs_clear_faults(&v);
    CHECK_ERR(fault_vfs_add_rule(&v, FAULT_OP_SYNC_PARENT_DIR, NULL, 1, 0,
                                 FAULT_MODE_ZERO, 0, 0, 0),
              OS_INVAL);
    CHECK_ERR(fault_vfs_add_rule(&v, FAULT_OP_SYNC_PARENT_DIR, NULL, 1, 0,
                                 FAULT_MODE_SHORT, 0, 0, 0),
              OS_INVAL);

    (void)saw_dirsync;
    fault_vfs_destroy(&v);
}

static void prealloc_bad_mode_hook(FaultVfs *vfs, FaultOp op,
                                   const char *path, int64_t offset,
                                   int64_t size, uint64_t call_no,
                                   void *ctx, FaultDecision *out) {
    int *hits = (int *)ctx;
    (void)vfs;
    (void)path;
    (void)offset;
    (void)size;
    (void)call_no;
    if (op == FAULT_OP_PREALLOCATE) {
        (*hits)++;
        out->mode = FAULT_MODE_TORN_PREFIX; /* unsupported for preallocate */
    }
}

static void test_preallocate_fault_modes(void) {
    FaultVfs v;
    os_file *f;
    os_file *ro;
    int64_t size = 0;
    size_t reserved = 0;
    uint8_t buf[16];
    int hits = 0;
    uint64_t calls_before;

    fault_vfs_init(&v);
    f = os_alloc_file(&v.os);
    CHECK(f != NULL);
    CHECK_ERR(v.os.open(&v.os, "pre.bin", f,
                        OS_OPEN_CREATE | OS_OPEN_READWRITE, NULL),
              OS_OK);
    CHECK_ERR(f->methods->write(f, "0123456789", 10, 0), 10);
    CHECK_ERR(f->methods->file_size(f, &size), OS_OK);
    CHECK(size == 10);
    CHECK_ERR(fault_store_reserved_size(&v.store, "pre.bin", &reserved),
              OS_OK);
    CHECK(reserved == 10);

    /* Successful preallocation reserves capacity without changing size/data. */
    fault_vfs_clear_log(&v);
    calls_before = fault_vfs_op_calls(&v, FAULT_OP_PREALLOCATE);
    CHECK_ERR(f->methods->preallocate(f, 4096), OS_OK);
    CHECK(fault_vfs_op_calls(&v, FAULT_OP_PREALLOCATE) == calls_before + 1);
    CHECK(fault_vfs_op_success(&v, FAULT_OP_PREALLOCATE) == 1);
    CHECK_ERR(f->methods->file_size(f, &size), OS_OK);
    CHECK(size == 10);
    CHECK_ERR(fault_store_reserved_size(&v.store, "pre.bin", &reserved),
              OS_OK);
    CHECK(reserved == 4096);
    memset(buf, 0, sizeof(buf));
    CHECK_ERR(f->methods->read(f, buf, 10, 0), 10);
    CHECK(memcmp(buf, "0123456789", 10) == 0);
    {
        const FaultOpLogEntry *e = fault_vfs_log_at(&v, 0);
        CHECK(e != NULL && e->op == FAULT_OP_PREALLOCATE &&
              strcmp(e->path, "pre.bin") == 0 && e->size == 4096 &&
              e->result == OS_OK);
    }

    /* size <= current logical size is a no-op success. */
    CHECK_ERR(f->methods->preallocate(f, 5), OS_OK);
    CHECK_ERR(f->methods->preallocate(f, 10), OS_OK);
    CHECK_ERR(fault_store_reserved_size(&v.store, "pre.bin", &reserved),
              OS_OK);
    CHECK(reserved == 4096);
    CHECK_ERR(f->methods->file_size(f, &size), OS_OK);
    CHECK(size == 10);

    /* Failure injection leaves logical size, reservation and data intact. */
    CHECK_ERR(fault_vfs_add_rule(&v, FAULT_OP_PREALLOCATE, "pre.bin",
                                 fault_vfs_op_calls(&v,
                                     FAULT_OP_PREALLOCATE) + 1,
                                 0, FAULT_MODE_ERROR, OS_IOERR, 0, 0),
              OS_OK);
    CHECK_ERR(f->methods->preallocate(f, 8192), OS_IOERR);
    CHECK_ERR(f->methods->file_size(f, &size), OS_OK);
    CHECK(size == 10);
    CHECK_ERR(fault_store_reserved_size(&v.store, "pre.bin", &reserved),
              OS_OK);
    CHECK(reserved == 4096);
    memset(buf, 0, sizeof(buf));
    CHECK_ERR(f->methods->read(f, buf, 10, 0), 10);
    CHECK(memcmp(buf, "0123456789", 10) == 0);
    fault_vfs_clear_faults(&v);

    CHECK_ERR(fault_vfs_add_rule(&v, FAULT_OP_PREALLOCATE, NULL,
                                 fault_vfs_op_calls(&v,
                                     FAULT_OP_PREALLOCATE) + 1,
                                 0, FAULT_MODE_ENOSPC, 0, 0, 0),
              OS_OK);
    CHECK_ERR(f->methods->preallocate(f, 8192), OS_NOSPC);
    CHECK_ERR(fault_store_reserved_size(&v.store, "pre.bin", &reserved),
              OS_OK);
    CHECK(reserved == 4096);
    fault_vfs_clear_faults(&v);

    /* Unsupported modes are rejected; hook returning one is a hard error. */
    CHECK_ERR(fault_vfs_add_rule(&v, FAULT_OP_PREALLOCATE, NULL, 1, 0,
                                 FAULT_MODE_SHORT, 0, 0, 0),
              OS_INVAL);
    CHECK_ERR(fault_vfs_add_rule(&v, FAULT_OP_PREALLOCATE, NULL, 1, 0,
                                 FAULT_MODE_ZERO, 0, 0, 0),
              OS_INVAL);
    CHECK_ERR(fault_vfs_add_rule(&v, FAULT_OP_PREALLOCATE, NULL, 1, 0,
                                 FAULT_MODE_TORN_PREFIX, 0, 0, 0),
              OS_INVAL);
    CHECK_ERR(fault_vfs_add_rule(&v, FAULT_OP_PREALLOCATE, NULL, 1, 0,
                                 FAULT_MODE_TORN_SUFFIX, 0, 0, 0),
              OS_INVAL);
    fault_vfs_set_hook(&v, prealloc_bad_mode_hook, &hits);
    CHECK_ERR(f->methods->preallocate(f, 8192), OS_IOERR);
    CHECK(hits == 1);
    CHECK_ERR(fault_store_reserved_size(&v.store, "pre.bin", &reserved),
              OS_OK);
    CHECK(reserved == 4096);
    fault_vfs_clear_faults(&v);

    /* Readonly handle returns OS_READONLY (after argument validation). */
    ro = os_alloc_file(&v.os);
    CHECK(ro != NULL);
    CHECK_ERR(v.os.open(&v.os, "pre.bin", ro, OS_OPEN_READONLY, NULL),
              OS_OK);
    CHECK_ERR(ro->methods->preallocate(ro, 8192), OS_READONLY);
    CHECK_ERR(ro->methods->preallocate(ro, -1), OS_INVAL);
    CHECK_ERR(ro->methods->preallocate(NULL, 8192), OS_INVAL);
    CHECK_ERR(ro->methods->close(ro), OS_OK);
    os_free_file(ro);

    /* Closed handle -> OS_ERROR; negative size -> OS_INVAL. */
    CHECK_ERR(f->methods->preallocate(f, -1), OS_INVAL);
    CHECK_ERR(f->methods->close(f), OS_OK);
    CHECK_ERR(f->methods->preallocate(f, 8192), OS_ERROR);
    os_free_file(f);
    fault_vfs_destroy(&v);
}

static void truncate_bad_mode_hook(FaultVfs *vfs, FaultOp op,
                                   const char *path, int64_t offset,
                                   int64_t size, uint64_t call_no,
                                   void *ctx, FaultDecision *out) {
    int *hits = (int *)ctx;
    (void)vfs;
    (void)path;
    (void)offset;
    (void)size;
    (void)call_no;
    if (op == FAULT_OP_TRUNCATE) {
        (*hits)++;
        out->mode = FAULT_MODE_ZERO; /* unsupported for truncate */
    }
}

static void test_truncate_fault_modes(void) {
    FaultVfs v;
    os_file *f;
    int64_t size = 0;
    uint8_t buf[4];
    int hits = 0;
    uint64_t next;

    fault_vfs_init(&v);
    f = os_alloc_file(&v.os);
    CHECK_ERR(v.os.open(&v.os, "t.bin", f,
                        OS_OPEN_CREATE | OS_OPEN_READWRITE, NULL),
              OS_OK);
    CHECK_ERR(f->methods->write(f, "0123456789", 10, 0), 10);

    next = fault_vfs_op_calls(&v, FAULT_OP_TRUNCATE) + 1;
    CHECK_ERR(fault_vfs_add_rule(&v, FAULT_OP_TRUNCATE, NULL, next, 0,
                                 FAULT_MODE_ZERO, 0, 0, 0),
              OS_INVAL);
    CHECK_ERR(fault_vfs_add_rule(&v, FAULT_OP_TRUNCATE, NULL, next, 0,
                                 FAULT_MODE_SHORT, 0, 0, 0),
              OS_INVAL);
    CHECK_ERR(fault_vfs_add_rule(&v, FAULT_OP_TRUNCATE, NULL, next, 0,
                                 FAULT_MODE_TORN_PREFIX, 0, 0, 0),
              OS_INVAL);
    CHECK_ERR(fault_vfs_add_rule(&v, FAULT_OP_TRUNCATE, NULL, next, 0,
                                 FAULT_MODE_TORN_SUFFIX, 0, 0, 0),
              OS_INVAL);

    CHECK_ERR(fault_vfs_add_rule(&v, FAULT_OP_TRUNCATE, NULL, next, 0,
                                 FAULT_MODE_ERROR, OS_IOERR, 0, 0),
              OS_OK);
    CHECK_ERR(f->methods->truncate(f, 3), OS_IOERR);
    CHECK_ERR(f->methods->file_size(f, &size), OS_OK);
    CHECK(size == 10);

    CHECK_ERR(fault_vfs_add_rule(&v, FAULT_OP_TRUNCATE, NULL,
                                 fault_vfs_op_calls(&v, FAULT_OP_TRUNCATE) + 1,
                                 0, FAULT_MODE_ENOSPC, 0, 0, 0),
              OS_OK);
    CHECK_ERR(f->methods->truncate(f, 3), OS_NOSPC);
    CHECK_ERR(f->methods->file_size(f, &size), OS_OK);
    CHECK(size == 10);

    fault_vfs_set_hook(&v, truncate_bad_mode_hook, &hits);
    CHECK_ERR(f->methods->truncate(f, 3), OS_IOERR);
    CHECK(hits == 1);
    CHECK_ERR(f->methods->file_size(f, &size), OS_OK);
    CHECK(size == 10);
    fault_vfs_clear_faults(&v);

    CHECK_ERR(f->methods->truncate(f, 3), OS_OK);
    CHECK_ERR(f->methods->file_size(f, &size), OS_OK);
    CHECK(size == 3);
    memset(buf, 0, sizeof(buf));
    CHECK_ERR(f->methods->read(f, buf, 3, 0), 3);
    CHECK(memcmp(buf, "012", 3) == 0);

    CHECK_ERR(f->methods->close(f), OS_OK);
    os_free_file(f);
    fault_vfs_destroy(&v);
}

typedef struct HookCtx {
    int armed;
    int hits;
    int64_t fail_offset;
} HookCtx;

static void offset_hook(FaultVfs *vfs, FaultOp op, const char *path,
                        int64_t offset, int64_t size, uint64_t call_no,
                        void *ctx, FaultDecision *out) {
    HookCtx *h = (HookCtx *)ctx;
    (void)vfs;
    (void)path;
    (void)size;
    (void)call_no;
    if (h->armed && op == FAULT_OP_WRITE && offset == h->fail_offset) {
        h->hits++;
        out->mode = FAULT_MODE_ERROR;
        out->err = OS_IOERR;
        out->crash = 1;
    }
}

static void test_short_zero_torn_io(void) {
    FaultVfs v;
    os_file *f;
    uint8_t data[16];
    uint8_t buf[16];
    uint8_t pat[10];
    uint8_t expect[10];
    size_t i;
    int64_t sz = 0;

    for (i = 0; i < 16; i++) data[i] = (uint8_t)(0x10 + i);
    for (i = 0; i < 10; i++) pat[i] = (uint8_t)(0xA0 + i);

    fault_vfs_init(&v);
    f = os_alloc_file(&v.os);
    CHECK_ERR(v.os.open(&v.os, "io.bin", f,
                        OS_OPEN_CREATE | OS_OPEN_READWRITE, NULL),
              OS_OK);
    CHECK_ERR(f->methods->write(f, data, 16, 0), 16);
    CHECK_ERR(f->methods->close(f), OS_OK);

    f = os_alloc_file(&v.os);
    CHECK_ERR(v.os.open(&v.os, "io.bin", f, OS_OPEN_READWRITE, NULL), OS_OK);

    /* Short read returns count and writes only that prefix. */
    CHECK_ERR(schedule_next(&v, FAULT_OP_READ, FAULT_MODE_SHORT, 4), OS_OK);
    memset(buf, 0xEE, sizeof(buf));
    CHECK_ERR(f->methods->read(f, buf, 10, 0), 4);
    CHECK(memcmp(buf, data, 4) == 0);
    for (i = 4; i < 10; i++) CHECK(buf[i] == 0xEE);
    CHECK_ERR(f->methods->read(f, buf, 10, 0), 10);
    CHECK(memcmp(buf, data, 10) == 0);

    /* Zero-progress read. */
    CHECK_ERR(schedule_next(&v, FAULT_OP_READ, FAULT_MODE_ZERO, 0), OS_OK);
    memset(buf, 0x77, sizeof(buf));
    CHECK_ERR(f->methods->read(f, buf, 10, 0), 0);
    for (i = 0; i < 10; i++) CHECK(buf[i] == 0x77);

    /* Short write persists only the returned prefix. */
    CHECK_ERR(schedule_next(&v, FAULT_OP_WRITE, FAULT_MODE_SHORT, 3), OS_OK);
    CHECK_ERR(f->methods->write(f, pat, 8, 2), 3);
    memset(buf, 0, sizeof(buf));
    CHECK_ERR(f->methods->read(f, buf, 10, 0), 10);
    CHECK(buf[0] == data[0] && buf[1] == data[1]);
    CHECK(memcmp(buf + 2, pat, 3) == 0);
    CHECK(buf[5] == data[5]);  /* untouched suffix */

    /* Zero-progress write leaves file unchanged. */
    {
        uint8_t before[16];
        CHECK_ERR(f->methods->read(f, before, 16, 0), 16);
        CHECK_ERR(schedule_next(&v, FAULT_OP_WRITE, FAULT_MODE_ZERO, 0),
                  OS_OK);
        CHECK_ERR(f->methods->write(f, pat, 10, 0), 0);
        CHECK_ERR(f->methods->read(f, buf, 16, 0), 16);
        CHECK(memcmp(buf, before, 16) == 0);
    }

    /* Silent torn prefix: API reports the full write but only prefix lands. */
    CHECK_ERR(f->methods->write(f, data, 16, 0), 16);
    CHECK_ERR(schedule_next(&v, FAULT_OP_WRITE, FAULT_MODE_TORN_PREFIX, 5),
              OS_OK);
    CHECK_ERR(f->methods->write(f, pat, 10, 0), 10);
    CHECK_ERR(f->methods->file_size(f, &sz), OS_OK);
    CHECK(sz >= 10);
    CHECK_ERR(f->methods->read(f, buf, 10, 0), 10);
    CHECK(memcmp(buf, pat, 5) == 0);
    CHECK(memcmp(buf + 5, data + 5, 5) == 0);

    /* Torn suffix: first bytes are valid, suffix is corrupted deterministically. */
    CHECK_ERR(f->methods->write(f, data, 16, 0), 16);
    CHECK_ERR(schedule_next(&v, FAULT_OP_WRITE, FAULT_MODE_TORN_SUFFIX, 4),
              OS_OK);
    CHECK_ERR(f->methods->write(f, pat, 10, 0), 10);
    CHECK_ERR(f->methods->read(f, buf, 10, 0), 10);
    for (i = 0; i < 10; i++) expect[i] = pat[i];
    for (i = 6; i < 10; i++) expect[i] ^= 0xFFu;
    CHECK(memcmp(buf, expect, 10) == 0);
    CHECK_ERR(f->methods->close(f), OS_OK);
    os_free_file(f);

    /* Hook-based per-call decision with offset filter. */
    f = os_alloc_file(&v.os);
    CHECK_ERR(v.os.open(&v.os, "hook.bin", f,
                        OS_OPEN_CREATE | OS_OPEN_READWRITE, NULL),
              OS_OK);
    {
        HookCtx h;
        h.armed = 1;
        h.hits = 0;
        h.fail_offset = 4;
        fault_vfs_clear_faults(&v);
        fault_vfs_set_hook(&v, offset_hook, &h);
        CHECK_ERR(f->methods->write(f, pat, 2, 0), 2);
        CHECK(h.hits == 0);
        CHECK_ERR(f->methods->write(f, pat, 2, 4), OS_IOERR);
        CHECK(h.hits == 1);
        CHECK(fault_vfs_crashed(&v));
    }
    os_free_file(f);
    fault_vfs_destroy(&v);
}

static void test_corruption_helpers(void) {
    FaultStore s;
    FaultStore s2;
    uint8_t data[32];
    uint8_t buf[32];
    uint8_t *file = NULL;
    size_t len = 0;
    size_t got = 0;
    size_t i;
    CorruptionWalRecord recs[4];
    int nrec;
    uint8_t walbuf[80];

    for (i = 0; i < 32; i++) data[i] = (uint8_t)i;
    fault_store_init(&s);
    CHECK_ERR(fault_store_write_file(&s, "c.bin", data, 32), OS_OK);

    CHECK_ERR(corruption_flip_bit(&s, "c.bin", 3, 2), OS_OK);
    CHECK_ERR(fault_store_read_at(&s, "c.bin", 0, buf, 32, &got), OS_OK);
    CHECK(got == 32);
    CHECK(buf[3] == (uint8_t)(3 ^ 4));
    CHECK(buf[2] == 2 && buf[4] == 4);
    CHECK_ERR(corruption_flip_bit(&s, "c.bin", 0, 8), OS_INVAL);
    CHECK_ERR(corruption_flip_bit(&s, "c.bin", 32, 0), OS_INVAL);

    CHECK_ERR(fault_store_write_file(&s, "c.bin", data, 32), OS_OK);
    CHECK_ERR(corruption_flip_bits(&s, "c.bin", 0, 5, 1234), OS_OK);
    CHECK_ERR(fault_store_read_file(&s, "c.bin", &file, &len), OS_OK);
    CHECK(len == 32);
    {
        uint8_t first[32];
        memcpy(first, file, 32);
        free(file);
        file = NULL;
        CHECK_ERR(fault_store_write_file(&s, "c.bin", data, 32), OS_OK);
        CHECK_ERR(corruption_flip_bits(&s, "c.bin", 0, 5, 1234), OS_OK);
        CHECK_ERR(fault_store_read_file(&s, "c.bin", &file, &len), OS_OK);
        CHECK(memcmp(first, file, 32) == 0);
        free(file);
        file = NULL;
        CHECK(memcmp(first, data, 32) != 0);
    }

    CHECK_ERR(fault_store_write_file(&s, "c.bin", data, 32), OS_OK);
    CHECK_ERR(corruption_xor_const(&s, "c.bin", 1, 4, 0x0F), OS_OK);
    CHECK_ERR(corruption_fill(&s, "c.bin", 8, 2, 0xAA), OS_OK);
    CHECK_ERR(corruption_zero(&s, "c.bin", 10, 2), OS_OK);
    CHECK_ERR(corruption_patch_u32(&s, "c.bin", 12, 0x11223344u), OS_OK);
    CHECK_ERR(corruption_patch_u64(&s, "c.bin", 16, 0x0102030405060708ULL),
              OS_OK);
    CHECK_ERR(fault_store_read_file(&s, "c.bin", &file, &len), OS_OK);
    CHECK(file[1] == (uint8_t)(1 ^ 0x0F));
    CHECK(file[2] == (uint8_t)(2 ^ 0x0F));
    CHECK(file[4] == (uint8_t)(4 ^ 0x0F));
    CHECK(file[5] == 5);
    CHECK(file[8] == 0xAA && file[9] == 0xAA);
    CHECK(file[10] == 0 && file[11] == 0);
    CHECK(file[12] == 0x44 && file[13] == 0x33 && file[14] == 0x22 &&
          file[15] == 0x11);
    CHECK(file[16] == 0x08 && file[17] == 0x07 && file[23] == 0x01);
    free(file);
    file = NULL;

    CHECK_ERR(corruption_truncate(&s, "c.bin", 10), OS_OK);
    CHECK_ERR(fault_store_file_size(&s, "c.bin", &len), OS_OK);
    CHECK(len == 10);
    fault_store_init(&s2);
    CHECK_ERR(corruption_copy_file(&s, "c.bin", &s2, "copy.bin"), OS_OK);
    CHECK(fault_store_exists(&s2, "copy.bin"));
    CHECK_ERR(corruption_remove(&s2, "copy.bin"), OS_OK);
    CHECK(!fault_store_exists(&s2, "copy.bin"));
    fault_store_destroy(&s2);

    /* WAL scanner + field corruptions on a synthetic v2 record. */
    memset(walbuf, 0, sizeof(walbuf));
    walbuf[0] = 0x32; walbuf[1] = 0x4C; walbuf[2] = 0x41; walbuf[3] = 0x57;
    walbuf[4] = 2; /* version */
    walbuf[6] = 1; /* commit type */
    walbuf[8] = 7; /* txn id */
    walbuf[16] = 7; /* lsn */
    walbuf[24] = 1; /* count */
    walbuf[28] = 16; /* page_size */
    walbuf[32] = 24; /* payload_len = 8 + 16 */
    walbuf[40] = 80; /* record_len = 48 + 24 + 8 */
    /* page id at 48..55 = 3, payload 56..71, checksum 72..75, trailer 76..79 */
    walbuf[48] = 3;
    walbuf[56] = 0x5C;
    walbuf[76] = 0x45; walbuf[77] = 0x4C; walbuf[78] = 0x41; walbuf[79] = 0x57;
    CHECK_ERR(fault_store_write_file(&s, "wal.log", walbuf, sizeof(walbuf)),
              OS_OK);
    nrec = corruption_scan_wal_records(walbuf, sizeof(walbuf), 16, recs, 4);
    CHECK(nrec == 1);
    CHECK(recs[0].offset == 0 && recs[0].length == 80 &&
          recs[0].lsn == 7 && recs[0].count == 1);
    CHECK_ERR(corruption_wal_corrupt_payload(&s, "wal.log", &recs[0], 0xFF),
              OS_OK);
    CHECK_ERR(fault_store_read_at(&s, "wal.log", 56, buf, 1, &got), OS_OK);
    CHECK(got == 1 && buf[0] == (uint8_t)(0x5C ^ 0xFF));
    CHECK_ERR(fault_store_write_file(&s, "wal.log", walbuf, sizeof(walbuf)),
              OS_OK);
    CHECK_ERR(corruption_wal_corrupt_checksum(&s, "wal.log", &recs[0]),
              OS_OK);
    CHECK_ERR(fault_store_read_at(&s, "wal.log", 72, buf, 1, &got), OS_OK);
    CHECK(buf[0] != 0);
    CHECK_ERR(fault_store_write_file(&s, "wal.log", walbuf, sizeof(walbuf)),
              OS_OK);
    CHECK_ERR(corruption_wal_corrupt_header(&s, "wal.log", &recs[0]), OS_OK);
    CHECK_ERR(fault_store_read_at(&s, "wal.log", 0, buf, 4, &got), OS_OK);
    CHECK(buf[0] != 0x32);
    CHECK_ERR(fault_store_write_file(&s, "wal.log", walbuf, sizeof(walbuf)),
              OS_OK);
    CHECK_ERR(corruption_wal_corrupt_trailer(&s, "wal.log", &recs[0]),
              OS_OK);
    CHECK_ERR(fault_store_read_at(&s, "wal.log", 76, buf, 4, &got), OS_OK);
    CHECK(buf[0] != 0x45);
    CHECK_ERR(fault_store_write_file(&s, "wal.log", walbuf, sizeof(walbuf)),
              OS_OK);
    CHECK_ERR(corruption_wal_set_lsn(&s, "wal.log", &recs[0], 99), OS_OK);
    CHECK_ERR(fault_store_read_file(&s, "wal.log", &file, &len), OS_OK);
    nrec = corruption_scan_wal_records(file, len, 16, recs, 4);
    CHECK(nrec == 1 && recs[0].lsn == 99);
    free(file);
    file = NULL;
    CHECK_ERR(corruption_wal_set_count(&s, "wal.log", &recs[0], 4), OS_OK);
    CHECK_ERR(fault_store_read_file(&s, "wal.log", &file, &len), OS_OK);
    nrec = corruption_scan_wal_records(file, len, 16, recs, 4);
    CHECK(nrec == 0); /* inconsistent record lengths */
    free(file);
    file = NULL;
    fault_store_destroy(&s);
}

static void test_crash_harness_basic(void) {
    CrashHarness h;
    FaultStore snap;
    RefModel expected;
    int i;
    int bad;

    CHECK_ERR(crash_harness_create(&h, "harness_basic", 512, 3), OS_OK);
    CHECK_ERR(crash_harness_run_puts(&h, 0, 12), OS_OK);
    for (i = 0; i < 12; i += 3) {
        CHECK_ERR(crash_harness_remove(&h, i), OS_OK);
    }
    CHECK(crash_harness_verify(&h, &h.model, "initial") == 0);
    CHECK_ERR(ref_model_clone(&h.model, &expected), OS_OK);

    fault_store_init(&snap);
    CHECK_ERR(crash_harness_capture(&h, &snap), OS_OK);
    crash_harness_abandon(&h);
    CHECK_ERR(crash_harness_restart(&h, &snap), OS_OK);
    bad = crash_harness_verify(&h, &expected, "reopen");
    CHECK(bad == 0);
    CHECK_ERR(crash_harness_close(&h), OS_OK);

    ref_model_destroy(&h.model);
    ref_model_destroy(&expected);
    fault_store_destroy(&snap);
}

static void test_crash_harness_fault_stop(void) {
    CrashHarness h;
    FaultStore snap;
    RefModel expected;
    int i;
    int bad;

    CHECK_ERR(crash_harness_create(&h, "harness_crash", 512, 2), OS_OK);
    CHECK_ERR(crash_harness_run_puts(&h, 100, 5), OS_OK);
    /* Crash during the WAL append of the next put (before it is durable). */
    {
        uint64_t next_write = fault_vfs_op_calls(&h.vfs, FAULT_OP_WRITE) + 1;
        CHECK_ERR(fault_vfs_add_rule(&h.vfs, FAULT_OP_WRITE,
                                     "harness_crash.wal.mwal.log", next_write,
                                     0, FAULT_MODE_ERROR, OS_IOERR, 0, 1),
                  OS_OK);
    }
    for (i = 0; i < 5; i++) {
        int rc = crash_harness_put(&h, 200 + i, 9000u + (uint64_t)i);
        if (rc != OS_OK || fault_vfs_crashed(&h.vfs)) break;
    }
    CHECK(fault_vfs_crashed(&h.vfs));
    CHECK_ERR(ref_model_clone(&h.model, &expected), OS_OK);

    fault_store_init(&snap);
    CHECK_ERR(crash_harness_capture(&h, &snap), OS_OK);
    crash_harness_abandon(&h);
    CHECK_ERR(crash_harness_restart(&h, &snap), OS_OK);
    bad = crash_harness_verify(&h, &expected, "after_fault_crash");
    CHECK(bad == 0);
    CHECK_ERR(crash_harness_close(&h), OS_OK);

    ref_model_destroy(&h.model);
    ref_model_destroy(&expected);
    fault_store_destroy(&snap);
}

int main(void) {
    test_ref_model();
    test_fault_store_and_vfs_basic();
    test_fault_counters_and_errors();
    test_crash_only_hook_stops_write();
    test_remove_sync_dir_semantics();
    test_rename_and_sync_parent_dir();
    test_preallocate_fault_modes();
    test_truncate_fault_modes();
    test_short_zero_torn_io();
    test_corruption_helpers();
    test_crash_harness_basic();
    test_crash_harness_fault_stop();

    if (failures == 0) {
        printf("test_harness: ALL TESTS PASSED\n");
        return 0;
    }
    printf("test_harness: %d FAILURES\n", failures);
    return 1;
}
