#include "fault_vfs.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---------------------------------------------------------------------- */
/* Path normalisation                                                      */
/* ---------------------------------------------------------------------- */

int fault_vfs_norm_path(const char *path, char *out, size_t out_size) {
    size_t i;
    size_t o = 0;
    if (path == NULL || out == NULL || out_size == 0) return OS_INVAL;
    /* Collapse leading "./" segments so "." + separator + name matches name. */
    while (path[0] == '.' &&
           (path[1] == '/' || path[1] == '\\')) {
        path += 2;
    }
    if (path[0] == '\0') {
        if (out_size < 2) return OS_INVAL;
        out[0] = '.';
        out[1] = '\0';
        return OS_OK;
    }
    for (i = 0; path[i] != '\0'; i++) {
        char c = path[i];
        if (c == '\\') c = '/';
        if (o + 1 >= out_size) return OS_INVAL;
        out[o++] = c;
    }
    out[o] = '\0';
    return OS_OK;
}

static int make_norm(const char *path, char *out, size_t n) {
    return fault_vfs_norm_path(path, out, n);
}

/* ---------------------------------------------------------------------- */
/* Backing store                                                           */
/* ---------------------------------------------------------------------- */

void fault_store_init(FaultStore *store) {
    if (store != NULL) memset(store, 0, sizeof(*store));
}

void fault_store_destroy(FaultStore *store) {
    size_t i;
    if (store == NULL) return;
    for (i = 0; i < store->count; i++) free(store->files[i].data);
    free(store->files);
    memset(store, 0, sizeof(*store));
}

static FaultStoreFile *store_find(const FaultStore *store, const char *norm) {
    size_t i;
    if (store == NULL) return NULL;
    for (i = 0; i < store->count; i++) {
        if (strcmp(store->files[i].path, norm) == 0) return &store->files[i];
    }
    return NULL;
}

static int store_reserve(FaultStore *store, size_t need) {
    FaultStoreFile *nf;
    size_t new_cap;
    if (need <= store->cap) return OS_OK;
    new_cap = (store->cap == 0) ? 8 : store->cap;
    while (new_cap < need) {
        if (new_cap > SIZE_MAX / 2) return OS_NOMEM;
        new_cap *= 2;
    }
    nf = (FaultStoreFile *)realloc(store->files,
                                   new_cap * sizeof(FaultStoreFile));
    if (nf == NULL) return OS_NOMEM;
    memset(nf + store->cap, 0, (new_cap - store->cap) * sizeof(FaultStoreFile));
    store->files = nf;
    store->cap = new_cap;
    return OS_OK;
}

static FaultStoreFile *store_get_or_create(FaultStore *store,
                                           const char *norm) {
    FaultStoreFile *f = store_find(store, norm);
    if (f != NULL) return f;
    if (store_reserve(store, store->count + 1) != OS_OK) return NULL;
    f = &store->files[store->count++];
    memset(f, 0, sizeof(*f));
    snprintf(f->path, sizeof(f->path), "%s", norm);
    return f;
}

static int file_ensure_cap(FaultStoreFile *f, size_t need) {
    uint8_t *nd;
    size_t new_cap;
    if (need <= f->cap) return OS_OK;
    new_cap = (f->cap == 0) ? 64 : f->cap;
    while (new_cap < need) {
        if (new_cap > SIZE_MAX / 2) return OS_NOMEM;
        new_cap *= 2;
    }
    nd = (uint8_t *)realloc(f->data, new_cap);
    if (nd == NULL) return OS_NOMEM;
    memset(nd + f->cap, 0, new_cap - f->cap);
    f->data = nd;
    f->cap = new_cap;
    return OS_OK;
}

static int store_write_at(FaultStore *store, const char *norm, size_t offset,
                          const void *data, size_t len) {
    FaultStoreFile *f = store_get_or_create(store, norm);
    int rc;
    if (f == NULL) return OS_NOMEM;
    if (f->is_dir) return OS_ISDIR;
    if (offset > SIZE_MAX - len) return OS_NOMEM;
    rc = file_ensure_cap(f, offset + len);
    if (rc != OS_OK) return rc;
    if (offset > f->size) memset(f->data + f->size, 0, offset - f->size);
    if (len > 0 && data != NULL) memcpy(f->data + offset, data, len);
    if (offset + len > f->size) f->size = offset + len;
    return OS_OK;
}

int fault_store_clone(const FaultStore *src, FaultStore *dst) {
    size_t i;
    int rc;
    if (src == NULL || dst == NULL) return OS_INVAL;
    fault_store_init(dst);
    if (store_reserve(dst, src->count) != OS_OK) return OS_NOMEM;
    for (i = 0; i < src->count; i++) {
        const FaultStoreFile *sf = &src->files[i];
        FaultStoreFile *df;
        rc = store_reserve(dst, dst->count + 1);
        if (rc != OS_OK) {
            fault_store_destroy(dst);
            return rc;
        }
        df = &dst->files[dst->count++];
        memset(df, 0, sizeof(*df));
        snprintf(df->path, sizeof(df->path), "%s", sf->path);
        df->is_dir = sf->is_dir;
        df->size = sf->size;
        df->reserved = sf->reserved;
        {
            size_t alloc_size = sf->size > sf->reserved ? sf->size
                                                        : sf->reserved;
            if (alloc_size > 0) {
                df->data = (uint8_t *)calloc(1, alloc_size);
                if (df->data == NULL) {
                    fault_store_destroy(dst);
                    return OS_NOMEM;
                }
                if (sf->size > 0 && sf->data != NULL) {
                    memcpy(df->data, sf->data, sf->size);
                }
                df->cap = alloc_size;
            }
        }
    }
    return OS_OK;
}

void fault_store_replace(FaultStore *dst, const FaultStore *src) {
    FaultStore tmp;
    if (dst == NULL || src == NULL) return;
    if (fault_store_clone(src, &tmp) != OS_OK) return;
    fault_store_destroy(dst);
    *dst = tmp;
}

int fault_store_exists(const FaultStore *store, const char *path) {
    char norm[FAULT_VFS_MAX_PATH];
    if (make_norm(path, norm, sizeof(norm)) != OS_OK) return 0;
    return store_find(store, norm) != NULL;
}

int fault_store_file_size(const FaultStore *store, const char *path,
                          size_t *out_size) {
    char norm[FAULT_VFS_MAX_PATH];
    FaultStoreFile *f;
    if (store == NULL || path == NULL || out_size == NULL) return OS_INVAL;
    if (make_norm(path, norm, sizeof(norm)) != OS_OK) return OS_INVAL;
    f = store_find(store, norm);
    if (f == NULL) return OS_NOTFOUND;
    *out_size = f->size;
    return OS_OK;
}

int fault_store_reserved_size(const FaultStore *store, const char *path,
                              size_t *out_size) {
    char norm[FAULT_VFS_MAX_PATH];
    FaultStoreFile *f;
    if (store == NULL || path == NULL || out_size == NULL) return OS_INVAL;
    if (make_norm(path, norm, sizeof(norm)) != OS_OK) return OS_INVAL;
    f = store_find(store, norm);
    if (f == NULL) return OS_NOTFOUND;
    *out_size = (f->reserved > f->size) ? f->reserved : f->size;
    return OS_OK;
}

int fault_store_reserve_file(FaultStore *store, const char *path, size_t size) {
    char norm[FAULT_VFS_MAX_PATH];
    FaultStoreFile *f;
    int rc;
    if (store == NULL || path == NULL) return OS_INVAL;
    if (make_norm(path, norm, sizeof(norm)) != OS_OK) return OS_INVAL;
    f = store_find(store, norm);
    if (f == NULL) return OS_NOTFOUND;
    if (f->is_dir) return OS_ISDIR;
    /* size <= current logical size is a no-op (no reservation change). */
    if (size <= f->size) return OS_OK;
    rc = file_ensure_cap(f, size);
    if (rc != OS_OK) return rc;
    if (size > f->reserved) f->reserved = size;
    return OS_OK;
}

