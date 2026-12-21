#include "crash_harness.h"

#include <stdio.h>
#include <string.h>

int crash_harness_create(CrashHarness *h, const char *tag, size_t page_size,
                         size_t slot_count) {
    int rc;
    if (h == NULL || tag == NULL) return OS_INVAL;
    memset(h, 0, sizeof(*h));
    ref_model_init(&h->model);
    fault_vfs_init(&h->vfs);
    h->page_size = page_size;
    h->slot_count = slot_count;
    snprintf(h->db_path, sizeof(h->db_path), "%s.db", tag);
    snprintf(h->wal_path, sizeof(h->wal_path), "%s.wal", tag);
    rc = btree_create(&h->vfs.os, h->db_path, h->wal_path, page_size,
                      slot_count, &h->tree);
    if (rc != OS_OK) {
        fault_vfs_destroy(&h->vfs);
        h->tree = NULL;
        h->open = 0;
        return rc;
    }
    h->open = 1;
    return OS_OK;
}

int crash_harness_put(CrashHarness *h, int64_t key, uint64_t value) {
    int rc;
    if (h == NULL || !h->open || h->tree == NULL) return OS_ERROR;
    rc = btree_put(h->tree, key, value);
    if (rc == OS_OK) {
        int mrc = ref_model_put(&h->model, key, value);
        if (mrc != OS_OK) return mrc;
    }
    return rc;
}

int crash_harness_remove(CrashHarness *h, int64_t key) {
    int rc;
    if (h == NULL || !h->open || h->tree == NULL) return OS_ERROR;
    rc = btree_remove(h->tree, key);
    if (rc == OS_OK) {
        int mrc = ref_model_remove(&h->model, key);
        if (mrc != OS_OK) return mrc;
    }
    return rc;
}

int crash_harness_run_puts(CrashHarness *h, int start, int count) {
    int i;
    if (h == NULL) return OS_INVAL;
    for (i = 0; i < count; i++) {
        int64_t key = (int64_t)start + i;
        uint64_t value = (uint64_t)(key * 17 + 3);
        int rc = crash_harness_put(h, key, value);
        if (rc != OS_OK) return rc;
        if (fault_vfs_crashed(&h->vfs)) return OS_IOERR;
    }
    return OS_OK;
}

int crash_harness_capture(const CrashHarness *h, FaultStore *out_store) {
    if (h == NULL || out_store == NULL) return OS_INVAL;
    return fault_vfs_snapshot(&h->vfs, out_store);
}

void crash_harness_abandon(CrashHarness *h) {
    if (h == NULL) return;
    /* Deliberately do NOT call btree_close: its in-memory dirty pages and
     * unflushed cache state must be lost, as in a power cut. The BTree handle
     * itself is leaked on purpose (its opaque internals cannot be freed
     * without flushing); the large FaultStore/VFS allocation is released. */
    h->tree = NULL;
    if (h->open) {
        fault_vfs_destroy(&h->vfs);
    }
    h->open = 0;
}

int crash_harness_restart(CrashHarness *h, const FaultStore *persisted) {
    int rc;
    if (h == NULL || persisted == NULL) return OS_INVAL;
    if (h->open) crash_harness_abandon(h);
    memset(&h->vfs, 0, sizeof(h->vfs));
    rc = fault_vfs_init_from_store(&h->vfs, persisted);
    if (rc != OS_OK) return rc;
    rc = btree_open(&h->vfs.os, h->db_path, h->wal_path, h->page_size,
                    h->slot_count, &h->tree);
    if (rc != OS_OK) {
        h->tree = NULL;
        fault_vfs_destroy(&h->vfs);
        h->open = 0;
        return rc;
    }
    h->open = 1;
    return OS_OK;
}

int crash_harness_close(CrashHarness *h) {
    int rc = OS_OK;
    if (h == NULL) return OS_OK;
    if (h->open && h->tree != NULL) rc = btree_close(h->tree);
    h->tree = NULL;
    if (h->open) fault_vfs_destroy(&h->vfs);
    h->open = 0;
    return rc;
}

int crash_harness_verify(const CrashHarness *h, const RefModel *expected,
                         const char *label) {
    int failures = 0;
    int tree_count;
    size_t i;
    int printed = 0;
    const char *tag = (label != NULL) ? label : "verify";

    if (h == NULL || !h->open || h->tree == NULL) {
        printf("FAIL %s: harness/tree is not open\n", tag);
        return 1;
    }
    tree_count = btree_count(h->tree);
    if (tree_count != (int)ref_model_size(expected)) {
        printf("FAIL %s: btree_count=%d expected=%zu\n", tag, tree_count,
               ref_model_size(expected));
        failures++;
    }
    for (i = 0; i < ref_model_size(expected); i++) {
        int64_t key = 0;
        uint64_t want = 0;
        uint64_t got = 0;
        int rc;
        ref_model_at(expected, i, &key, &want);
        rc = btree_get(h->tree, key, &got);
        if (rc != OS_OK || got != want) {
            if (printed < 16) {
                printf("FAIL %s: key=%lld rc=%d got=%llu expected=%llu\n",
                       tag, (long long)key, rc, (unsigned long long)got,
                       (unsigned long long)want);
                printed++;
            }
            failures++;
        }
    }
    if (!btree_check_invariants(h->tree)) {
        printf("FAIL %s: btree_check_invariants returned false\n", tag);
        failures++;
    }
    return failures;
}
