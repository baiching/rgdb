#include "storage/bptree_disk.h"

#include "storage/format.h"
#include "storage/pager.h"
#include "storage/wal.h"

#include <limits.h>
#include <stdlib.h>
#include <string.h>

#define BTREE_MAX_DEPTH 64

typedef struct SplitResult {
    int did_split;
    int64_t promoted_key;
    uint64_t new_page;
} SplitResult;

struct BTree {
    Pager *pager;
    int max_keys;
    size_t page_size;
};

/* ------------------------------------------------------------------------- */
/* Encoded node access helpers (no typed pointer casts into page buffers)    */
/* ------------------------------------------------------------------------- */

static int node_hdr_read(const BTree *tree, const uint8_t *page,
                         uint64_t page_id, RgdbNodeHeader *out) {
    int rc = rgdb_format_node_header_decode(page, tree->page_size, page_id,
                                            tree->max_keys, out);
    return (rc == OS_OK) ? OS_OK : OS_IOERR;
}

static int node_hdr_write(const BTree *tree, uint8_t *page, uint64_t page_id,
                          const RgdbNodeHeader *hdr) {
    int rc = rgdb_format_node_header_encode(page, tree->page_size, page_id,
                                            tree->max_keys, hdr);
    return (rc == OS_OK) ? OS_OK : OS_IOERR;
}

static int node_key_get(const BTree *tree, const uint8_t *page, uint32_t i,
                        int64_t *out) {
    int rc = rgdb_format_node_get_key(page, tree->page_size, tree->max_keys, i,
                                      out);
    return (rc == OS_OK) ? OS_OK : OS_IOERR;
}

static int node_key_set(const BTree *tree, uint8_t *page, uint32_t i,
                        int64_t key) {
    int rc = rgdb_format_node_set_key(page, tree->page_size, tree->max_keys, i,
                                      key);
    return (rc == OS_OK) ? OS_OK : OS_IOERR;
}

static int node_value_get(const BTree *tree, const uint8_t *page, uint32_t i,
                          uint64_t *out) {
    int rc = rgdb_format_node_get_value(page, tree->page_size, tree->max_keys,
                                        i, out);
    return (rc == OS_OK) ? OS_OK : OS_IOERR;
}

static int node_value_set(const BTree *tree, uint8_t *page, uint32_t i,
                          uint64_t value) {
    int rc = rgdb_format_node_set_value(page, tree->page_size, tree->max_keys,
                                        i, value);
    return (rc == OS_OK) ? OS_OK : OS_IOERR;
}

static int node_child_get(const BTree *tree, const uint8_t *page, uint32_t i,
                          uint64_t *out) {
    int rc = rgdb_format_node_get_child(page, tree->page_size, tree->max_keys,
                                        i, out);
    return (rc == OS_OK) ? OS_OK : OS_IOERR;
}

static int node_child_set(const BTree *tree, uint8_t *page, uint32_t i,
                          uint64_t child) {
    int rc = rgdb_format_node_set_child(page, tree->page_size, tree->max_keys,
                                        i, child);
    return (rc == OS_OK) ? OS_OK : OS_IOERR;
}

static int node_keys_move(const BTree *tree, uint8_t *page, uint32_t dst,
                          uint32_t src, uint32_t count) {
    int rc = rgdb_format_node_keys_move(page, tree->page_size, tree->max_keys,
                                        dst, src, count);
    return (rc == OS_OK) ? OS_OK : OS_IOERR;
}

static int node_values_move(const BTree *tree, uint8_t *page, uint32_t dst,
                            uint32_t src, uint32_t count) {
    int rc = rgdb_format_node_values_move(page, tree->page_size,
                                          tree->max_keys, dst, src, count);
    return (rc == OS_OK) ? OS_OK : OS_IOERR;
}

static int node_children_move(const BTree *tree, uint8_t *page, uint32_t dst,
                              uint32_t src, uint32_t count) {
    int rc = rgdb_format_node_children_move(page, tree->page_size,
                                            tree->max_keys, dst, src, count);
    return (rc == OS_OK) ? OS_OK : OS_IOERR;
}

static int node_copy_keys(const BTree *tree, uint8_t *dst_page,
                          uint32_t dst_idx, const uint8_t *src_page,
                          uint32_t src_idx, uint32_t count) {
    uint32_t i;
    for (i = 0; i < count; i++) {
        int64_t v;
        int rc = node_key_get(tree, src_page, src_idx + i, &v);
        if (rc != OS_OK) return rc;
        rc = node_key_set(tree, dst_page, dst_idx + i, v);
        if (rc != OS_OK) return rc;
    }
    return OS_OK;
}

static int node_copy_values(const BTree *tree, uint8_t *dst_page,
                            uint32_t dst_idx, const uint8_t *src_page,
                            uint32_t src_idx, uint32_t count) {
    uint32_t i;
    for (i = 0; i < count; i++) {
        uint64_t v;
        int rc = node_value_get(tree, src_page, src_idx + i, &v);
        if (rc != OS_OK) return rc;
        rc = node_value_set(tree, dst_page, dst_idx + i, v);
        if (rc != OS_OK) return rc;
    }
    return OS_OK;
}

static int node_copy_children(const BTree *tree, uint8_t *dst_page,
                              uint32_t dst_idx, const uint8_t *src_page,
                              uint32_t src_idx, uint32_t count) {
    uint32_t i;
    for (i = 0; i < count; i++) {
        uint64_t v;
        int rc = node_child_get(tree, src_page, src_idx + i, &v);
        if (rc != OS_OK) return rc;
        rc = node_child_set(tree, dst_page, dst_idx + i, v);
        if (rc != OS_OK) return rc;
    }
    return OS_OK;
}

static int min_leaf_keys(int max_keys) {
    int v = (max_keys + 1) / 2;
    return (v < 1) ? 1 : v;
}

static int min_internal_keys(int max_keys) {
    int v = ((max_keys + 2) / 2) - 1;
    return (v < 1) ? 1 : v;
}

static int load_node(BTree *tree, PagerTxn *txn, uint64_t page_id,
                     const uint8_t **out_page, RgdbNodeHeader *out_hdr) {
    const uint8_t *page;
    RgdbNodeHeader h;
    int rc;
    if (page_id < RGDB_FIRST_DATA_PAGE_ID) return OS_IOERR;
    rc = pager_txn_read_page(txn, page_id, &page);
    if (rc != OS_OK) return rc;
    rc = node_hdr_read(tree, page, page_id, &h);
    if (rc != OS_OK) return rc;
    if (out_page != NULL) *out_page = page;
    if (out_hdr != NULL) *out_hdr = h;
    return OS_OK;
}