int fault_store_read_file(const FaultStore *store, const char *path,
                          uint8_t **out_data, size_t *out_size) {
    char norm[FAULT_VFS_MAX_PATH];
    FaultStoreFile *f;
    if (store == NULL || path == NULL || out_data == NULL ||
        out_size == NULL) {
        return OS_INVAL;
    }
    *out_data = NULL;
    *out_size = 0;
    if (make_norm(path, norm, sizeof(norm)) != OS_OK) return OS_INVAL;
    f = store_find(store, norm);
    if (f == NULL) return OS_NOTFOUND;
    if (f->size > 0) {
        uint8_t *copy = (uint8_t *)malloc(f->size);
        if (copy == NULL) return OS_NOMEM;
        memcpy(copy, f->data, f->size);
        *out_data = copy;
    }
    *out_size = f->size;
    return OS_OK;
}

int fault_store_write_file(FaultStore *store, const char *path,
                           const void *data, size_t size) {
    char norm[FAULT_VFS_MAX_PATH];
    FaultStoreFile *f;
    if (store == NULL || path == NULL || (data == NULL && size > 0)) {
        return OS_INVAL;
    }
    if (make_norm(path, norm, sizeof(norm)) != OS_OK) return OS_INVAL;
    f = store_get_or_create(store, norm);
    if (f == NULL) return OS_NOMEM;
    if (f->is_dir) return OS_ISDIR;
    if (file_ensure_cap(f, size) != OS_OK) return OS_NOMEM;
    if (size > 0) memcpy(f->data, data, size);
    f->size = size;
    return OS_OK;
}

int fault_store_read_at(const FaultStore *store, const char *path,
                        size_t offset, void *out, size_t len,
                        size_t *out_got) {
    char norm[FAULT_VFS_MAX_PATH];
    FaultStoreFile *f;
    size_t take;
    if (out_got != NULL) *out_got = 0;
    if (store == NULL || path == NULL || out == NULL) return OS_INVAL;
    if (make_norm(path, norm, sizeof(norm)) != OS_OK) return OS_INVAL;
    f = store_find(store, norm);
    if (f == NULL) return OS_NOTFOUND;
    if (offset >= f->size) return OS_OK;
    take = f->size - offset;
    if (take > len) take = len;
    memcpy(out, f->data + offset, take);
    if (out_got != NULL) *out_got = take;
    return OS_OK;
}

int fault_store_patch(FaultStore *store, const char *path, size_t offset,
                      const void *data, size_t len) {
    char norm[FAULT_VFS_MAX_PATH];
    FaultStoreFile *f;
    if (store == NULL || path == NULL || (data == NULL && len > 0)) {
        return OS_INVAL;
    }
    if (make_norm(path, norm, sizeof(norm)) != OS_OK) return OS_INVAL;
    f = store_find(store, norm);
    if (f == NULL) return OS_NOTFOUND;
    if (f->is_dir) return OS_ISDIR;
    if (offset > f->size || len > f->size - offset) return OS_INVAL;
    if (len > 0) memcpy(f->data + offset, data, len);
    return OS_OK;
}

int fault_store_truncate_file(FaultStore *store, const char *path,
                              size_t new_size) {
    char norm[FAULT_VFS_MAX_PATH];
    FaultStoreFile *f;
    if (store == NULL || path == NULL) return OS_INVAL;
    if (make_norm(path, norm, sizeof(norm)) != OS_OK) return OS_INVAL;
    f = store_find(store, norm);
    if (f == NULL) return OS_NOTFOUND;
    if (f->is_dir) return OS_ISDIR;
    if (new_size > f->size) {
        if (file_ensure_cap(f, new_size) != OS_OK) return OS_NOMEM;
        memset(f->data + f->size, 0, new_size - f->size);
    }
    f->size = new_size;
    if (f->reserved > new_size) f->reserved = new_size;
    return OS_OK;
}

int fault_store_remove_file(FaultStore *store, const char *path) {
    char norm[FAULT_VFS_MAX_PATH];
    size_t i;
    if (store == NULL || path == NULL) return OS_INVAL;
    if (make_norm(path, norm, sizeof(norm)) != OS_OK) return OS_INVAL;
    for (i = 0; i < store->count; i++) {
        if (strcmp(store->files[i].path, norm) == 0) {
            free(store->files[i].data);
            if (i + 1 < store->count) {
                memmove(&store->files[i], &store->files[i + 1],
                        (store->count - i - 1) * sizeof(FaultStoreFile));
            }
            store->count--;
            return OS_OK;
        }
    }
    return OS_NOTFOUND;
}

int fault_store_list(const FaultStore *store, char *buf, size_t buf_size) {
    size_t i;
    size_t used = 0;
    if (buf == NULL || buf_size == 0) return OS_INVAL;
    buf[0] = '\0';
    for (i = 0; i < store->count; i++) {
        int n = snprintf(buf + used, buf_size - used, "%s%s:%zu",
                         (i == 0) ? "" : "\n", store->files[i].path,
                         store->files[i].size);
        if (n < 0 || (size_t)n >= buf_size - used) break;
        used += (size_t)n;
    }
    return OS_OK;
}

/* ---------------------------------------------------------------------- */
/* Fault VFS helpers                                                       */
/* ---------------------------------------------------------------------- */

static void log_op_full(FaultVfs *v, FaultOp op, const char *path,
                        const char *path2, int64_t offset, int64_t size,
                        int flags, FaultMode fault, int64_t result) {
    FaultOpLogEntry *entry;
    if (v->log_count == v->log_cap) {
        size_t nc = (v->log_cap == 0) ? 64 : v->log_cap * 2;
        FaultOpLogEntry *nl = (FaultOpLogEntry *)realloc(
            v->log, nc * sizeof(FaultOpLogEntry));
        if (nl == NULL) return;
        v->log = nl;
        v->log_cap = nc;
    }
    entry = &v->log[v->log_count++];
    memset(entry, 0, sizeof(*entry));
    entry->op = op;
    entry->call_no = v->op_calls[op];
    if (path != NULL) snprintf(entry->path, sizeof(entry->path), "%s", path);
    if (path2 != NULL) {
        snprintf(entry->path2, sizeof(entry->path2), "%s", path2);
    }
    entry->offset = offset;
    entry->size = size;
    entry->flags = flags;
    entry->fault = fault;
    entry->result = result;
}

static void log_op(FaultVfs *v, FaultOp op, const char *path, int64_t offset,
                   int64_t size, int flags, FaultMode fault, int64_t result) {
    log_op_full(v, op, path, NULL, offset, size, flags, fault, result);
}

static FaultDecision decide_paths(FaultVfs *v, FaultOp op, const char *path,
                                  const char *alt_path, int64_t offset,
                                  int64_t size, uint64_t call_no) {
    FaultDecision d;
    size_t i;
    d.mode = FAULT_MODE_NONE;
    d.err = 0;
    d.param = 0;
    d.crash = 0;
    for (i = 0; i < v->rule_count; i++) {
        FaultRule *r = &v->rules[i];
        int hit;
        if (r->op != op || r->consumed) continue;
        if (r->path[0] != '\0' && strcmp(r->path, path) != 0 &&
            (alt_path == NULL || strcmp(r->path, alt_path) != 0)) {
            continue;
        }
        if (r->use_success) {
            uint64_t done = (v->op_success[op] >= r->base_success)
                                ? (v->op_success[op] - r->base_success)
                                : 0;
            hit = (done >= r->success_after);
        } else {
            hit = r->persistent ? (call_no >= r->call_no)
                                : (call_no == r->call_no);
        }
        if (!hit) continue;
        d = r->decision;
        if (!r->persistent && !r->use_success) r->consumed = 1;
        break;
    }
    if (d.mode == FAULT_MODE_NONE && !d.crash && v->hook != NULL) {
        v->hook(v, op, path, offset, size, call_no, v->hook_ctx, &d);
    }
    /* A crash point always stops the operation (no mutation, error result),
     * even when a rule or hook only set crash=1. */
    if (d.crash && d.mode == FAULT_MODE_NONE) {
        d.mode = FAULT_MODE_ERROR;
        d.err = OS_IOERR;
    }
    if (d.mode != FAULT_MODE_NONE && d.err == 0) {
        d.err = (d.mode == FAULT_MODE_ENOSPC) ? OS_NOSPC : OS_IOERR;
    }
    if (d.crash) v->crashed = 1;
    return d;
}

