#include "ref_model.h"

#include <stdlib.h>
#include <string.h>

void ref_model_init(RefModel *model) {
    if (model != NULL) memset(model, 0, sizeof(*model));
}

void ref_model_destroy(RefModel *model) {
    if (model == NULL) return;
    free(model->entries);
    memset(model, 0, sizeof(*model));
}

void ref_model_clear(RefModel *model) {
    if (model != NULL) model->count = 0;
}

static int reserve(RefModel *m, size_t need) {
    RefModelEntry *ne;
    size_t nc;
    if (need <= m->cap) return OS_OK;
    nc = (m->cap == 0) ? 16 : m->cap;
    while (nc < need) {
        if (nc > SIZE_MAX / 2) return OS_NOMEM;
        nc *= 2;
    }
    ne = (RefModelEntry *)realloc(m->entries, nc * sizeof(RefModelEntry));
    if (ne == NULL) return OS_NOMEM;
    m->entries = ne;
    m->cap = nc;
    return OS_OK;
}

/* Returns index of key, or insertion slot with *found = 0. */
static size_t search(const RefModel *m, int64_t key, int *found) {
    size_t lo = 0;
    size_t hi = m->count;
    *found = 0;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (m->entries[mid].key == key) {
            *found = 1;
            return mid;
        }
        if (m->entries[mid].key < key) lo = mid + 1;
        else hi = mid;
    }
    return lo;
}

int ref_model_put(RefModel *model, int64_t key, uint64_t value) {
    size_t idx;
    int found;
    if (model == NULL) return OS_INVAL;
    idx = search(model, key, &found);
    if (found) {
        model->entries[idx].value = value;
        return OS_OK;
    }
    if (reserve(model, model->count + 1) != OS_OK) return OS_NOMEM;
    if (idx < model->count) {
        memmove(&model->entries[idx + 1], &model->entries[idx],
                (model->count - idx) * sizeof(RefModelEntry));
    }
    model->entries[idx].key = key;
    model->entries[idx].value = value;
    model->count++;
    return OS_OK;
}

int ref_model_remove(RefModel *model, int64_t key) {
    size_t idx;
    int found;
    if (model == NULL) return OS_INVAL;
    idx = search(model, key, &found);
    if (!found) return OS_NOTFOUND;
    if (idx + 1 < model->count) {
        memmove(&model->entries[idx], &model->entries[idx + 1],
                (model->count - idx - 1) * sizeof(RefModelEntry));
    }
    model->count--;
    return OS_OK;
}

int ref_model_get(const RefModel *model, int64_t key, uint64_t *out_value) {
    size_t idx;
    int found;
    if (model == NULL || out_value == NULL) return OS_INVAL;
    idx = search(model, key, &found);
    if (!found) return OS_NOTFOUND;
    *out_value = model->entries[idx].value;
    return OS_OK;
}

int ref_model_at(const RefModel *model, size_t index, int64_t *out_key,
                 uint64_t *out_value) {
    if (model == NULL || index >= model->count) return OS_INVAL;
    if (out_key != NULL) *out_key = model->entries[index].key;
    if (out_value != NULL) *out_value = model->entries[index].value;
    return OS_OK;
}

size_t ref_model_size(const RefModel *model) {
    return (model != NULL) ? model->count : 0;
}

int ref_model_clone(const RefModel *src, RefModel *dst) {
    if (src == NULL || dst == NULL) return OS_INVAL;
    ref_model_init(dst);
    if (src->count == 0) return OS_OK;
    if (reserve(dst, src->count) != OS_OK) return OS_NOMEM;
    memcpy(dst->entries, src->entries, src->count * sizeof(RefModelEntry));
    dst->count = src->count;
    return OS_OK;
}

int ref_model_equal(const RefModel *a, const RefModel *b) {
    size_t i;
    if (a == NULL || b == NULL) return 0;
    if (a->count != b->count) return 0;
    for (i = 0; i < a->count; i++) {
        if (a->entries[i].key != b->entries[i].key ||
            a->entries[i].value != b->entries[i].value) {
            return 0;
        }
    }
    return 1;
}