static int modify_node(BTree *tree, PagerTxn *txn, uint64_t page_id,
                       uint8_t **out_page, RgdbNodeHeader *out_hdr) {
    uint8_t *page;
    RgdbNodeHeader h;
    int rc;
    if (page_id < RGDB_FIRST_DATA_PAGE_ID) return OS_IOERR;
    rc = pager_txn_modify_page(txn, page_id, &page);
    if (rc != OS_OK) return rc;
    rc = node_hdr_read(tree, page, page_id, &h);
    if (rc != OS_OK) return rc;
    if (out_page != NULL) *out_page = page;
    if (out_hdr != NULL) *out_hdr = h;
    return OS_OK;
}

static int read_node(const BTree *tree, uint64_t page_id, uint8_t *buf,
                     RgdbNodeHeader *out_hdr) {
    RgdbNodeHeader h;
    int rc;
    if (page_id < RGDB_FIRST_DATA_PAGE_ID) return OS_IOERR;
    rc = pager_read_page(tree->pager, page_id, buf);
    if (rc != OS_OK) return rc;
    rc = node_hdr_read(tree, buf, page_id, &h);
    if (rc != OS_OK) return rc;
    if (out_hdr != NULL) *out_hdr = h;
    return OS_OK;
}

static int create_node(BTree *tree, PagerTxn *txn, int is_leaf,
                       uint64_t *out_page_id, uint8_t **out_page) {
    uint64_t page_id;
    uint8_t *page;
    int rc = pager_txn_alloc_page(txn, &page_id, &page);
    if (rc != OS_OK) return rc;
    rc = rgdb_format_node_page_init(
        page, tree->page_size, page_id,
        is_leaf ? RGDB_NODE_TYPE_LEAF : RGDB_NODE_TYPE_INTERNAL, 0);
    if (rc != OS_OK) return OS_IOERR;
    *out_page_id = page_id;
    *out_page = page;
    return OS_OK;
}

static int node_search(const BTree *tree, const uint8_t *page,
                       const RgdbNodeHeader *h, int64_t key, int *out_pos) {
    int low = 0;
    int high = (int)h->nkeys;
    if (h->type == RGDB_NODE_TYPE_LEAF) {
        while (low < high) {
            int mid = low + (high - low) / 2;
            int64_t k = 0;
            int rc = node_key_get(tree, page, (uint32_t)mid, &k);
            if (rc != OS_OK) return rc;
            if (key <= k) high = mid;
            else low = mid + 1;
        }
    } else {
        while (low < high) {
            int mid = low + (high - low) / 2;
            int64_t k = 0;
            int rc = node_key_get(tree, page, (uint32_t)mid, &k);
            if (rc != OS_OK) return rc;
            if (key < k) high = mid;
            else low = mid + 1;
        }
    }
    *out_pos = low;
    return OS_OK;
}

static int insert_rec(BTree *tree, PagerTxn *txn, uint64_t page_id,
                      int64_t key, uint64_t value, SplitResult *out) {
    const uint8_t *rpage;
    RgdbNodeHeader rh;
    int pos;
    int rc;

    rc = load_node(tree, txn, page_id, &rpage, &rh);
    if (rc != OS_OK) return rc;
    rc = node_search(tree, rpage, &rh, key, &pos);
    if (rc != OS_OK) return rc;

    if (rh.type == RGDB_NODE_TYPE_LEAF) {
        uint8_t *page;
        RgdbNodeHeader h;
        int64_t existing = 0;
        if (pos < (int)rh.nkeys) {
            rc = node_key_get(tree, rpage, (uint32_t)pos, &existing);
            if (rc != OS_OK) return rc;
            if (key == existing) return OS_EXISTS;
        }
        rc = modify_node(tree, txn, page_id, &page, &h);
        if (rc != OS_OK) return rc;
        rc = node_keys_move(tree, page, (uint32_t)(pos + 1), (uint32_t)pos,
                            (uint32_t)((int)h.nkeys - pos));
        if (rc != OS_OK) return rc;
        rc = node_values_move(tree, page, (uint32_t)(pos + 1), (uint32_t)pos,
                              (uint32_t)((int)h.nkeys - pos));
        if (rc != OS_OK) return rc;
        rc = node_key_set(tree, page, (uint32_t)pos, key);
        if (rc != OS_OK) return rc;
        rc = node_value_set(tree, page, (uint32_t)pos, value);
        if (rc != OS_OK) return rc;
        h.nkeys = (uint16_t)(h.nkeys + 1);
        out->did_split = 0;
        if ((int)h.nkeys > tree->max_keys) {
            int total = (int)h.nkeys;
            int split_idx = (total + 1) / 2;
            int new_n = total - split_idx;
            uint64_t new_id;
            uint8_t *new_page;
            RgdbNodeHeader nh;
            int64_t first_key = 0;
            rc = create_node(tree, txn, 1, &new_id, &new_page);
            if (rc != OS_OK) return rc;
            rc = node_hdr_read(tree, new_page, new_id, &nh);
            if (rc != OS_OK) return rc;
            rc = node_copy_keys(tree, new_page, 0, page, (uint32_t)split_idx,
                                (uint32_t)new_n);
            if (rc != OS_OK) return rc;
            rc = node_copy_values(tree, new_page, 0, page,
                                  (uint32_t)split_idx, (uint32_t)new_n);
            if (rc != OS_OK) return rc;
            nh.nkeys = (uint16_t)new_n;
            nh.next_page = h.next_page;
            rc = node_hdr_write(tree, new_page, new_id, &nh);
            if (rc != OS_OK) return rc;
            h.next_page = new_id;
            h.nkeys = (uint16_t)split_idx;
            rc = node_hdr_write(tree, page, page_id, &h);
            if (rc != OS_OK) return rc;
            rc = node_key_get(tree, new_page, 0, &first_key);
            if (rc != OS_OK) return rc;
            out->did_split = 1;
            out->promoted_key = first_key;
            out->new_page = new_id;
        } else {
            rc = node_hdr_write(tree, page, page_id, &h);
            if (rc != OS_OK) return rc;
        }
        return OS_OK;
    } else {
        uint64_t child_id = 0;
        SplitResult child;
        uint8_t *page;
        RgdbNodeHeader h;
        rc = node_child_get(tree, rpage, (uint32_t)pos, &child_id);
        if (rc != OS_OK) return rc;
        if (child_id < RGDB_FIRST_DATA_PAGE_ID) return OS_IOERR;
        rc = insert_rec(tree, txn, child_id, key, value, &child);
        if (rc != OS_OK) return rc;
        if (!child.did_split) {
            out->did_split = 0;
            return OS_OK;
        }
        rc = modify_node(tree, txn, page_id, &page, &h);
        if (rc != OS_OK) return rc;
        rc = node_keys_move(tree, page, (uint32_t)(pos + 1), (uint32_t)pos,
                            (uint32_t)((int)h.nkeys - pos));
        if (rc != OS_OK) return rc;
        rc = node_children_move(tree, page, (uint32_t)(pos + 2),
                                (uint32_t)(pos + 1),
                                (uint32_t)((int)h.nkeys - pos));
        if (rc != OS_OK) return rc;
        rc = node_key_set(tree, page, (uint32_t)pos, child.promoted_key);
        if (rc != OS_OK) return rc;
        rc = node_child_set(tree, page, (uint32_t)(pos + 1), child.new_page);
        if (rc != OS_OK) return rc;
        h.nkeys = (uint16_t)(h.nkeys + 1);
        out->did_split = 0;
        if ((int)h.nkeys > tree->max_keys) {
            int total = (int)h.nkeys;
            int split_idx = total / 2;
            int new_n = total - split_idx - 1;
            uint64_t new_id;
            uint8_t *new_page;
            RgdbNodeHeader nh;
            int64_t promoted = 0;
            rc = create_node(tree, txn, 0, &new_id, &new_page);
            if (rc != OS_OK) return rc;
            rc = node_hdr_read(tree, new_page, new_id, &nh);
            if (rc != OS_OK) return rc;
            rc = node_key_get(tree, page, (uint32_t)split_idx, &promoted);
            if (rc != OS_OK) return rc;
            out->promoted_key = promoted;
            out->new_page = new_id;
            out->did_split = 1;
            rc = node_copy_keys(tree, new_page, 0, page,
                                (uint32_t)(split_idx + 1), (uint32_t)new_n);
            if (rc != OS_OK) return rc;
            rc = node_copy_children(tree, new_page, 0, page,
                                    (uint32_t)(split_idx + 1),
                                    (uint32_t)(new_n + 1));
            if (rc != OS_OK) return rc;
            nh.nkeys = (uint16_t)new_n;
            rc = node_hdr_write(tree, new_page, new_id, &nh);
            if (rc != OS_OK) return rc;
            h.nkeys = (uint16_t)split_idx;
            rc = node_hdr_write(tree, page, page_id, &h);
            if (rc != OS_OK) return rc;
        } else {
            rc = node_hdr_write(tree, page, page_id, &h);
            if (rc != OS_OK) return rc;
        }
        return OS_OK;
    }
}

