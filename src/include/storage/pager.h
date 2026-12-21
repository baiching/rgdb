#ifndef RGDB_PAGER_H
#define RGDB_PAGER_H

#include <stddef.h>
#include <stdint.h>

#include "os/os.h"

#define RGDB_PAGER_MAGIC 0x5247444250474D31ULL
#define RGDB_PAGER_VERSION 1u

typedef struct Pager Pager;
typedef struct PagerTxn PagerTxn;

/*
 * In-memory view of pager metadata. Generic fields come from the dual
 * superblock slots; root_page/height/count/max_keys are object metadata stored
 * in the separate object-metadata page (RGDB_OBJECT_META_PAGE_ID), keeping the
 * generic on-disk superblock free of B-tree-specific fields.
 */
typedef struct PagerMeta {
    uint64_t magic;
    uint32_t version;
    uint32_t page_size;
    uint64_t next_page_id;
    uint64_t free_head;
    uint64_t root_page;
    uint64_t height;
    uint64_t count;
    uint64_t max_keys;
    uint64_t next_lsn;
    uint64_t checkpoint_lsn;
    uint64_t generation;
    uint64_t object_meta_page;
} PagerMeta;

int pager_create(const os_vfs *vfs, const char *db_path, const char *wal_path,
                 size_t page_size, size_t slot_count, Pager **out_pager);
int pager_open(const os_vfs *vfs, const char *db_path, const char *wal_path,
               size_t page_size, size_t slot_count, Pager **out_pager);
int pager_close(Pager *pager);
int pager_checkpoint(Pager *pager);

size_t pager_page_size(const Pager *pager);
const PagerMeta *pager_meta(const Pager *pager);
int pager_read_page(Pager *pager, uint64_t page_id, void *buf);

int pager_txn_begin(Pager *pager, PagerTxn **out_txn);
PagerMeta *pager_txn_meta(PagerTxn *txn);
int pager_txn_read_page(PagerTxn *txn, uint64_t page_id,
                        const uint8_t **out_data);
int pager_txn_modify_page(PagerTxn *txn, uint64_t page_id,
                          uint8_t **out_data);
int pager_txn_alloc_page(PagerTxn *txn, uint64_t *out_page_id,
                         uint8_t **out_data);
int pager_txn_free_page(PagerTxn *txn, uint64_t page_id);
int pager_txn_commit(PagerTxn *txn);
void pager_txn_abort(PagerTxn *txn);

#endif
