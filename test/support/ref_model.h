/*
 * ref_model.h - ordered reference map for crash/recovery comparisons.
 * Keys are int64_t in ascending order; values are uint64_t. Operations mirror
 * a key/value store (put replaces an existing key, remove fails if missing).
 */
#ifndef RGDB_TEST_REF_MODEL_H
#define RGDB_TEST_REF_MODEL_H

#include <stddef.h>
#include <stdint.h>

#include "os/os.h"

typedef struct RefModelEntry {
    int64_t key;
    uint64_t value;
} RefModelEntry;

typedef struct RefModel {
    RefModelEntry *entries;
    size_t count;
    size_t cap;
} RefModel;

void ref_model_init(RefModel *model);
void ref_model_destroy(RefModel *model);
void ref_model_clear(RefModel *model);
int ref_model_put(RefModel *model, int64_t key, uint64_t value);
int ref_model_remove(RefModel *model, int64_t key);
int ref_model_get(const RefModel *model, int64_t key, uint64_t *out_value);
int ref_model_at(const RefModel *model, size_t index, int64_t *out_key,
                 uint64_t *out_value);
size_t ref_model_size(const RefModel *model);
int ref_model_clone(const RefModel *src, RefModel *dst);
int ref_model_equal(const RefModel *a, const RefModel *b);

#endif