/* ------------------------------------------------------------------------- */
/* Public create/open/close/API                                              */
/* ------------------------------------------------------------------------- */

int btree_create(const os_vfs *vfs, const char *db_path, const char *wal_path,
                 size_t page_size, size_t slot_count, BTree **out_tree) {
    Pager *pager = NULL;
    PagerTxn *txn = NULL;
    PagerMeta *meta;
    BTree *tree;
    uint64_t root_id = 0;
    uint8_t *root_page = NULL;
    int max_keys;
    int rc;

    if (out_tree != NULL) *out_tree = NULL;
    max_keys = rgdb_format_node_max_keys(page_size);
    if (max_keys < 3 || !rgdb_format_node_sizes_fit(page_size, max_keys)) {
        return OS_INVAL;
    }
    rc = pager_create(vfs, db_path, wal_path, page_size, slot_count, &pager);
    if (rc != OS_OK) return rc;
    rc = pager_txn_begin(pager, &txn);
    if (rc != OS_OK) {
        pager_close(pager);
        return rc;
    }
    meta = pager_txn_meta(txn);
    if (meta == NULL) {
        pager_txn_abort(txn);
        pager_close(pager);
        return OS_ERROR;
    }
    {
        BTree tmp;
        tmp.pager = pager;
        tmp.max_keys = max_keys;
        tmp.page_size = page_size;
        rc = create_node(&tmp, txn, 1, &root_id, &root_page);
    }
    (void)root_page;
    if (rc == OS_OK) {
        meta->max_keys = (uint64_t)max_keys;
        meta->root_page = root_id;
        meta->height = 1;
        meta->count = 0;
        rc = pager_txn_commit(txn);
    } else {
        pager_txn_abort(txn);
    }
    if (rc != OS_OK) {
        pager_close(pager);
        return rc;
    }
    tree = (BTree *)calloc(1, sizeof(*tree));
    if (tree == NULL) {
        pager_close(pager);
        return OS_NOMEM;
    }
    tree->pager = pager;
    tree->max_keys = max_keys;
    tree->page_size = page_size;
    *out_tree = tree;
    return OS_OK;
}

int btree_open(const os_vfs *vfs, const char *db_path, const char *wal_path,
               size_t page_size, size_t slot_count, BTree **out_tree) {
    Pager *pager = NULL;
    const PagerMeta *meta;
    BTree *tree;
    int rc;

    if (out_tree != NULL) *out_tree = NULL;
    rc = pager_open(vfs, db_path, wal_path, page_size, slot_count, &pager);
    if (rc != OS_OK) return rc;
    meta = pager_meta(pager);
    if (meta == NULL || meta->root_page == 0 || meta->max_keys < 3 ||
        meta->max_keys > (uint64_t)INT_MAX ||
        !rgdb_format_node_sizes_fit(page_size, (int)meta->max_keys)) {
        pager_close(pager);
        return OS_INVAL;
    }
    tree = (BTree *)calloc(1, sizeof(*tree));
    if (tree == NULL) {
        pager_close(pager);
        return OS_NOMEM;
    }
    tree->pager = pager;
    tree->max_keys = (int)meta->max_keys;
    tree->page_size = page_size;
    *out_tree = tree;
    return OS_OK;
}

int btree_close(BTree *tree) {
    int rc;
    if (tree == NULL) return OS_OK;
    rc = pager_close(tree->pager);
    if (rc != OS_OK) return rc;
    free(tree);
    return OS_OK;
}

int btree_checkpoint(BTree *tree) {
    if (tree == NULL) return OS_ERROR;
    return pager_checkpoint(tree->pager);
}

int btree_put(BTree *tree, int64_t key, uint64_t value) {
    PagerTxn *txn = NULL;
    PagerMeta *meta;
    SplitResult split;
    int rc;

    if (tree == NULL) return OS_ERROR;
    rc = pager_txn_begin(tree->pager, &txn);
    if (rc != OS_OK) return rc;
    meta = pager_txn_meta(txn);
    if (meta == NULL) {
        pager_txn_abort(txn);
        return OS_ERROR;
    }
    if (meta->root_page == 0) {
        pager_txn_abort(txn);
        return OS_IOERR;
    }
    rc = insert_rec(tree, txn, meta->root_page, key, value, &split);
    if (rc == OS_OK && split.did_split) {
        uint64_t new_root_id;
        uint8_t *new_root;
        RgdbNodeHeader h;
        uint64_t old_root = meta->root_page;
        rc = create_node(tree, txn, 0, &new_root_id, &new_root);
        if (rc == OS_OK) {
            rc = node_hdr_read(tree, new_root, new_root_id, &h);
        }
        if (rc == OS_OK) {
            rc = node_key_set(tree, new_root, 0, split.promoted_key);
        }
        if (rc == OS_OK) {
            rc = node_child_set(tree, new_root, 0, old_root);
        }
        if (rc == OS_OK) {
            rc = node_child_set(tree, new_root, 1, split.new_page);
        }
        if (rc == OS_OK) {
            h.nkeys = 1;
            rc = node_hdr_write(tree, new_root, new_root_id, &h);
        }
        if (rc == OS_OK) {
            meta->root_page = new_root_id;
            meta->height++;
        }
    }
    if (rc == OS_OK) {
        meta->count++;
        rc = pager_txn_commit(txn);
    } else {
        pager_txn_abort(txn);
    }
    return rc;
}