static FaultDecision decide(FaultVfs *v, FaultOp op, const char *path,
                            int64_t offset, int64_t size, uint64_t call_no) {
    return decide_paths(v, op, path, NULL, offset, size, call_no);
}

static FaultStoreFile *fault_file_entry(FaultFile *ff) {
    return store_find(&ff->vfs->store, ff->path);
}

static int fault_close(os_file *file);
static int fault_read(os_file *file, void *buf, int amount, int64_t offset);
static int fault_write(os_file *file, const void *buf, int amount,
                       int64_t offset);
static int fault_truncate(os_file *file, int64_t size);
static int fault_sync(os_file *file, int flags);
static int fault_file_size(os_file *file, int64_t *out_size);
static int fault_file_info(os_file *file, os_file_info *out_info);
static int fault_lock(os_file *file, int lock_type);
static int fault_unlock(os_file *file, int lock_type);
static int fault_preallocate(os_file *file, int64_t size);

/* Exact positional layout of struct os_io_methods in os.h (preallocate is
 * appended immediately after unlock). Keep this mirrored if os.h grows. */
static const os_io_methods fault_io_methods = {
    fault_close,
    fault_read,
    fault_write,
    fault_truncate,
    fault_sync,
    fault_file_size,
    fault_file_info,
    fault_lock,
    fault_unlock,
    fault_preallocate
};

static int fault_open(const os_vfs *vfs, const char *path, os_file *out_file,
                      int flags, int *out_flags) {
    FaultVfs *v = (FaultVfs *)vfs->app_data;
    FaultFile *ff;
    char norm[FAULT_VFS_MAX_PATH];
    FaultStoreFile *f;
    FaultDecision d;
    uint64_t call_no;
    int rc = OS_OK;
    int mkdir_flag = flags & OS_OPEN_CREATE;

    if (vfs == NULL || path == NULL || out_file == NULL) return OS_ERROR;
    if (make_norm(path, norm, sizeof(norm)) != OS_OK) return OS_INVAL;
    call_no = ++v->op_calls[FAULT_OP_OPEN];
    d = decide(v, FAULT_OP_OPEN, norm, 0, 0, call_no);
    if (d.mode == FAULT_MODE_ERROR || d.mode == FAULT_MODE_ENOSPC) {
        log_op(v, FAULT_OP_OPEN, norm, 0, 0, flags, d.mode, d.err);
        return d.err;
    }
    if (d.mode != FAULT_MODE_NONE) {
        log_op(v, FAULT_OP_OPEN, norm, 0, 0, flags, d.mode, OS_IOERR);
        return OS_IOERR;
    }
    if ((flags & OS_OPEN_READONLY) &&
        (flags & OS_OPEN_READWRITE)) {
        rc = OS_INVAL;
    } else if (!(flags & (OS_OPEN_READONLY | OS_OPEN_READWRITE))) {
        rc = OS_INVAL;
    } else if ((flags & OS_OPEN_EXCLUSIVE) && !mkdir_flag) {
        rc = OS_INVAL;
    }
    f = store_find(&v->store, norm);
    if (rc == OS_OK) {
        if (f == NULL) {
            if (!mkdir_flag) {
                rc = OS_NOTFOUND;
            } else {
                f = store_get_or_create(&v->store, norm);
                if (f == NULL) rc = OS_NOMEM;
            }
        } else if (f->is_dir) {
            rc = OS_ISDIR;
        } else if (mkdir_flag && (flags & OS_OPEN_EXCLUSIVE)) {
            rc = OS_EXISTS;
        }
    }
    if (rc != OS_OK) {
        log_op(v, FAULT_OP_OPEN, norm, 0, 0, flags, FAULT_MODE_NONE, rc);
        return rc;
    }
    ff = (FaultFile *)out_file;
    memset(ff, 0, sizeof(*ff));
    ff->base.methods = &fault_io_methods;
    ff->vfs = v;
    snprintf(ff->path, sizeof(ff->path), "%s", norm);
    ff->flags = flags;
    ff->lock_type = OS_LOCK_NONE;
    ff->closed = 0;
    v->open_files++;
    if (out_flags != NULL) *out_flags = flags;
    v->op_success[FAULT_OP_OPEN]++;
    log_op(v, FAULT_OP_OPEN, norm, 0, 0, flags, FAULT_MODE_NONE, OS_OK);
    return OS_OK;
}

static int fault_close(os_file *file) {
    FaultFile *ff;
    if (file == NULL || file->methods != &fault_io_methods) return OS_ERROR;
    ff = (FaultFile *)file;
    if (ff->closed) return OS_OK;
    ff->closed = 1;
    if (ff->vfs != NULL && ff->vfs->open_files > 0) {
        ff->vfs->open_files--;
    }
    return OS_OK;
}

static int fault_read(os_file *file, void *buf, int amount, int64_t offset) {
    FaultFile *ff = (FaultFile *)file;
    FaultVfs *v;
    FaultStoreFile *f;
    FaultDecision d;
    uint64_t call_no;
    size_t avail;
    int n;
    int rc;

    if (ff == NULL || ff->vfs == NULL) return OS_ERROR;
    v = ff->vfs;
    call_no = ++v->op_calls[FAULT_OP_READ];
    d = decide(v, FAULT_OP_READ, ff->path, offset, amount, call_no);
    if (buf == NULL || amount < 0 || offset < 0 || ff->closed) {
        log_op(v, FAULT_OP_READ, ff->path, offset, amount, 0,
               d.mode, OS_ERROR);
        return OS_ERROR;
    }
    if (d.mode == FAULT_MODE_ERROR || d.mode == FAULT_MODE_ENOSPC) {
        log_op(v, FAULT_OP_READ, ff->path, offset, amount, 0, d.mode, d.err);
        return d.err;
    }
    if (d.mode == FAULT_MODE_ZERO) {
        v->op_success[FAULT_OP_READ]++;
        log_op(v, FAULT_OP_READ, ff->path, offset, amount, 0, d.mode, 0);
        return 0;
    }
    if (d.mode != FAULT_MODE_NONE && d.mode != FAULT_MODE_SHORT) {
        log_op(v, FAULT_OP_READ, ff->path, offset, amount, 0, d.mode,
               OS_IOERR);
        return OS_IOERR;
    }
    f = fault_file_entry(ff);
    if (f == NULL) {
        log_op(v, FAULT_OP_READ, ff->path, offset, amount, 0, d.mode,
               OS_NOTFOUND);
        return OS_NOTFOUND;
    }
    if (amount == 0 || (size_t)offset >= f->size) {
        v->op_success[FAULT_OP_READ]++;
        log_op(v, FAULT_OP_READ, ff->path, offset, amount, 0, d.mode, 0);
        return 0;
    }
    avail = f->size - (size_t)offset;
    n = (amount < (int)avail) ? amount : (int)avail;
    if (d.mode == FAULT_MODE_SHORT) {
        int take = d.param > 0 ? d.param : (n / 2);
        if (take < 1) take = 1;
        if (take > n) take = n;
        if (take >= amount && n == amount && amount > 1) take = amount - 1;
        n = take;
    }
    memcpy(buf, f->data + (size_t)offset, (size_t)n);
    v->op_success[FAULT_OP_READ]++;
    rc = n;
    log_op(v, FAULT_OP_READ, ff->path, offset, amount, 0, d.mode, rc);
    return rc;
}

