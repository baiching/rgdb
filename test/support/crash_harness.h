/*
 * crash_harness.h - reusable B+tree crash/recovery harness.
 *
 * A harness owns a FaultVfs and an open BTree plus a RefModel that mirrors
 * only the transactions the tree API acknowledged with OS_OK. To simulate a
 * process crash:
 *   1. inject a fault/crash point in h->vfs,
 *   2. run storage API calls (stopping when fault_vfs_crashed() or an error),
 *   3. crash_harness_capture() clones the persisted FaultStore bytes,
 *   4. crash_harness_abandon() drops the tree without btree_close and frees
 *      the old VFS backing store (simulating loss of process memory),
 *   5. crash_harness_restart() creates a fresh FaultVfs from the captured
 *      store and reopens the tree (runs WAL recovery),
 *   6. crash_harness_verify() compares recovered contents to the RefModel.
 *
 * Corruption can be applied to the captured FaultStore before restart.
 */
#ifndef RGDB_TEST_CRASH_HARNESS_H
#define RGDB_TEST_CRASH_HARNESS_H

#include <stddef.h>
#include <stdint.h>

#include "fault_vfs.h"
#include "ref_model.h"
#include "storage/bptree_disk.h"

typedef struct CrashHarness {
    FaultVfs vfs;
    BTree *tree;
    RefModel model;
    char db_path[FAULT_VFS_MAX_PATH];
    char wal_path[FAULT_VFS_MAX_PATH];
    size_t page_size;
    size_t slot_count;
    int open;
} CrashHarness;

int crash_harness_create(CrashHarness *h, const char *tag, size_t page_size,
                         size_t slot_count);
int crash_harness_put(CrashHarness *h, int64_t key, uint64_t value);
int crash_harness_remove(CrashHarness *h, int64_t key);
int crash_harness_run_puts(CrashHarness *h, int start, int count);

/* Clone persisted bytes. */
int crash_harness_capture(const CrashHarness *h, FaultStore *out_store);
/* Drop tree without flushing/closing and destroy the old VFS/store. */
void crash_harness_abandon(CrashHarness *h);
/* Fresh VFS from persisted clone + btree_open (recovery). */
int crash_harness_restart(CrashHarness *h, const FaultStore *persisted);
/* Graceful btree_close + VFS destroy (for non-crash cleanup). */
int crash_harness_close(CrashHarness *h);

/* Returns number of mismatches (0 = exact match) and prints diagnostics. */
int crash_harness_verify(const CrashHarness *h, const RefModel *expected,
                         const char *label);

#endif