int btree_get(const BTree *tree, int64_t key, uint64_t *out_value) {
    uint8_t *buf;
    uint64_t page_id;
    const PagerMeta *meta;
    int rc;

    if (tree == NULL || out_value == NULL) return OS_ERROR;
    meta = pager_meta(tree->pager);
    if (meta == NULL) return WAL_ERR_FATAL;
    if (meta->count == 0) return OS_NOTFOUND;
    page_id = meta->root_page;
    buf = (uint8_t *)malloc(tree->page_size);
    if (buf == NULL) return OS_NOMEM;
    for (;;) {
        RgdbNodeHeader h;
        int pos;
        rc = read_node(tree, page_id, buf, &h);
        if (rc != OS_OK) {
            free(buf);
            return rc;
        }
        rc = node_search(tree, buf, &h, key, &pos);
        if (rc != OS_OK) {
            free(buf);
            return rc;
        }
        if (h.type == RGDB_NODE_TYPE_LEAF) {
            int64_t stored_key = 0;
            if (pos < (int)h.nkeys) {
                rc = node_key_get(tree, buf, (uint32_t)pos, &stored_key);
                if (rc != OS_OK) {
                    free(buf);
                    return rc;
                }
                if (key == stored_key) {
                    rc = node_value_get(tree, buf, (uint32_t)pos, out_value);
                    free(buf);
                    return rc;
                }
            }
            free(buf);
            return OS_NOTFOUND;
        }
        rc = node_child_get(tree, buf, (uint32_t)pos, &page_id);
        if (rc != OS_OK || page_id < RGDB_FIRST_DATA_PAGE_ID) {
            free(buf);
            return OS_IOERR;
        }
    }
}