static int fault_write(os_file *file, const void *buf, int amount,
                       int64_t offset) {
    FaultFile *ff = (FaultFile *)file;
    FaultVfs *v;
    FaultDecision d;
    uint64_t call_no;
    int rc;

    if (ff == NULL || ff->vfs == NULL) return OS_ERROR;
    v = ff->vfs;
    call_no = ++v->op_calls[FAULT_OP_WRITE];
    d = decide(v, FAULT_OP_WRITE, ff->path, offset, amount, call_no);
    if (buf == NULL || amount < 0 || offset < 0 || ff->closed) {
        log_op(v, FAULT_OP_WRITE, ff->path, offset, amount, ff->flags,
               d.mode, OS_ERROR);
        return OS_ERROR;
    }
    if (ff->flags & OS_OPEN_READONLY) {
        log_op(v, FAULT_OP_WRITE, ff->path, offset, amount, ff->flags,
               d.mode, OS_READONLY);
        return OS_READONLY;
    }
    if (d.mode == FAULT_MODE_ERROR || d.mode == FAULT_MODE_ENOSPC) {
        log_op(v, FAULT_OP_WRITE, ff->path, offset, amount, ff->flags,
               d.mode, d.err);
        return d.err;
    }
    if (d.mode == FAULT_MODE_ZERO) {
        v->op_success[FAULT_OP_WRITE]++;
        log_op(v, FAULT_OP_WRITE, ff->path, offset, amount, ff->flags,
               d.mode, 0);
        return 0;
    }
    if (d.mode == FAULT_MODE_SHORT) {
        int take = d.param > 0 ? d.param : (amount / 2);
        if (amount <= 1) take = 0;
        else {
            if (take < 1) take = 1;
            if (take >= amount) take = amount - 1;
        }
        rc = store_write_at(&v->store, ff->path, (size_t)offset, buf,
                            (size_t)take);
        if (rc != OS_OK) {
            log_op(v, FAULT_OP_WRITE, ff->path, offset, amount, ff->flags,
                   d.mode, rc);
            return rc;
        }
        v->op_success[FAULT_OP_WRITE]++;
        log_op(v, FAULT_OP_WRITE, ff->path, offset, amount, ff->flags,
               d.mode, take);
        return take;
    }
    if (d.mode == FAULT_MODE_TORN_PREFIX) {
        int prefix = d.param >= 0 ? d.param : (amount / 2);
        if (prefix < 0) prefix = 0;
        if (prefix > amount) prefix = amount;
        rc = store_write_at(&v->store, ff->path, (size_t)offset, buf,
                            (size_t)prefix);
        if (rc != OS_OK) {
            log_op(v, FAULT_OP_WRITE, ff->path, offset, amount, ff->flags,
                   d.mode, rc);
            return rc;
        }
        v->op_success[FAULT_OP_WRITE]++;
        log_op(v, FAULT_OP_WRITE, ff->path, offset, amount, ff->flags,
               d.mode, amount);
        return amount;
    }
    if (d.mode == FAULT_MODE_TORN_SUFFIX) {
        int suffix = d.param > 0 ? d.param : (amount / 4);
        int prefix;
        uint8_t *tmp;
        int i;
        if (suffix < 1) suffix = 1;
        if (suffix > amount) suffix = amount;
        prefix = amount - suffix;
        rc = store_write_at(&v->store, ff->path, (size_t)offset, buf,
                            (size_t)prefix);
        if (rc != OS_OK) {
            log_op(v, FAULT_OP_WRITE, ff->path, offset, amount, ff->flags,
                   d.mode, rc);
            return rc;
        }
        tmp = (uint8_t *)malloc((size_t)suffix);
        if (tmp == NULL) {
            log_op(v, FAULT_OP_WRITE, ff->path, offset, amount, ff->flags,
                   d.mode, OS_NOMEM);
            return OS_NOMEM;
        }
        for (i = 0; i < suffix; i++) {
            tmp[i] = (uint8_t)(((const uint8_t *)buf)[prefix + i] ^ 0xFFu);
        }
        rc = store_write_at(&v->store, ff->path,
                            (size_t)offset + (size_t)prefix, tmp,
                            (size_t)suffix);
        free(tmp);
        if (rc != OS_OK) {
            log_op(v, FAULT_OP_WRITE, ff->path, offset, amount, ff->flags,
                   d.mode, rc);
            return rc;
        }
        v->op_success[FAULT_OP_WRITE]++;
        log_op(v, FAULT_OP_WRITE, ff->path, offset, amount, ff->flags,
               d.mode, amount);
        return amount;
    }
    rc = store_write_at(&v->store, ff->path, (size_t)offset, buf,
                        (size_t)amount);
    if (rc != OS_OK) {
        log_op(v, FAULT_OP_WRITE, ff->path, offset, amount, ff->flags,
               d.mode, rc);
        return rc;
    }
    v->op_success[FAULT_OP_WRITE]++;
    log_op(v, FAULT_OP_WRITE, ff->path, offset, amount, ff->flags, d.mode,
           amount);
    return amount;
}

static int fault_truncate(os_file *file, int64_t size) {
    FaultFile *ff = (FaultFile *)file;
    FaultVfs *v;
    FaultDecision d;
    uint64_t call_no;
    int rc;

    if (ff == NULL || ff->vfs == NULL) return OS_ERROR;
    v = ff->vfs;
    call_no = ++v->op_calls[FAULT_OP_TRUNCATE];
    d = decide(v, FAULT_OP_TRUNCATE, ff->path, 0, size, call_no);
    if (ff->closed || size < 0) {
        log_op(v, FAULT_OP_TRUNCATE, ff->path, 0, size, ff->flags,
               d.mode, OS_ERROR);
        return OS_ERROR;
    }
    if (ff->flags & OS_OPEN_READONLY) {
        log_op(v, FAULT_OP_TRUNCATE, ff->path, 0, size, ff->flags,
               d.mode, OS_READONLY);
        return OS_READONLY;
    }
    if (d.mode != FAULT_MODE_NONE) {
        int fault_rc = (d.mode == FAULT_MODE_ERROR ||
                        d.mode == FAULT_MODE_ENOSPC)
                           ? d.err
                           : OS_IOERR;
        log_op(v, FAULT_OP_TRUNCATE, ff->path, 0, size, ff->flags,
               d.mode, fault_rc);
        return fault_rc;
    }
    rc = fault_store_truncate_file(&v->store, ff->path, (size_t)size);
    if (rc != OS_OK) {
        log_op(v, FAULT_OP_TRUNCATE, ff->path, 0, size, ff->flags,
               d.mode, rc);
        return rc;
    }
    v->op_success[FAULT_OP_TRUNCATE]++;
    log_op(v, FAULT_OP_TRUNCATE, ff->path, 0, size, ff->flags, d.mode,
           OS_OK);
    return OS_OK;
}

