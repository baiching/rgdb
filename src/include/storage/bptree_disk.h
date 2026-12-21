#ifndef RGDB_BPTREE_DISK_H
#define RGDB_BPTREE_DISK_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "os/os.h"

typedef struct BTree BTree;

int btree_create(const os_vfs *vfs, const char *db_path, const char *wal_path,
                 size_t page_size, size_t slot_count, BTree **out_tree);
int btree_open(const os_vfs *vfs, const char *db_path, const char *wal_path,
               size_t page_size, size_t slot_count, BTree **out_tree);
int btree_close(BTree *tree);
int btree_checkpoint(BTree *tree);

int btree_put(BTree *tree, int64_t key, uint64_t value);
int btree_get(const BTree *tree, int64_t key, uint64_t *out_value);
int btree_remove(BTree *tree, int64_t key);
int btree_get_range(const BTree *tree, int64_t start, int64_t end,
                    uint64_t **out_values, int *n_results);
void btree_free_range(uint64_t *results);

int btree_count(const BTree *tree);
int btree_height(const BTree *tree);
bool btree_check_invariants(const BTree *tree);

#endif