static int remove_rebalance(BTree *tree, PagerTxn *txn,
                            uint64_t *node_stack, int *index_stack, int depth) {
    int d;
    for (d = depth - 1; d >= 0; d--) {
        uint64_t parent_id = node_stack[d];
        int child_idx = index_stack[d];
        const uint8_t *parent_r;
        RgdbNodeHeader ph;
        uint64_t child_id = 0;
        const uint8_t *child_r;
        RgdbNodeHeader ch;
        int child_min;

        if (load_node(tree, txn, parent_id, &parent_r, &ph) != OS_OK) {
            return OS_IOERR;
        }
        if (child_idx < 0 || child_idx > (int)ph.nkeys) return OS_IOERR;
        if (node_child_get(tree, parent_r, (uint32_t)child_idx, &child_id) !=
            OS_OK) {
            return OS_IOERR;
        }
        if (load_node(tree, txn, child_id, &child_r, &ch) != OS_OK) {
            return OS_IOERR;
        }
        child_min = (ch.type == RGDB_NODE_TYPE_LEAF)
                        ? min_leaf_keys(tree->max_keys)
                        : min_internal_keys(tree->max_keys);
        if ((int)ch.nkeys >= child_min) break;

        if (child_idx > 0) {
            uint64_t left_id = 0;
            const uint8_t *left_r;
            RgdbNodeHeader lh;
            int left_min;
            if (node_child_get(tree, parent_r, (uint32_t)(child_idx - 1),
                               &left_id) != OS_OK) {
                return OS_IOERR;
            }
            if (load_node(tree, txn, left_id, &left_r, &lh) != OS_OK) {
                return OS_IOERR;
            }
            left_min = (lh.type == RGDB_NODE_TYPE_LEAF)
                           ? min_leaf_keys(tree->max_keys)
                           : min_internal_keys(tree->max_keys);
            if ((int)lh.nkeys > left_min) {
                uint8_t *pp, *cp, *lp;
                RgdbNodeHeader pnh, cnh, lnh;
                if (modify_node(tree, txn, parent_id, &pp, &pnh) != OS_OK) {
                    return OS_IOERR;
                }
                if (modify_node(tree, txn, child_id, &cp, &cnh) != OS_OK) {
                    return OS_IOERR;
                }
                if (modify_node(tree, txn, left_id, &lp, &lnh) != OS_OK) {
                    return OS_IOERR;
                }
                if (cnh.type == RGDB_NODE_TYPE_LEAF) {
                    int64_t lk = 0;
                    uint64_t lv = 0;
                    int64_t first = 0;
                    if (node_keys_move(tree, cp, 1, 0, cnh.nkeys) != OS_OK) {
                        return OS_IOERR;
                    }
                    if (node_values_move(tree, cp, 1, 0, cnh.nkeys) != OS_OK) {
                        return OS_IOERR;
                    }
                    if (node_key_get(tree, lp, (uint32_t)(lnh.nkeys - 1),
                                     &lk) != OS_OK) {
                        return OS_IOERR;
                    }
                    if (node_value_get(tree, lp,
                                       (uint32_t)(lnh.nkeys - 1),
                                       &lv) != OS_OK) {
                        return OS_IOERR;
                    }
                    if (node_key_set(tree, cp, 0, lk) != OS_OK) {
                        return OS_IOERR;
                    }
                    if (node_value_set(tree, cp, 0, lv) != OS_OK) {
                        return OS_IOERR;
                    }
                    cnh.nkeys = (uint16_t)(cnh.nkeys + 1);
                    lnh.nkeys = (uint16_t)(lnh.nkeys - 1);
                    if (node_key_get(tree, cp, 0, &first) != OS_OK) {
                        return OS_IOERR;
                    }
                    if (node_key_set(tree, pp, (uint32_t)(child_idx - 1),
                                     first) != OS_OK) {
                        return OS_IOERR;
                    }
                    if (node_hdr_write(tree, cp, child_id, &cnh) != OS_OK) {
                        return OS_IOERR;
                    }
                    if (node_hdr_write(tree, lp, left_id, &lnh) != OS_OK) {
                        return OS_IOERR;
                    }
                    (void)pnh;
                } else {
                    int64_t sep = 0;
                    uint64_t lc = 0;
                    int64_t lk = 0;
                    if (node_keys_move(tree, cp, 1, 0, cnh.nkeys) != OS_OK) {
                        return OS_IOERR;
                    }
                    if (node_children_move(tree, cp, 1, 0,
                                           (uint32_t)(cnh.nkeys + 1)) !=
                        OS_OK) {
                        return OS_IOERR;
                    }
                    if (node_key_get(tree, pp, (uint32_t)(child_idx - 1),
                                     &sep) != OS_OK) {
                        return OS_IOERR;
                    }
                    if (node_child_get(tree, lp, lnh.nkeys, &lc) != OS_OK) {
                        return OS_IOERR;
                    }
                    if (node_key_get(tree, lp, (uint32_t)(lnh.nkeys - 1),
                                     &lk) != OS_OK) {
                        return OS_IOERR;
                    }
                    if (node_key_set(tree, cp, 0, sep) != OS_OK) {
                        return OS_IOERR;
                    }
                    if (node_child_set(tree, cp, 0, lc) != OS_OK) {
                        return OS_IOERR;
                    }
                    if (node_key_set(tree, pp, (uint32_t)(child_idx - 1),
                                     lk) != OS_OK) {
                        return OS_IOERR;
                    }
                    cnh.nkeys = (uint16_t)(cnh.nkeys + 1);
                    lnh.nkeys = (uint16_t)(lnh.nkeys - 1);
                    if (node_hdr_write(tree, cp, child_id, &cnh) != OS_OK) {
                        return OS_IOERR;
                    }
                    if (node_hdr_write(tree, lp, left_id, &lnh) != OS_OK) {
                        return OS_IOERR;
                    }
                    (void)pnh;
                }
                break;
            }
        }
        if (child_idx < (int)ph.nkeys) {
            uint64_t right_id = 0;
            const uint8_t *right_r;
            RgdbNodeHeader rh;
            int right_min;
            if (node_child_get(tree, parent_r, (uint32_t)(child_idx + 1),
                               &right_id) != OS_OK) {
                return OS_IOERR;
            }
            if (load_node(tree, txn, right_id, &right_r, &rh) != OS_OK) {
                return OS_IOERR;
            }
            right_min = (rh.type == RGDB_NODE_TYPE_LEAF)
                            ? min_leaf_keys(tree->max_keys)
                            : min_internal_keys(tree->max_keys);
            if ((int)rh.nkeys > right_min) {
                uint8_t *pp, *cp, *rp;
                RgdbNodeHeader pnh, cnh, rnh;
                if (modify_node(tree, txn, parent_id, &pp, &pnh) != OS_OK) {
                    return OS_IOERR;
                }
                if (modify_node(tree, txn, child_id, &cp, &cnh) != OS_OK) {
                    return OS_IOERR;
                }
                if (modify_node(tree, txn, right_id, &rp, &rnh) != OS_OK) {
                    return OS_IOERR;
                }
                if (cnh.type == RGDB_NODE_TYPE_LEAF) {
                    int64_t rk0 = 0;
                    uint64_t rv0 = 0;
                    if (node_key_get(tree, rp, 0, &rk0) != OS_OK) {
                        return OS_IOERR;
                    }
                    if (node_value_get(tree, rp, 0, &rv0) != OS_OK) {
                        return OS_IOERR;
                    }
                    if (node_key_set(tree, cp, cnh.nkeys, rk0) != OS_OK) {
                        return OS_IOERR;
                    }
                    if (node_value_set(tree, cp, cnh.nkeys, rv0) != OS_OK) {
                        return OS_IOERR;
                    }
                    cnh.nkeys = (uint16_t)(cnh.nkeys + 1);
                    rnh.nkeys = (uint16_t)(rnh.nkeys - 1);
                    if (node_keys_move(tree, rp, 0, 1, rnh.nkeys) != OS_OK) {
                        return OS_IOERR;
                    }
                    if (node_values_move(tree, rp, 0, 1, rnh.nkeys) != OS_OK) {
                        return OS_IOERR;
                    }
                    if (node_key_get(tree, rp, 0, &rk0) != OS_OK) {
                        return OS_IOERR;
                    }
                    if (node_key_set(tree, pp, (uint32_t)child_idx, rk0) !=
                        OS_OK) {
                        return OS_IOERR;
                    }
                    if (node_hdr_write(tree, cp, child_id, &cnh) != OS_OK) {
                        return OS_IOERR;
                    }
                    if (node_hdr_write(tree, rp, right_id, &rnh) != OS_OK) {
                        return OS_IOERR;
                    }
                    (void)pnh;
                } else {
                    int64_t pk = 0;
                    int64_t rk0 = 0;
                    uint64_t rc0 = 0;
                    if (node_key_get(tree, pp, (uint32_t)child_idx, &pk) !=
                        OS_OK) {
                        return OS_IOERR;
                    }
                    if (node_child_get(tree, rp, 0, &rc0) != OS_OK) {
                        return OS_IOERR;
                    }
                    if (node_key_set(tree, cp, cnh.nkeys, pk) != OS_OK) {
                        return OS_IOERR;
                    }
                    if (node_child_set(tree, cp, (uint32_t)(cnh.nkeys + 1),
                                       rc0) != OS_OK) {
                        return OS_IOERR;
                    }
                    cnh.nkeys = (uint16_t)(cnh.nkeys + 1);
                    if (node_key_get(tree, rp, 0, &rk0) != OS_OK) {
                        return OS_IOERR;
                    }
                    if (node_key_set(tree, pp, (uint32_t)child_idx, rk0) !=
                        OS_OK) {
                        return OS_IOERR;
                    }
                    rnh.nkeys = (uint16_t)(rnh.nkeys - 1);
                    if (node_keys_move(tree, rp, 0, 1, rnh.nkeys) != OS_OK) {
                        return OS_IOERR;
                    }
                    if (node_children_move(tree, rp, 0, 1,
                                           (uint32_t)(rnh.nkeys + 1)) !=
                        OS_OK) {
                        return OS_IOERR;
                    }
                    if (node_hdr_write(tree, cp, child_id, &cnh) != OS_OK) {
                        return OS_IOERR;
                    }
                    if (node_hdr_write(tree, rp, right_id, &rnh) != OS_OK) {
                        return OS_IOERR;
                    }
                    (void)pnh;
                }
                break;
            }
        }

        /* Merge. */
        if (child_idx > 0) {
            uint64_t left_id = 0;
            const uint8_t *left_r;
            RgdbNodeHeader lh;
            uint8_t *pp, *lp;
            RgdbNodeHeader pnh, lnh;
            if (node_child_get(tree, parent_r, (uint32_t)(child_idx - 1),
                               &left_id) != OS_OK) {
                return OS_IOERR;
            }
            if (load_node(tree, txn, left_id, &left_r, &lh) != OS_OK) {
                return OS_IOERR;
            }
            if (modify_node(tree, txn, parent_id, &pp, &pnh) != OS_OK) {
                return OS_IOERR;
            }
            if (modify_node(tree, txn, left_id, &lp, &lnh) != OS_OK) {
                return OS_IOERR;
            }
            if (ch.type == RGDB_NODE_TYPE_LEAF) {
                if (node_copy_keys(tree, lp, lnh.nkeys, child_r, 0,
                                   ch.nkeys) != OS_OK) {
                    return OS_IOERR;
                }
                if (node_copy_values(tree, lp, lnh.nkeys, child_r, 0,
                                     ch.nkeys) != OS_OK) {
                    return OS_IOERR;
                }
                lnh.nkeys = (uint16_t)(lnh.nkeys + ch.nkeys);
                lnh.next_page = ch.next_page;
            } else {
                int64_t sep = 0;
                if (node_key_get(tree, parent_r,
                                 (uint32_t)(child_idx - 1), &sep) != OS_OK) {
                    return OS_IOERR;
                }
                if (node_key_set(tree, lp, lnh.nkeys, sep) != OS_OK) {
                    return OS_IOERR;
                }
                if (node_copy_keys(tree, lp, (uint32_t)(lnh.nkeys + 1),
                                   child_r, 0, ch.nkeys) != OS_OK) {
                    return OS_IOERR;
                }
                if (node_copy_children(tree, lp, (uint32_t)(lnh.nkeys + 1),
                                       child_r, 0,
                                       (uint32_t)(ch.nkeys + 1)) != OS_OK) {
                    return OS_IOERR;
                }
                lnh.nkeys = (uint16_t)(lnh.nkeys + 1 + ch.nkeys);
            }
            if (node_hdr_write(tree, lp, left_id, &lnh) != OS_OK) {
                return OS_IOERR;
            }
            {
                uint32_t cnt = (uint32_t)((int)pnh.nkeys - child_idx);
                if (node_keys_move(tree, pp, (uint32_t)(child_idx - 1),
                                   (uint32_t)child_idx, cnt) != OS_OK) {
                    return OS_IOERR;
                }
                if (node_children_move(tree, pp, (uint32_t)child_idx,
                                       (uint32_t)(child_idx + 1),
                                       cnt) != OS_OK) {
                    return OS_IOERR;
                }
                pnh.nkeys = (uint16_t)(pnh.nkeys - 1);
                if (node_hdr_write(tree, pp, parent_id, &pnh) != OS_OK) {
                    return OS_IOERR;
                }
            }
            if (pager_txn_free_page(txn, child_id) != OS_OK) return OS_IOERR;
        } else {
            uint64_t right_id = 0;
            const uint8_t *right_r;
            RgdbNodeHeader rh;
            uint8_t *pp, *cp;
            RgdbNodeHeader pnh, cnh;
            if (node_child_get(tree, parent_r, (uint32_t)(child_idx + 1),
                               &right_id) != OS_OK) {
                return OS_IOERR;
            }
            if (load_node(tree, txn, right_id, &right_r, &rh) != OS_OK) {
                return OS_IOERR;
            }
            if (modify_node(tree, txn, parent_id, &pp, &pnh) != OS_OK) {
                return OS_IOERR;
            }
            if (modify_node(tree, txn, child_id, &cp, &cnh) != OS_OK) {
                return OS_IOERR;
            }
            if (cnh.type == RGDB_NODE_TYPE_LEAF) {
                if (node_copy_keys(tree, cp, cnh.nkeys, right_r, 0,
                                   rh.nkeys) != OS_OK) {
                    return OS_IOERR;
                }
                if (node_copy_values(tree, cp, cnh.nkeys, right_r, 0,
                                     rh.nkeys) != OS_OK) {
                    return OS_IOERR;
                }
                cnh.nkeys = (uint16_t)(cnh.nkeys + rh.nkeys);
                cnh.next_page = rh.next_page;
            } else {
                int64_t sep = 0;
                if (node_key_get(tree, parent_r, (uint32_t)child_idx, &sep) !=
                    OS_OK) {
                    return OS_IOERR;
                }
                if (node_key_set(tree, cp, cnh.nkeys, sep) != OS_OK) {
                    return OS_IOERR;
                }
                if (node_copy_keys(tree, cp, (uint32_t)(cnh.nkeys + 1),
                                   right_r, 0, rh.nkeys) != OS_OK) {
                    return OS_IOERR;
                }
                if (node_copy_children(tree, cp, (uint32_t)(cnh.nkeys + 1),
                                       right_r, 0,
                                       (uint32_t)(rh.nkeys + 1)) != OS_OK) {
                    return OS_IOERR;
                }
                cnh.nkeys = (uint16_t)(cnh.nkeys + 1 + rh.nkeys);
            }
            if (node_hdr_write(tree, cp, child_id, &cnh) != OS_OK) {
                return OS_IOERR;
            }
            {
                uint32_t cnt = (uint32_t)((int)pnh.nkeys - child_idx - 1);
                if (node_keys_move(tree, pp, (uint32_t)child_idx,
                                   (uint32_t)(child_idx + 1), cnt) != OS_OK) {
                    return OS_IOERR;
                }
                if (node_children_move(tree, pp, (uint32_t)(child_idx + 1),
                                       (uint32_t)(child_idx + 2),
                                       cnt) != OS_OK) {
                    return OS_IOERR;
                }
                pnh.nkeys = (uint16_t)(pnh.nkeys - 1);
                if (node_hdr_write(tree, pp, parent_id, &pnh) != OS_OK) {
                    return OS_IOERR;
                }
            }
            if (pager_txn_free_page(txn, right_id) != OS_OK) return OS_IOERR;
        }
    }
    return OS_OK;
}