static int fault_sync(os_file *file, int flags) {
    FaultFile *ff = (FaultFile *)file;
    FaultVfs *v;
    FaultDecision d;
    uint64_t call_no;

    if (ff == NULL || ff->vfs == NULL) return OS_ERROR;
    v = ff->vfs;
    call_no = ++v->op_calls[FAULT_OP_SYNC];
    d = decide(v, FAULT_OP_SYNC, ff->path, 0, 0, call_no);
    if (ff->closed) {
        log_op(v, FAULT_OP_SYNC, ff->path, 0, 0, flags, d.mode, OS_ERROR);
        return OS_ERROR;
    }
    if (ff->flags & OS_OPEN_READONLY) {
        log_op(v, FAULT_OP_SYNC, ff->path, 0, 0, flags, d.mode,
               OS_READONLY);
        return OS_READONLY;
    }
    if (d.mode != FAULT_MODE_NONE) {
        int rc = d.err;
        if (d.mode == FAULT_MODE_SHORT || d.mode == FAULT_MODE_ZERO ||
            d.mode == FAULT_MODE_TORN_PREFIX ||
            d.mode == FAULT_MODE_TORN_SUFFIX) {
            rc = OS_IOERR;
        }
        log_op(v, FAULT_OP_SYNC, ff->path, 0, 0, flags, d.mode, rc);
        return rc;
    }
    v->op_success[FAULT_OP_SYNC]++;
    log_op(v, FAULT_OP_SYNC, ff->path, 0, 0, flags, d.mode, OS_OK);
    return OS_OK;
}

static int fault_file_size(os_file *file, int64_t *out_size) {
    FaultFile *ff = (FaultFile *)file;
    FaultStoreFile *f;
    if (ff == NULL || ff->vfs == NULL || out_size == NULL) return OS_ERROR;
    if (ff->closed) return OS_ERROR;
    f = fault_file_entry(ff);
    if (f == NULL) return OS_NOTFOUND;
    *out_size = (int64_t)f->size;
    return OS_OK;
}

static int fault_file_info(os_file *file, os_file_info *out_info) {
    FaultFile *ff = (FaultFile *)file;
    FaultStoreFile *f;
    if (ff == NULL || ff->vfs == NULL || out_info == NULL) return OS_ERROR;
    if (ff->closed) return OS_ERROR;
    f = fault_file_entry(ff);
    if (f == NULL) return OS_NOTFOUND;
    memset(out_info, 0, sizeof(*out_info));
    out_info->size = (int64_t)f->size;
    out_info->mtime_ms = ff->vfs->clock_ms;
    out_info->is_dir = f->is_dir;
    out_info->is_readonly = (ff->flags & OS_OPEN_READONLY) ? 1 : 0;
    return OS_OK;
}

static int fault_lock(os_file *file, int lock_type) {
    FaultFile *ff = (FaultFile *)file;
    FaultVfs *v;
    FaultDecision d;
    uint64_t call_no;

    if (ff == NULL || ff->vfs == NULL) return OS_ERROR;
    v = ff->vfs;
    call_no = ++v->op_calls[FAULT_OP_LOCK];
    d = decide(v, FAULT_OP_LOCK, ff->path, 0, 0, call_no);
    if (ff->closed ||
        (lock_type != OS_LOCK_SHARED && lock_type != OS_LOCK_RESERVED &&
         lock_type != OS_LOCK_PENDING && lock_type != OS_LOCK_EXCLUSIVE &&
         lock_type != OS_LOCK_NONE)) {
        log_op(v, FAULT_OP_LOCK, ff->path, 0, 0, lock_type, d.mode,
               OS_INVAL);
        return OS_INVAL;
    }
    if (d.mode != FAULT_MODE_NONE) {
        int rc = (d.mode == FAULT_MODE_NONE) ? OS_IOERR : d.err;
        log_op(v, FAULT_OP_LOCK, ff->path, 0, 0, lock_type, d.mode, rc);
        return rc;
    }
    ff->lock_type = lock_type;
    v->op_success[FAULT_OP_LOCK]++;
    log_op(v, FAULT_OP_LOCK, ff->path, 0, 0, lock_type, d.mode, OS_OK);
    return OS_OK;
}

static int fault_unlock(os_file *file, int lock_type) {
    FaultFile *ff = (FaultFile *)file;
    FaultVfs *v;
    FaultDecision d;
    uint64_t call_no;

    if (ff == NULL || ff->vfs == NULL) return OS_ERROR;
    v = ff->vfs;
    call_no = ++v->op_calls[FAULT_OP_UNLOCK];
    d = decide(v, FAULT_OP_UNLOCK, ff->path, 0, 0, call_no);
    if (ff->closed) {
        log_op(v, FAULT_OP_UNLOCK, ff->path, 0, 0, lock_type, d.mode,
               OS_ERROR);
        return OS_ERROR;
    }
    if (d.mode != FAULT_MODE_NONE) {
        int rc = d.err;
        log_op(v, FAULT_OP_UNLOCK, ff->path, 0, 0, lock_type, d.mode, rc);
        return rc;
    }
    ff->lock_type = lock_type;
    v->op_success[FAULT_OP_UNLOCK]++;
    log_op(v, FAULT_OP_UNLOCK, ff->path, 0, 0, lock_type, d.mode, OS_OK);
    return OS_OK;
}

static int fault_preallocate(os_file *file, int64_t size) {
    FaultFile *ff;
    FaultVfs *v;
    FaultDecision d;
    uint64_t call_no;
    int rc;

    if (file == NULL) return OS_INVAL;
    ff = (FaultFile *)file;
    if (ff->vfs == NULL) return OS_ERROR;
    v = ff->vfs;
    call_no = ++v->op_calls[FAULT_OP_PREALLOCATE];
    d = decide(v, FAULT_OP_PREALLOCATE, ff->path, 0, size, call_no);
    if (ff->closed) {
        log_op(v, FAULT_OP_PREALLOCATE, ff->path, 0, size, ff->flags,
               d.mode, OS_ERROR);
        return OS_ERROR;
    }
    if (size < 0) {
        log_op(v, FAULT_OP_PREALLOCATE, ff->path, 0, size, ff->flags,
               d.mode, OS_INVAL);
        return OS_INVAL;
    }
    if (ff->flags & OS_OPEN_READONLY) {
        log_op(v, FAULT_OP_PREALLOCATE, ff->path, 0, size, ff->flags,
               d.mode, OS_READONLY);
        return OS_READONLY;
    }
    if (d.mode != FAULT_MODE_NONE) {
        int fault_rc = (d.mode == FAULT_MODE_ERROR ||
                        d.mode == FAULT_MODE_ENOSPC)
                           ? d.err
                           : OS_IOERR;
        log_op(v, FAULT_OP_PREALLOCATE, ff->path, 0, size, ff->flags,
               d.mode, fault_rc);
        return fault_rc;
    }
    rc = fault_store_reserve_file(&v->store, ff->path, (size_t)size);
    if (rc == OS_OK) v->op_success[FAULT_OP_PREALLOCATE]++;
    log_op(v, FAULT_OP_PREALLOCATE, ff->path, 0, size, ff->flags, d.mode, rc);
    return rc;
}

static int path_is_root(const char *norm) {
    if (norm == NULL || norm[0] == '\0') return 1;
    if (strcmp(norm, "/") == 0) return 1;
    if (((norm[0] >= 'A' && norm[0] <= 'Z') ||
         (norm[0] >= 'a' && norm[0] <= 'z')) &&
        norm[1] == ':') {
        if (norm[2] == '\0') return 1;
        if (norm[2] == '/' && norm[3] == '\0') return 1;
    }
    return 0;
}

static int parent_dir_of(const char *norm, char *out, size_t out_size) {
    const char *last = strrchr(norm, '/');
    size_t len;
    if (out == NULL || out_size == 0) return OS_INVAL;
    if (last == NULL) {
        snprintf(out, out_size, ".");
        return OS_OK;
    }
    if (last == norm) {
        snprintf(out, out_size, "/");
        return OS_OK;
    }
    len = (size_t)(last - norm);
    if (len + 1 > out_size) return OS_INVAL;
    memcpy(out, norm, len);
    out[len] = '\0';
    return OS_OK;
}