int btree_remove(BTree *tree, int64_t key) {
    PagerTxn *txn = NULL;
    PagerMeta *meta;
    uint64_t node_stack[BTREE_MAX_DEPTH];
    int index_stack[BTREE_MAX_DEPTH];
    int depth = 0;
    uint64_t page_id;
    int rc;

    if (tree == NULL) return OS_ERROR;
    rc = pager_txn_begin(tree->pager, &txn);
    if (rc != OS_OK) return rc;
    meta = pager_txn_meta(txn);
    if (meta == NULL) {
        pager_txn_abort(txn);
        return OS_ERROR;
    }
    if (meta->count == 0 || meta->root_page == 0) {
        pager_txn_abort(txn);
        return OS_NOTFOUND;
    }
    page_id = meta->root_page;
    for (;;) {
        const uint8_t *rpage;
        RgdbNodeHeader h;
        int pos;
        rc = load_node(tree, txn, page_id, &rpage, &h);
        if (rc != OS_OK) goto out_abort;
        rc = node_search(tree, rpage, &h, key, &pos);
        if (rc != OS_OK) goto out_abort;
        if (h.type == RGDB_NODE_TYPE_LEAF) {
            int64_t deleted_key = 0;
            int64_t found_key = 0;
            uint8_t *wpage;
            RgdbNodeHeader wh;
            if (pos >= (int)h.nkeys) {
                rc = OS_NOTFOUND;
                goto out_abort;
            }
            rc = node_key_get(tree, rpage, (uint32_t)pos, &found_key);
            if (rc != OS_OK) goto out_abort;
            if (found_key != key) {
                rc = OS_NOTFOUND;
                goto out_abort;
            }
            deleted_key = found_key;
            rc = modify_node(tree, txn, page_id, &wpage, &wh);
            if (rc != OS_OK) goto out_abort;
            {
                uint32_t cnt = (uint32_t)((int)wh.nkeys - pos - 1);
                rc = node_keys_move(tree, wpage, (uint32_t)pos,
                                    (uint32_t)(pos + 1), cnt);
                if (rc != OS_OK) goto out_abort;
                rc = node_values_move(tree, wpage, (uint32_t)pos,
                                      (uint32_t)(pos + 1), cnt);
                if (rc != OS_OK) goto out_abort;
            }
            wh.nkeys = (uint16_t)(wh.nkeys - 1);
            rc = node_hdr_write(tree, wpage, page_id, &wh);
            if (rc != OS_OK) goto out_abort;
            if (pos == 0 && depth > 0 && wh.nkeys > 0) {
                int d;
                int64_t first_new = 0;
                rc = node_key_get(tree, wpage, 0, &first_new);
                if (rc != OS_OK) goto out_abort;
                for (d = depth - 1; d >= 0; d--) {
                    int parent_idx = index_stack[d];
                    if (parent_idx > 0) {
                        const uint8_t *parent_r;
                        RgdbNodeHeader ph;
                        int sep = parent_idx - 1;
                        int64_t pkey = 0;
                        rc = load_node(tree, txn, node_stack[d], &parent_r,
                                       &ph);
                        if (rc != OS_OK) goto out_abort;
                        if (sep < (int)ph.nkeys) {
                            rc = node_key_get(tree, parent_r,
                                              (uint32_t)sep, &pkey);
                            if (rc != OS_OK) goto out_abort;
                            if (pkey == deleted_key) {
                                uint8_t *parent_w;
                                RgdbNodeHeader pwh;
                                rc = modify_node(tree, txn, node_stack[d],
                                                 &parent_w, &pwh);
                                if (rc != OS_OK) goto out_abort;
                                rc = node_key_set(tree, parent_w,
                                                  (uint32_t)sep, first_new);
                                if (rc != OS_OK) goto out_abort;
                                break;
                            }
                        }
                    }
                }
            }
            if (depth > 0 &&
                (int)wh.nkeys < min_leaf_keys(tree->max_keys)) {
                rc = remove_rebalance(tree, txn, node_stack, index_stack,
                                      depth);
                if (rc != OS_OK) goto out_abort;
            }
            meta->count--;
            for (;;) {
                uint64_t root_id = meta->root_page;
                const uint8_t *root_r;
                RgdbNodeHeader root_h;
                rc = load_node(tree, txn, root_id, &root_r, &root_h);
                if (rc != OS_OK) goto out_abort;
                if (root_h.type == RGDB_NODE_TYPE_LEAF ||
                    root_h.nkeys != 0) {
                    break;
                }
                {
                    uint64_t new_root = 0;
                    rc = node_child_get(tree, root_r, 0, &new_root);
                    if (rc != OS_OK) goto out_abort;
                    rc = pager_txn_free_page(txn, root_id);
                    if (rc != OS_OK) goto out_abort;
                    meta->root_page = new_root;
                    meta->height--;
                }
            }
            rc = pager_txn_commit(txn);
            return rc;
        } else {
            uint64_t child = 0;
            if (depth >= BTREE_MAX_DEPTH) {
                rc = OS_ERROR;
                goto out_abort;
            }
            node_stack[depth] = page_id;
            index_stack[depth] = pos;
            depth++;
            rc = node_child_get(tree, rpage, (uint32_t)pos, &child);
            if (rc != OS_OK || child < RGDB_FIRST_DATA_PAGE_ID) {
                rc = OS_IOERR;
                goto out_abort;
            }
            page_id = child;
        }
    }

out_abort:
    pager_txn_abort(txn);
    return rc;
}

static int find_start_leaf(const BTree *tree, int64_t key, uint8_t *buf,
                           uint64_t *out_page) {
    const PagerMeta *meta = pager_meta(tree->pager);
    uint64_t page_id;
    if (meta == NULL) return WAL_ERR_FATAL;
    page_id = meta->root_page;
    for (;;) {
        RgdbNodeHeader h;
        int pos;
        int rc = read_node(tree, page_id, buf, &h);
        if (rc != OS_OK) return rc;
        rc = node_search(tree, buf, &h, key, &pos);
        if (rc != OS_OK) return rc;
        if (h.type == RGDB_NODE_TYPE_LEAF) {
            *out_page = page_id;
            return OS_OK;
        }
        rc = node_child_get(tree, buf, (uint32_t)pos, &page_id);
        if (rc != OS_OK || page_id < RGDB_FIRST_DATA_PAGE_ID) return OS_IOERR;
    }
}

int btree_get_range(const BTree *tree, int64_t start, int64_t end,
                    uint64_t **out_values, int *n_results) {
    uint8_t *buf;
    uint64_t page_id;
    int count = 0;
    int rc;
    int idx;

    if (tree == NULL || out_values == NULL || n_results == NULL) {
        return OS_ERROR;
    }
    *out_values = NULL;
    *n_results = 0;
    if (start > end) return OS_INVAL;
    {
        const PagerMeta *meta = pager_meta(tree->pager);
        if (meta == NULL) return WAL_ERR_FATAL;
        if (meta->count == 0) return OS_OK;
    }

    buf = (uint8_t *)malloc(tree->page_size);
    if (buf == NULL) return OS_NOMEM;
    rc = find_start_leaf(tree, start, buf, &page_id);
    if (rc != OS_OK) {
        free(buf);
        return rc;
    }

    for (;;) {
        RgdbNodeHeader h;
        uint32_t i;
        rc = read_node(tree, page_id, buf, &h);
        if (rc != OS_OK) {
            free(buf);
            return rc;
        }
        for (i = 0; i < (uint32_t)h.nkeys; i++) {
            int64_t k = 0;
            rc = node_key_get(tree, buf, i, &k);
            if (rc != OS_OK) {
                free(buf);
                return rc;
            }
            if (k < start) continue;
            if (k > end) break;
            count++;
        }
        if (h.nkeys > 0) {
            int64_t last_key = 0;
            rc = node_key_get(tree, buf, (uint32_t)h.nkeys - 1, &last_key);
            if (rc != OS_OK) {
                free(buf);
                return rc;
            }
            if (last_key >= end) break;
        }
        page_id = h.next_page;
        if (page_id == 0) break;
        if (page_id < RGDB_FIRST_DATA_PAGE_ID) {
            free(buf);
            return OS_IOERR;
        }
    }

    if (count == 0) {
        free(buf);
        return OS_OK;
    }
    *out_values = (uint64_t *)malloc((size_t)count * sizeof(uint64_t));
    if (*out_values == NULL) {
        free(buf);
        return OS_NOMEM;
    }
    rc = find_start_leaf(tree, start, buf, &page_id);
    if (rc != OS_OK) {
        free(*out_values);
        *out_values = NULL;
        free(buf);
        return rc;
    }
    idx = 0;
    for (;;) {
        RgdbNodeHeader h;
        uint32_t i;
        rc = read_node(tree, page_id, buf, &h);
        if (rc != OS_OK) {
            free(*out_values);
            *out_values = NULL;
            free(buf);
            return rc;
        }
        for (i = 0; i < (uint32_t)h.nkeys && idx < count; i++) {
            int64_t k = 0;
            uint64_t v = 0;
            rc = node_key_get(tree, buf, i, &k);
            if (rc != OS_OK) {
                free(*out_values);
                *out_values = NULL;
                free(buf);
                return rc;
            }
            if (k < start) continue;
            if (k > end) break;
            rc = node_value_get(tree, buf, i, &v);
            if (rc != OS_OK) {
                free(*out_values);
                *out_values = NULL;
                free(buf);
                return rc;
            }
            (*out_values)[idx++] = v;
        }
        if (idx >= count) break;
        page_id = h.next_page;
        if (page_id == 0) break;
        if (page_id < RGDB_FIRST_DATA_PAGE_ID) {
            free(*out_values);
            *out_values = NULL;
            free(buf);
            return OS_IOERR;
        }
    }
    free(buf);
    *n_results = idx;
    return OS_OK;
}