static int do_sync_dir(FaultVfs *v, const char *path) {
    FaultDecision d;
    uint64_t call_no;
    int rc;
    call_no = ++v->op_calls[FAULT_OP_DIRSYNC];
    d = decide(v, FAULT_OP_DIRSYNC, path, 0, 0, call_no);
    if (d.mode != FAULT_MODE_NONE) {
        rc = d.err;
        log_op(v, FAULT_OP_DIRSYNC, path, 0, 0, 0, d.mode, rc);
        return rc;
    }
    v->op_success[FAULT_OP_DIRSYNC]++;
    log_op(v, FAULT_OP_DIRSYNC, path, 0, 0, 0, d.mode, OS_OK);
    return OS_OK;
}

static int fault_rename(const os_vfs *vfs, const char *old_path,
                        const char *new_path, int flags) {
    FaultVfs *v;
    char old_norm[FAULT_VFS_MAX_PATH];
    char new_norm[FAULT_VFS_MAX_PATH];
    char pold[FAULT_VFS_MAX_PATH];
    char pnew[FAULT_VFS_MAX_PATH];
    FaultDecision d;
    uint64_t call_no;
    FaultStoreFile *oldf;
    FaultStoreFile *dstf;
    int rc = OS_OK;

    if (vfs == NULL) return OS_ERROR;
    v = (FaultVfs *)vfs->app_data;
    if (old_path == NULL || new_path == NULL || old_path[0] == '\0' ||
        new_path[0] == '\0') {
        return OS_INVAL;
    }
    if (flags & ~(OS_RENAME_REPLACE | OS_RENAME_SYNC_DIR)) return OS_INVAL;
    if (make_norm(old_path, old_norm, sizeof(old_norm)) != OS_OK ||
        make_norm(new_path, new_norm, sizeof(new_norm)) != OS_OK) {
        return OS_INVAL;
    }
    if (parent_dir_of(old_norm, pold, sizeof(pold)) != OS_OK ||
        parent_dir_of(new_norm, pnew, sizeof(pnew)) != OS_OK) {
        return OS_INVAL;
    }

    call_no = ++v->op_calls[FAULT_OP_RENAME];
    d = decide_paths(v, FAULT_OP_RENAME, old_norm, new_norm, 0, 0, call_no);
    if (d.mode == FAULT_MODE_ERROR || d.mode == FAULT_MODE_ENOSPC) {
        log_op_full(v, FAULT_OP_RENAME, old_norm, new_norm, 0, 0, flags,
                    d.mode, d.err);
        return d.err;
    }
    if (d.mode != FAULT_MODE_NONE) {
        log_op_full(v, FAULT_OP_RENAME, old_norm, new_norm, 0, 0, flags,
                    d.mode, OS_IOERR);
        return OS_IOERR;
    }

    oldf = store_find(&v->store, old_norm);
    if (oldf == NULL) {
        rc = OS_NOTFOUND; /* Missing source leaves destination untouched. */
    } else if (strcmp(old_norm, new_norm) == 0) {
        rc = OS_OK;
    } else {
        dstf = store_find(&v->store, new_norm);
        if (dstf != NULL && !(flags & OS_RENAME_REPLACE)) {
            rc = OS_EXISTS;
        } else if (!path_is_root(pnew) && strcmp(pnew, ".") != 0) {
            FaultStoreFile *pf = store_find(&v->store, pnew);
            if (pf == NULL) rc = OS_NOTFOUND;
            else if (!pf->is_dir) rc = OS_NOTDIR;
        }
        if (rc == OS_OK) {
            if (dstf != NULL) {
                size_t old_idx = (size_t)(oldf - v->store.files);
                size_t dst_idx = (size_t)(dstf - v->store.files);
                free(dstf->data);
                dstf->data = NULL;
                if (dst_idx + 1 < v->store.count) {
                    memmove(&v->store.files[dst_idx],
                            &v->store.files[dst_idx + 1],
                            (v->store.count - dst_idx - 1) *
                                sizeof(FaultStoreFile));
                }
                v->store.count--;
                if (old_idx > dst_idx) old_idx--;
                oldf = &v->store.files[old_idx];
            }
            snprintf(oldf->path, sizeof(oldf->path), "%s", new_norm);
        }
    }

    if (rc != OS_OK) {
        log_op_full(v, FAULT_OP_RENAME, old_norm, new_norm, 0, 0, flags,
                    d.mode, rc);
        return rc;
    }

    v->op_success[FAULT_OP_RENAME]++;
    log_op_full(v, FAULT_OP_RENAME, old_norm, new_norm, 0, 0, flags, d.mode,
                OS_OK);
    if (flags & OS_RENAME_SYNC_DIR) {
        /* Mirror the real backends: flush affected parent dirs after the
         * successful move, deduplicating identical parents. */
        rc = do_sync_dir(v, pold);
        if (rc == OS_OK && strcmp(pold, pnew) != 0) {
            rc = do_sync_dir(v, pnew);
        }
        return rc;
    }
    return OS_OK;
}

static int fault_sync_parent_dir(const os_vfs *vfs, const char *path) {
    FaultVfs *v;
    char norm[FAULT_VFS_MAX_PATH];
    char parent[FAULT_VFS_MAX_PATH];
    FaultDecision d;
    uint64_t call_no;
    int rc = OS_OK;

    if (vfs == NULL) return OS_ERROR;
    v = (FaultVfs *)vfs->app_data;
    if (path == NULL || path[0] == '\0') return OS_INVAL;
    if (make_norm(path, norm, sizeof(norm)) != OS_OK) return OS_INVAL;
    if (path_is_root(norm)) return OS_INVAL;

    call_no = ++v->op_calls[FAULT_OP_SYNC_PARENT_DIR];
    d = decide(v, FAULT_OP_SYNC_PARENT_DIR, norm, 0, 0, call_no);
    if (d.mode != FAULT_MODE_NONE) {
        rc = d.err;
        log_op(v, FAULT_OP_SYNC_PARENT_DIR, norm, 0, 0, 0, d.mode, rc);
        return rc;
    }
    rc = parent_dir_of(norm, parent, sizeof(parent));
    if (rc == OS_OK && !path_is_root(parent) && strcmp(parent, ".") != 0) {
        FaultStoreFile *pf = store_find(&v->store, parent);
        if (pf == NULL) rc = OS_NOTFOUND;
        else if (!pf->is_dir) rc = OS_NOTDIR;
    }
    if (rc == OS_OK) v->op_success[FAULT_OP_SYNC_PARENT_DIR]++;
    log_op(v, FAULT_OP_SYNC_PARENT_DIR, norm, 0, 0, 0, d.mode, rc);
    return rc;
}

static int fault_remove(const os_vfs *vfs, const char *path, int sync_dir) {
    FaultVfs *v = (FaultVfs *)vfs->app_data;
    char norm[FAULT_VFS_MAX_PATH];
    char parent[FAULT_VFS_MAX_PATH];
    FaultDecision d;
    uint64_t call_no;
    int rc;

    if (vfs == NULL || path == NULL) return OS_ERROR;
    if (make_norm(path, norm, sizeof(norm)) != OS_OK) return OS_INVAL;
    call_no = ++v->op_calls[FAULT_OP_REMOVE];
    d = decide(v, FAULT_OP_REMOVE, norm, 0, 0, call_no);
    if (d.mode == FAULT_MODE_ERROR || d.mode == FAULT_MODE_ENOSPC) {
        log_op(v, FAULT_OP_REMOVE, norm, 0, 0, sync_dir, d.mode, d.err);
        return d.err;
    }
    if (d.mode != FAULT_MODE_NONE) {
        log_op(v, FAULT_OP_REMOVE, norm, 0, 0, sync_dir, d.mode, OS_IOERR);
        return OS_IOERR;
    }
    rc = fault_store_remove_file(&v->store, norm);
    if (rc == OS_OK) v->op_success[FAULT_OP_REMOVE]++;
    log_op(v, FAULT_OP_REMOVE, norm, 0, 0, sync_dir, d.mode, rc);
    if (rc == OS_OK && sync_dir != 0) {
        rc = parent_dir_of(norm, parent, sizeof(parent));
        if (rc != OS_OK) return rc;
        rc = do_sync_dir(v, parent);
    }
    return rc;
}

static int fault_access(const os_vfs *vfs, const char *path, int flags,
                        int *out_res) {
    FaultVfs *v = (FaultVfs *)vfs->app_data;
    char norm[FAULT_VFS_MAX_PATH];
    FaultStoreFile *f;
    if (vfs == NULL || path == NULL) return OS_ERROR;
    if (make_norm(path, norm, sizeof(norm)) != OS_OK) return OS_INVAL;
    f = store_find(&v->store, norm);
    if (out_res != NULL) *out_res = 0;
    if (flags == OS_ACCESS_EXISTS) {
        if (out_res != NULL) *out_res = (f != NULL) ? 1 : 0;
        return OS_OK;
    }
    if (flags == OS_ACCESS_READ) {
        if (out_res != NULL) *out_res = (f != NULL) ? 1 : 0;
        return OS_OK;
    }
    if (flags == OS_ACCESS_READWRITE) {
        if (out_res != NULL) *out_res = (f != NULL && !f->is_dir) ? 1 : 0;
        return OS_OK;
    }
    return OS_INVAL;
}

static int fault_full_pathname(const os_vfs *vfs, const char *path, int n_out,
                               char *z_out) {
    char norm[FAULT_VFS_MAX_PATH];
    (void)vfs;
    if (path == NULL || z_out == NULL || n_out <= 0) return OS_INVAL;
    if (make_norm(path, norm, sizeof(norm)) != OS_OK) return OS_INVAL;
    if (snprintf(z_out, (size_t)n_out, "%s", norm) >= n_out) return OS_INVAL;
    return OS_OK;
}

static int fault_path_info(const os_vfs *vfs, const char *path,
                           os_file_info *out_info) {
    FaultVfs *v = (FaultVfs *)vfs->app_data;
    char norm[FAULT_VFS_MAX_PATH];
    FaultStoreFile *f;
    if (vfs == NULL || path == NULL || out_info == NULL) return OS_ERROR;
    if (make_norm(path, norm, sizeof(norm)) != OS_OK) return OS_INVAL;
    f = store_find(&v->store, norm);
    if (f == NULL) return OS_NOTFOUND;
    memset(out_info, 0, sizeof(*out_info));
    out_info->size = (int64_t)f->size;
    out_info->mtime_ms = v->clock_ms;
    out_info->is_dir = f->is_dir;
    out_info->is_readonly = 0;
    return OS_OK;
}

static int fault_mkdir(const os_vfs *vfs, const char *path) {
    FaultVfs *v = (FaultVfs *)vfs->app_data;
    char norm[FAULT_VFS_MAX_PATH];
    FaultStoreFile *f;
    if (vfs == NULL || path == NULL) return OS_ERROR;
    if (make_norm(path, norm, sizeof(norm)) != OS_OK) return OS_INVAL;
    f = store_find(&v->store, norm);
    if (f != NULL) return f->is_dir ? OS_EXISTS : OS_EXISTS;
    f = store_get_or_create(&v->store, norm);
    if (f == NULL) return OS_NOMEM;
    f->is_dir = 1;
    return OS_OK;
}

static int fault_rmdir(const os_vfs *vfs, const char *path) {
    FaultVfs *v = (FaultVfs *)vfs->app_data;
    char norm[FAULT_VFS_MAX_PATH];
    FaultStoreFile *f;
    if (vfs == NULL || path == NULL) return OS_ERROR;
    if (make_norm(path, norm, sizeof(norm)) != OS_OK) return OS_INVAL;
    f = store_find(&v->store, norm);
    if (f == NULL) return OS_NOTFOUND;
    if (!f->is_dir) return OS_NOTDIR;
    return fault_store_remove_file(&v->store, norm);
}

static int fault_sync_dir(const os_vfs *vfs, const char *path) {
    FaultVfs *v = (FaultVfs *)vfs->app_data;
    char norm[FAULT_VFS_MAX_PATH];

    if (vfs == NULL || path == NULL) return OS_ERROR;
    if (make_norm(path, norm, sizeof(norm)) != OS_OK) return OS_INVAL;
    return do_sync_dir(v, norm);
}

static int fault_randomness(const os_vfs *vfs, int n_byte, char *z_out) {
    FaultVfs *v = (FaultVfs *)vfs->app_data;
    int i;
    if (vfs == NULL || z_out == NULL || n_byte < 0) return OS_INVAL;
    for (i = 0; i < n_byte; i++) {
        v->rng_state ^= v->rng_state << 13;
        v->rng_state ^= v->rng_state >> 7;
        v->rng_state ^= v->rng_state << 17;
        z_out[i] = (char)(v->rng_state & 0xFFu);
    }
    return OS_OK;
}

static int fault_sleep(const os_vfs *vfs, int microseconds) {
    (void)vfs;
    (void)microseconds;
    return OS_OK;
}

static int fault_current_time_ms(const os_vfs *vfs, int64_t *out_ms) {
    FaultVfs *v = (FaultVfs *)vfs->app_data;
    if (vfs == NULL || out_ms == NULL) return OS_INVAL;
    v->clock_ms += 10;
    *out_ms = v->clock_ms;
    return OS_OK;
}

/* ---------------------------------------------------------------------- */
/* Lifecycle                                                               */
/* ---------------------------------------------------------------------- */

void fault_vfs_init(FaultVfs *v) {
    if (v == NULL) return;
    memset(v, 0, sizeof(*v));
    fault_store_init(&v->store);
    v->os.name = "fault-vfs";
    v->os.os_file_size = sizeof(FaultFile);
    v->os.max_pathname = FAULT_VFS_MAX_PATH;
    v->os.app_data = v;
    v->os.open = fault_open;
    v->os.remove = fault_remove;
    v->os.rename = fault_rename;
    v->os.access = fault_access;
    v->os.full_pathname = fault_full_pathname;
    v->os.path_info = fault_path_info;
    v->os.mkdir = fault_mkdir;
    v->os.rmdir = fault_rmdir;
    v->os.sync_dir = fault_sync_dir;
    v->os.sync_parent_dir = fault_sync_parent_dir;
    v->os.randomness = fault_randomness;
    v->os.sleep = fault_sleep;
    v->os.current_time_ms = fault_current_time_ms;
    v->rng_state = 0x9E3779B97F4A7C15ULL;
    v->clock_ms = 1700000000000LL;
}

int fault_vfs_init_from_store(FaultVfs *vfs, const FaultStore *store) {
    int rc;
    if (vfs == NULL || store == NULL) return OS_INVAL;
    fault_vfs_init(vfs);
    rc = fault_store_clone(store, &vfs->store);
    if (rc != OS_OK) fault_vfs_destroy(vfs);
    return rc;
}

void fault_vfs_destroy(FaultVfs *vfs) {
    if (vfs == NULL) return;
    free(vfs->log);
    vfs->log = NULL;
    vfs->log_count = 0;
    vfs->log_cap = 0;
    fault_store_destroy(&vfs->store);
}

int fault_vfs_snapshot(const FaultVfs *vfs, FaultStore *out_store) {
    if (vfs == NULL || out_store == NULL) return OS_INVAL;
    return fault_store_clone(&vfs->store, out_store);
}

/* ---------------------------------------------------------------------- */
/* Fault configuration                                                     */
/* ---------------------------------------------------------------------- */