void btree_free_range(uint64_t *results) {
    free(results);
}

int btree_count(const BTree *tree) {
    const PagerMeta *meta;
    if (tree == NULL) return 0;
    meta = pager_meta(tree->pager);
    return (meta != NULL) ? (int)meta->count : 0;
}

int btree_height(const BTree *tree) {
    const PagerMeta *meta;
    if (tree == NULL) return 0;
    meta = pager_meta(tree->pager);
    return (meta != NULL) ? (int)meta->height : 0;
}

typedef struct InvariantCheck {
    const BTree *tree;
    size_t page_size;
    uint8_t *buf;
    int leaf_depth;
    int prev_leaf;
    int total_keys;
} InvariantCheck;

static int check_node_invariants(InvariantCheck *ic, uint64_t page_id,
                                 int depth, bool is_root) {
    const BTree *tree = ic->tree;
    RgdbNodeHeader h;
    int rc = read_node(tree, page_id, ic->buf, &h);
    if (rc != OS_OK) return rc;
    {
        uint32_t i;
        for (i = 1; i < (uint32_t)h.nkeys; i++) {
            int64_t prev = 0;
            int64_t cur = 0;
            rc = node_key_get(tree, ic->buf, i - 1, &prev);
            if (rc != OS_OK) return rc;
            rc = node_key_get(tree, ic->buf, i, &cur);
            if (rc != OS_OK) return rc;
            if (prev >= cur) return OS_ERROR;
        }
    }
    if (h.type == RGDB_NODE_TYPE_LEAF) {
        if (ic->leaf_depth == -1) ic->leaf_depth = depth;
        else if (ic->leaf_depth != depth) return OS_ERROR;
        if (!is_root && (int)h.nkeys < min_leaf_keys(tree->max_keys)) {
            return OS_ERROR;
        }
        ic->total_keys += (int)h.nkeys;
        ic->prev_leaf = 1;
        return OS_OK;
    } else {
        int n = (int)h.nkeys;
        uint64_t child_ids[4096];
        int i;
        if (!is_root && n < min_internal_keys(tree->max_keys)) {
            return OS_ERROR;
        }
        if (n + 1 > 4096) return OS_ERROR;
        for (i = 0; i <= n; i++) {
            uint64_t cid = 0;
            rc = node_child_get(tree, ic->buf, (uint32_t)i, &cid);
            if (rc != OS_OK || cid < RGDB_FIRST_DATA_PAGE_ID) {
                return OS_ERROR;
            }
            child_ids[i] = cid;
        }
        for (i = 0; i <= n; i++) {
            rc = check_node_invariants(ic, child_ids[i], depth + 1, false);
            if (rc != OS_OK) return rc;
        }
        return OS_OK;
    }
}

static int check_leaf_chain(const BTree *tree, uint8_t *buf) {
    const PagerMeta *meta = pager_meta(tree->pager);
    uint64_t page_id;
    int64_t prev_key = 0;
    bool have_prev = false;
    int count = 0;

    if (meta == NULL) return OS_ERROR;
    page_id = meta->root_page;
    for (;;) {
        RgdbNodeHeader h;
        int rc;
        for (;;) {
            rc = read_node(tree, page_id, buf, &h);
            if (rc != OS_OK) return rc;
            if (h.type == RGDB_NODE_TYPE_LEAF) break;
            rc = node_child_get(tree, buf, 0, &page_id);
            if (rc != OS_OK || page_id < RGDB_FIRST_DATA_PAGE_ID) {
                return OS_IOERR;
            }
        }
        while (page_id != 0) {
            uint32_t i;
            rc = read_node(tree, page_id, buf, &h);
            if (rc != OS_OK) return rc;
            for (i = 0; i < (uint32_t)h.nkeys; i++) {
                int64_t k = 0;
                rc = node_key_get(tree, buf, i, &k);
                if (rc != OS_OK) return rc;
                if (have_prev && k <= prev_key) return OS_ERROR;
                prev_key = k;
                have_prev = true;
                count++;
            }
            page_id = h.next_page;
            if (page_id != 0 && page_id < RGDB_FIRST_DATA_PAGE_ID) {
                return OS_IOERR;
            }
        }
        break;
    }
    return (count == (int)meta->count) ? OS_OK : OS_ERROR;
}

bool btree_check_invariants(const BTree *tree) {
    InvariantCheck ic;
    const PagerMeta *meta;
    int rc;
    uint8_t *buf;
    if (tree == NULL) return false;
    meta = pager_meta(tree->pager);
    if (meta == NULL) return false;
    buf = (uint8_t *)malloc(tree->page_size);
    if (buf == NULL) return false;
    ic.tree = tree;
    ic.page_size = tree->page_size;
    ic.buf = buf;
    ic.leaf_depth = -1;
    ic.prev_leaf = 0;
    ic.total_keys = 0;
    rc = check_node_invariants(&ic, meta->root_page, 0, true);
    if (rc == OS_OK && ic.total_keys != (int)meta->count) {
        rc = OS_ERROR;
    }
    if (rc == OS_OK) rc = check_leaf_chain(tree, buf);
    free(buf);
    return rc == OS_OK;
}