static int mode_allowed(FaultOp op, FaultMode mode) {
    if (mode == FAULT_MODE_NONE) return 1;
    switch (op) {
        case FAULT_OP_READ:
            return mode == FAULT_MODE_ERROR || mode == FAULT_MODE_ENOSPC ||
                   mode == FAULT_MODE_SHORT || mode == FAULT_MODE_ZERO;
        case FAULT_OP_WRITE:
            return mode == FAULT_MODE_ERROR || mode == FAULT_MODE_ENOSPC ||
                   mode == FAULT_MODE_SHORT || mode == FAULT_MODE_ZERO ||
                   mode == FAULT_MODE_TORN_PREFIX ||
                   mode == FAULT_MODE_TORN_SUFFIX;
        case FAULT_OP_OPEN:
        case FAULT_OP_TRUNCATE:
        case FAULT_OP_SYNC:
        case FAULT_OP_LOCK:
        case FAULT_OP_UNLOCK:
        case FAULT_OP_REMOVE:
        case FAULT_OP_DIRSYNC:
        case FAULT_OP_RENAME:
        case FAULT_OP_SYNC_PARENT_DIR:
        case FAULT_OP_PREALLOCATE:
            return mode == FAULT_MODE_ERROR || mode == FAULT_MODE_ENOSPC;
        default:
            return 0;
    }
}

int fault_vfs_add_rule(FaultVfs *vfs, FaultOp op, const char *path,
                       uint64_t call_no, int persistent, FaultMode mode,
                       int err, int32_t param, int crash) {
    FaultRule *r;
    if (vfs == NULL || op < 0 || op >= FAULT_OP_COUNT || call_no == 0) {
        return OS_INVAL;
    }
    if (!mode_allowed(op, mode)) return OS_INVAL;
    if (vfs->rule_count >= FAULT_VFS_MAX_RULES) return OS_NOMEM;
    r = &vfs->rules[vfs->rule_count++];
    memset(r, 0, sizeof(*r));
    r->op = op;
    if (path != NULL && path[0] != '\0') {
        if (make_norm(path, r->path, sizeof(r->path)) != OS_OK) {
            vfs->rule_count--;
            return OS_INVAL;
        }
    }
    r->call_no = call_no;
    r->persistent = persistent;
    r->decision.mode = mode;
    r->decision.err = err;
    r->decision.param = param;
    r->decision.crash = crash;
    return OS_OK;
}

int fault_vfs_fail_after(FaultVfs *vfs, FaultOp op, uint64_t n_success,
                         int err) {
    FaultRule *r;
    if (vfs == NULL || op < 0 || op >= FAULT_OP_COUNT) return OS_INVAL;
    if (vfs->rule_count >= FAULT_VFS_MAX_RULES) return OS_NOMEM;
    r = &vfs->rules[vfs->rule_count++];
    memset(r, 0, sizeof(*r));
    r->op = op;
    r->persistent = 1;
    r->use_success = 1;
    r->base_success = vfs->op_success[op];
    r->success_after = n_success;
    r->decision.mode = FAULT_MODE_ERROR;
    r->decision.err = err;
    return OS_OK;
}

int fault_vfs_fail_once(FaultVfs *vfs, FaultOp op, uint64_t call_no,
                        int err) {
    return fault_vfs_add_rule(vfs, op, NULL, call_no, 0, FAULT_MODE_ERROR,
                              err, 0, 0);
}

int fault_vfs_fail_once_path(FaultVfs *vfs, FaultOp op, const char *path,
                             uint64_t call_no, int err) {
    return fault_vfs_add_rule(vfs, op, path, call_no, 0, FAULT_MODE_ERROR,
                              err, 0, 0);
}

int fault_vfs_torn_write_once(FaultVfs *vfs, const char *path,
                              uint64_t call_no, int32_t prefix_bytes) {
    return fault_vfs_add_rule(vfs, FAULT_OP_WRITE, path, call_no, 0,
                              FAULT_MODE_TORN_PREFIX, 0, prefix_bytes, 0);
}

int fault_vfs_crash_at(FaultVfs *vfs, FaultOp op, const char *path,
                       uint64_t call_no) {
    return fault_vfs_add_rule(vfs, op, path, call_no, 0, FAULT_MODE_ERROR,
                              OS_IOERR, 0, 1);
}

int fault_vfs_crash_at_path(FaultVfs *vfs, FaultOp op, const char *path,
                            uint64_t call_no) {
    return fault_vfs_add_rule(vfs, op, path, call_no, 0, FAULT_MODE_ERROR,
                              OS_IOERR, 0, 1);
}

void fault_vfs_set_hook(FaultVfs *vfs, FaultHookFn hook, void *ctx) {
    if (vfs == NULL) return;
    vfs->hook = hook;
    vfs->hook_ctx = ctx;
}

void fault_vfs_clear_faults(FaultVfs *vfs) {
    if (vfs == NULL) return;
    vfs->rule_count = 0;
    memset(vfs->rules, 0, sizeof(vfs->rules));
    vfs->hook = NULL;
    vfs->hook_ctx = NULL;
    vfs->crashed = 0;
}

int fault_vfs_crashed(const FaultVfs *vfs) {
    return (vfs != NULL) ? vfs->crashed : 0;
}

int fault_vfs_open_files(const FaultVfs *vfs) {
    return (vfs != NULL) ? vfs->open_files : 0;
}

/* ---------------------------------------------------------------------- */
/* Counters / log                                                          */
/* ---------------------------------------------------------------------- */

uint64_t fault_vfs_op_calls(const FaultVfs *vfs, FaultOp op) {
    if (vfs == NULL || op < 0 || op >= FAULT_OP_COUNT) return 0;
    return vfs->op_calls[op];
}

uint64_t fault_vfs_op_success(const FaultVfs *vfs, FaultOp op) {
    if (vfs == NULL || op < 0 || op >= FAULT_OP_COUNT) return 0;
    return vfs->op_success[op];
}

void fault_vfs_clear_log(FaultVfs *vfs) {
    if (vfs != NULL) vfs->log_count = 0;
}

size_t fault_vfs_log_count(const FaultVfs *vfs) {
    return (vfs != NULL) ? vfs->log_count : 0;
}

const FaultOpLogEntry *fault_vfs_log_at(const FaultVfs *vfs, size_t index) {
    if (vfs == NULL || index >= vfs->log_count) return NULL;
    return &vfs->log[index];
}

int fault_vfs_log_has(const FaultVfs *vfs, int op, const char *path,
                      int64_t offset, int64_t size, int64_t result) {
    char norm[FAULT_VFS_MAX_PATH];
    const char *want = NULL;
    size_t i;
    if (vfs == NULL) return 0;
    if (path != NULL) {
        if (make_norm(path, norm, sizeof(norm)) != OS_OK) return 0;
        want = norm;
    }
    for (i = 0; i < vfs->log_count; i++) {
        const FaultOpLogEntry *e = &vfs->log[i];
        if (op >= 0 && (int)e->op != op) continue;
        if (want != NULL && strcmp(e->path, want) != 0) continue;
        if (offset >= 0 && e->offset != offset) continue;
        if (size >= 0 && e->size != size) continue;
        if (result >= 0 && e->result != result) continue;
        return 1;
    }
    return 0;
}

void fault_vfs_dump_log(const FaultVfs *vfs) {
    size_t i;
    if (vfs == NULL) return;
    for (i = 0; i < vfs->log_count; i++) {
        const FaultOpLogEntry *e = &vfs->log[i];
        printf("[%zu] op=%d call=%llu path=%s off=%lld size=%lld flags=%d "
               "fault=%d result=%lld\n",
               i, (int)e->op, (unsigned long long)e->call_no, e->path,
               (long long)e->offset, (long long)e->size, e->flags,
               (int)e->fault, (long long)e->result);
    }
}
