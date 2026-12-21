#include "storage/mwal.h"

#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define MWAL_META_SIZE 1024
#define MWAL_META_MAGIC 0x4D57414C4D455441ULL /* MWALMETA */
#define MWAL_FORMAT_VER 2ULL

#if defined(_WIN32)
#define MWAL_PATH_SEP "\\"
#else
#define MWAL_PATH_SEP "/"
#endif

typedef struct mwal_meta_t
{
    uint64_t magic;
    uint64_t version;
    uint64_t log_start_offset;
    uint64_t log_end_offset;
    uint64_t log_file_pos;
    uint64_t log_file_size;
    uint64_t cksm_base_offset;
    uint64_t cksm_seed;
    uint64_t cksm;
    uint64_t cksm_meta;
} mwal_meta_t;

struct mwal_t
{
    const os_vfs* vfs;
    char* dir;
    char* prefix;
    mwal_meta_t meta;
    mwal_meta_t durable_meta;
    uint8_t* user_meta;
    os_file* meta_file;
    os_file* log_file;
    mwal_options_t options;
    char* ring_cache;
    uint64_t ring_cache_start_offset;
    uint64_t ring_cache_idx;
    time_t last_replay_time;
    int failed;
};

static uint32_t mwal_crc32_bytes(const void* data, size_t len)
{
    const uint8_t* bytes = (const uint8_t*)data;
    uint32_t crc = 0xFFFFFFFFu;
    size_t i;

    for (i = 0; i < len; i++) {
        int bit;
        crc ^= (uint32_t)bytes[i];
        for (bit = 0; bit < 8; bit++) {
            uint32_t mask = (uint32_t)-(int32_t)(crc & 1u);
            crc = (crc >> 1) ^ (0xEDB88320u & mask);
        }
    }
    return ~crc;
}

static uint64_t mwal_meta_cksm(const mwal_meta_t* meta)
{
    mwal_meta_t copy = *meta;
    copy.cksm_meta = 0ULL;
    return (uint64_t)mwal_crc32_bytes(&copy, sizeof(copy));
}

static int mwal_meta_verify(const mwal_meta_t* meta)
{
    if (meta == NULL) return MWAL_ERR_INVALID_ARG;
    if (meta->magic != MWAL_META_MAGIC) return MWAL_ERR_CORRUPT_META;
    if (meta->version != MWAL_FORMAT_VER) return MWAL_ERR_UNSUPPORTED_VER;
    if (meta->cksm_meta != mwal_meta_cksm(meta)) return MWAL_ERR_CORRUPT_META;
    return 0;
}

static char* mwal_dup_str(const char* s)
{
    size_t n;
    char* copy;
    if (s == NULL) return NULL;
    n = strlen(s) + 1;
    copy = (char*)malloc(n);
    if (copy != NULL) memcpy(copy, s, n);
    return copy;
}

static char* mwal_build_path(const char* dir, const char* prefix,
                             const char* kind)
{
    size_t n;
    char* path;

    n = strlen(dir) + strlen(kind) + 32;
    if (prefix != NULL) n += strlen(prefix);
    path = (char*)malloc(n);
    if (path == NULL) return NULL;
    if (prefix != NULL) {
        snprintf(path, n, "%s" MWAL_PATH_SEP "%s.mwal.%s", dir, prefix, kind);
    } else {
        snprintf(path, n, "%s" MWAL_PATH_SEP "mwal.%s", dir, kind);
    }
    return path;
}

static os_file* mwal_open_file(const os_vfs* vfs, const char* path, int flags,
                               int* out_rc)
{
    os_file* file;
    int rc;
    if (vfs == NULL || vfs->open == NULL || vfs->os_file_size == 0) {
        if (out_rc != NULL) *out_rc = OS_ERROR;
        return NULL;
    }
    file = (os_file*)calloc(1, (size_t)vfs->os_file_size);
    if (file == NULL) {
        if (out_rc != NULL) *out_rc = OS_NOMEM;
        return NULL;
    }
    rc = vfs->open(vfs, path, file, flags, NULL);
    if (rc != OS_OK) {
        free(file);
        if (out_rc != NULL) *out_rc = rc;
        return NULL;
    }
    if (out_rc != NULL) *out_rc = OS_OK;
    return file;
}

static void mwal_close_file(os_file* file)
{
    if (file == NULL) return;
    if (file->methods != NULL && file->methods->close != NULL) {
        (void)file->methods->close(file);
    }
    free(file);
}

static int mwal_read_exact(os_file* file, void* buf, int amount, int64_t off)
{
    int n = file->methods->read(file, buf, amount, off);
    if (n < 0) return n;
    if (n != amount) return MWAL_ERR_IO;
    return 0;
}

static int mwal_write_exact(os_file* file, const void* buf, int amount,
                            int64_t off)
{
    int n = file->methods->write(file, buf, amount, off);
    if (n < 0) return n;
    if (n != amount) return MWAL_ERR_IO;
    return 0;
}

/* Physical file position corresponding to logical offset in [start,end]. */
static uint64_t mwal_physical_pos(const mwal_t* wal, uint64_t logical)
{
    uint64_t max_size = wal->meta.log_file_size;
    uint64_t distance_from_end = wal->meta.log_end_offset - logical;
    if (distance_from_end == 0) return wal->meta.log_file_pos;
    if (wal->meta.log_file_pos >= distance_from_end) {
        return wal->meta.log_file_pos - distance_from_end;
    }
    return max_size - (distance_from_end - wal->meta.log_file_pos);
}

/* Reads logical bytes [offset, offset+len) into a freshly allocated buffer. */
static int mwal_read_logical(mwal_t* wal, uint64_t offset, uint64_t len,
                             uint8_t** out_buf)
{
    uint8_t* buf;
    uint64_t pos;
    uint64_t first_len;
    int rc;

    *out_buf = NULL;
    if (len == 0) {
        buf = (uint8_t*)malloc(1);
        if (buf == NULL) return MWAL_ERR_CALLOC_FAIL;
        *out_buf = buf;
        return 0;
    }
    if (len > (uint64_t)SIZE_MAX) return MWAL_ERR_INVALID_ARG;
    buf = (uint8_t*)malloc((size_t)len);
    if (buf == NULL) return MWAL_ERR_CALLOC_FAIL;
    pos = mwal_physical_pos(wal, offset);
    first_len = wal->meta.log_file_size - pos;
    if (first_len >= len) {
        rc = mwal_read_exact(wal->log_file, buf, (int)len, (int64_t)pos);
    } else {
        rc = mwal_read_exact(wal->log_file, buf, (int)first_len,
                             (int64_t)pos);
        if (rc == 0) {
            rc = mwal_read_exact(wal->log_file, buf + first_len,
                                 (int)(len - first_len), 0);
        }
    }
    if (rc != 0) {
        free(buf);
        return rc;
    }
    *out_buf = buf;
    return 0;
}

static int mwal_meta_store(mwal_t* wal, int do_sync)
{
    int rc;
    wal->meta.cksm_meta = mwal_meta_cksm(&wal->meta);
    rc = mwal_write_exact(wal->meta_file, &wal->meta,
                          (int)sizeof(wal->meta), 0);
    if (rc != 0) return -1;
    if (wal->options.user_meta_size > 0) {
        if ((uint64_t)wal->options.user_meta_size > (uint64_t)INT_MAX) {
            return -1;
        }
        rc = mwal_write_exact(wal->meta_file, wal->user_meta,
                              (int)wal->options.user_meta_size,
                              MWAL_META_SIZE);
        if (rc != 0) return -1;
    }
    if (do_sync) {
        rc = wal->meta_file->methods->sync(wal->meta_file, OS_SYNC_FULL);
        if (rc != OS_OK) return -1;
    }
    return 0;
}

static int mwal_verify_cksm(mwal_t* wal)
{
    uint64_t offset;
    uint64_t remaining;
    uint64_t cksm;
    uint8_t* chunk;

    if (wal->options.cksm_func == NULL) return 0;
    if (wal->meta.log_start_offset != wal->meta.cksm_base_offset) return 0;
    if (wal->meta.log_end_offset <= wal->meta.log_start_offset) return 0;

    cksm = wal->meta.cksm_seed;
    offset = wal->meta.log_start_offset;
    remaining = wal->meta.log_end_offset - wal->meta.log_start_offset;
    chunk = (uint8_t*)malloc(4096);
    if (chunk == NULL) return MWAL_ERR_CALLOC_FAIL;
    while (remaining > 0) {
        uint64_t n = (remaining > 4096) ? 4096 : remaining;
        uint8_t* read_buf = NULL;
        int rc = mwal_read_logical(wal, offset, n, &read_buf);
        if (rc != 0) {
            free(chunk);
            return rc;
        }
        cksm = wal->options.cksm_func(cksm, read_buf, n);
        free(read_buf);
        offset += n;
        remaining -= n;
    }
    free(chunk);
    if (cksm != wal->meta.cksm) return MWAL_ERR_CORRUPT_LOG;
    return 0;
}

mwal_options_t* mwal_options_create(void)
{
    mwal_options_t* options = (mwal_options_t*)calloc(1, sizeof(*options));
    if (options == NULL) return NULL;
    options->create_ifNotExist = 1;
    options->max_file_size = (size_t)1024 * 1024 * 1024;
    options->user_meta_size = 0;
    options->ring_cache_size = 0;
    return options;
}

void mwal_options_destroy(mwal_options_t* options)
{
    free(options);
}

int mwal_open_vfs(const os_vfs* vfs, const char* dir,
                  const mwal_options_t* options, mwal_t** out_wal)
{
    mwal_t* wal = NULL;
    mwal_options_t opts;
    char* meta_path = NULL;
    char* log_path = NULL;
    int rc = 0;
    int64_t meta_size = 0;
    int64_t log_size = 0;
    int fresh_meta = 0;
    int flags;
    int open_rc;

    if (out_wal != NULL) *out_wal = NULL;
    if (vfs == NULL || dir == NULL || options == NULL || out_wal == NULL) {
        return MWAL_ERR_INVALID_ARG;
    }
    if (options->max_file_size == 0 || options->max_file_size > (size_t)INT64_MAX ||
        options->max_file_size > (size_t)INT_MAX) {
        return MWAL_ERR_INVALID_ARG;
    }
    if (options->user_meta_size > (SIZE_MAX - MWAL_META_SIZE) ||
        (uint64_t)options->user_meta_size + MWAL_META_SIZE > (uint64_t)INT64_MAX) {
        return MWAL_ERR_INVALID_ARG;
    }
    opts = *options;

    wal = (mwal_t*)calloc(1, sizeof(*wal));
    if (wal == NULL) return MWAL_ERR_CALLOC_FAIL;
    wal->vfs = vfs;
    wal->options = opts;
    wal->options.log_prefix = NULL;
    wal->dir = mwal_dup_str(dir);
    if (wal->dir == NULL) {
        free(wal);
        return MWAL_ERR_CALLOC_FAIL;
    }
    if (opts.log_prefix != NULL) {
        wal->prefix = mwal_dup_str(opts.log_prefix);
        if (wal->prefix == NULL) {
            free(wal->dir);
            free(wal);
            return MWAL_ERR_CALLOC_FAIL;
        }
    }

    if (opts.user_meta_size > 0) {
        wal->user_meta = (uint8_t*)calloc(1, opts.user_meta_size);
        if (wal->user_meta == NULL) {
            free(wal->prefix);
            free(wal->dir);
            free(wal);
            return MWAL_ERR_CALLOC_FAIL;
        }
    }

    meta_path = mwal_build_path(dir, opts.log_prefix, "meta");
    log_path = mwal_build_path(dir, opts.log_prefix, "log");
    if (meta_path == NULL || log_path == NULL) {
        free(meta_path);
        free(log_path);
        free(wal->user_meta);
        free(wal->prefix);
        free(wal->dir);
        free(wal);
        return MWAL_ERR_CALLOC_FAIL;
    }

    flags = OS_OPEN_READWRITE;
    if (opts.create_ifNotExist) flags |= OS_OPEN_CREATE;
    wal->meta_file = mwal_open_file(vfs, meta_path, flags, &open_rc);
    if (wal->meta_file == NULL) {
        rc = (open_rc == OS_NOMEM) ? MWAL_ERR_CALLOC_FAIL
                                  : MWAL_ERR_META_OPEN_FAIL;
        goto fail;
    }
    if (wal->meta_file->methods->file_size(wal->meta_file, &meta_size) != OS_OK) {
        rc = MWAL_ERR_META_OPEN_FAIL;
        goto fail;
    }
    fresh_meta = (meta_size == 0);
    {
        int64_t want = (int64_t)MWAL_META_SIZE + (int64_t)opts.user_meta_size;
        if (meta_size > 0 && meta_size < want) {
            /* Truncated metadata is corruption on open; never grow it back. */
            rc = MWAL_ERR_CORRUPT_META;
            goto fail;
        }
        if (fresh_meta && !opts.create_ifNotExist) {
            rc = MWAL_ERR_META_OPEN_FAIL;
            goto fail;
        }
        if (fresh_meta) {
            if (wal->meta_file->methods->truncate(wal->meta_file, want) != OS_OK) {
                rc = MWAL_ERR_META_OPEN_FAIL;
                goto fail;
            }
        }
    }

    if (fresh_meta) {
        memset(&wal->meta, 0, sizeof(wal->meta));
        wal->meta.magic = MWAL_META_MAGIC;
        wal->meta.version = MWAL_FORMAT_VER;
        wal->meta.log_file_size = (uint64_t)opts.max_file_size;
    } else {
        rc = mwal_read_exact(wal->meta_file, &wal->meta,
                             (int)sizeof(wal->meta), 0);
        if (rc != 0) {
            rc = MWAL_ERR_META_OPEN_FAIL;
            goto fail;
        }
        rc = mwal_meta_verify(&wal->meta);
        if (rc < 0) goto fail;
        if (opts.user_meta_size > 0) {
            rc = mwal_read_exact(wal->meta_file, wal->user_meta,
                                 (int)opts.user_meta_size, MWAL_META_SIZE);
            if (rc != 0) {
                rc = MWAL_ERR_META_OPEN_FAIL;
                goto fail;
            }
        }
    }

    flags = OS_OPEN_READWRITE;
    if (opts.create_ifNotExist) flags |= OS_OPEN_CREATE;
    wal->log_file = mwal_open_file(vfs, log_path, flags, &open_rc);
    if (wal->log_file == NULL) {
        rc = (open_rc == OS_NOMEM) ? MWAL_ERR_CALLOC_FAIL
                                  : MWAL_ERR_LOG_OPEN_FAIL;
        goto fail;
    }
    if (wal->log_file->methods->file_size(wal->log_file, &log_size) != OS_OK) {
        rc = MWAL_ERR_LOG_OPEN_FAIL;
        goto fail;
    }

    if (fresh_meta) {
        if (log_size < (int64_t)opts.max_file_size) {
            if (wal->log_file->methods->truncate(wal->log_file,
                                                (int64_t)opts.max_file_size) != OS_OK) {
                rc = MWAL_ERR_LOG_OPEN_FAIL;
                goto fail;
            }
        }
        if (mwal_meta_store(wal, 0) != 0) {
            rc = MWAL_ERR_META_OPEN_FAIL;
            goto fail;
        }
        wal->durable_meta = wal->meta;
    } else {
        uint64_t max_size;
        if (wal->meta.log_file_size != (uint64_t)opts.max_file_size) {
            rc = MWAL_ERR_MISMATCH_LOG_SIZE;
            goto fail;
        }
        max_size = wal->meta.log_file_size;
        if (wal->meta.log_start_offset > wal->meta.log_end_offset ||
            wal->meta.log_end_offset - wal->meta.log_start_offset > max_size ||
            wal->meta.log_file_pos >= max_size) {
            rc = MWAL_ERR_CORRUPT_META;
            goto fail;
        }
        if ((uint64_t)log_size < max_size) {
            rc = MWAL_ERR_MISMATCH_LOG_SIZE;
            goto fail;
        }
        rc = mwal_verify_cksm(wal);
        if (rc < 0) goto fail;
        wal->durable_meta = wal->meta;
    }

    if (opts.ring_cache_size > 0) {
        if (opts.ring_cache_size > (size_t)SIZE_MAX) {
            rc = MWAL_ERR_INVALID_ARG;
            goto fail;
        }
        wal->ring_cache = (char*)calloc(1, opts.ring_cache_size);
        if (wal->ring_cache == NULL) {
            rc = MWAL_ERR_CALLOC_FAIL;
            goto fail;
        }
        wal->ring_cache_idx = 0;
        wal->ring_cache_start_offset = wal->meta.log_end_offset;
    }

    free(meta_path);
    free(log_path);
    *out_wal = wal;
    return 0;

fail:
    free(meta_path);
    free(log_path);
    mwal_close_file(wal->log_file);
    mwal_close_file(wal->meta_file);
    free(wal->ring_cache);
    free(wal->user_meta);
    free(wal->prefix);
    free(wal->dir);
    free(wal);
    return rc;
}

int mwal_open(const char* dir, const mwal_options_t* options, mwal_t** wal)
{
    return mwal_open_vfs(os_default_vfs(), dir, options, wal);
}

void* mwal_user_meta(mwal_t* wal)
{
    if (wal == NULL || wal->options.user_meta_size == 0) return NULL;
    return wal->user_meta;
}

int mwal_append(mwal_t* wal, const void* log, size_t loglen)
{
    const char* p = (const char*)log;
    size_t write_len = loglen;
    int rc;

    if (wal == NULL || wal->log_file == NULL ||
        (log == NULL && loglen > 0)) {
        return MWAL_ERR_INVALID_ARG;
    }
    if (wal->failed) return MWAL_ERR_FAILED;
    if (loglen == 0) return 0;
    if (wal->options.max_file_size == 0) return MWAL_ERR_INVALID_ARG;
    rc = mwal_meta_verify(&wal->meta);
    if (rc < 0) return rc;
    if (wal->options.disallow_overwrite) {
        uint64_t max_size = wal->meta.log_file_size;
        uint64_t retained = wal->meta.log_end_offset -
                            wal->meta.log_start_offset;
        if (retained > max_size) return MWAL_ERR_CORRUPT_META;
        if ((uint64_t)loglen > max_size - retained) return MWAL_ERR_FULL;
    }

    while (write_len > 0) {
        uint64_t max_size = wal->meta.log_file_size;
        uint64_t thislen = max_size - wal->meta.log_file_pos;
        size_t chunk;
        int written;
        size_t n;
        if ((uint64_t)thislen > write_len) thislen = write_len;
        chunk = (thislen > (uint64_t)INT_MAX) ? (size_t)INT_MAX : (size_t)thislen;
        written = wal->log_file->methods->write(wal->log_file, p,
                                                (int)chunk,
                                                (int64_t)wal->meta.log_file_pos);
        if (written <= 0) {
            /* Do not roll back offsets/size: bytes may already be on disk and
             * the LSN/offset must never be reused in this session. */
            wal->failed = 1;
            return (written < 0) ? written : MWAL_ERR_IO;
        }
        n = (size_t)written;
        wal->meta.log_file_pos += n;
        if (wal->meta.log_file_pos == max_size) {
            wal->meta.log_file_pos = 0;
        }
        write_len -= n;
        p += n;
    }

    wal->meta.log_end_offset += loglen;
    if (wal->meta.log_end_offset - wal->meta.log_start_offset >=
        wal->meta.log_file_size) {
        wal->meta.log_start_offset =
            wal->meta.log_end_offset - wal->meta.log_file_size;
    }
    if (wal->options.cksm_func != NULL) {
        wal->meta.cksm = wal->options.cksm_func(wal->meta.cksm,
                                                (const unsigned char*)log,
                                                loglen);
    }
    if (wal->ring_cache != NULL) {
        size_t len = loglen;
        p = (const char*)log;
        while (len > 0) {
            size_t thislen = wal->options.ring_cache_size - (size_t)wal->ring_cache_idx;
            if (thislen > len) thislen = len;
            memcpy(wal->ring_cache + wal->ring_cache_idx, p, thislen);
            wal->ring_cache_idx += thislen;
            if (wal->ring_cache_idx == wal->options.ring_cache_size) {
                wal->ring_cache_idx = 0;
            }
            len -= thislen;
            p += thislen;
        }
        if (wal->meta.log_end_offset - wal->ring_cache_start_offset >=
            wal->options.ring_cache_size) {
            wal->ring_cache_start_offset =
                wal->meta.log_end_offset - wal->options.ring_cache_size;
        }
    }
    wal->meta.cksm_meta = mwal_meta_cksm(&wal->meta);
    return 0;
}

int mwal_sync_meta(mwal_t* wal)
{
    int rc;
    if (wal == NULL || wal->meta_file == NULL) return MWAL_ERR_INVALID_ARG;
    if (wal->failed) return MWAL_ERR_FAILED;
    rc = mwal_meta_store(wal, 1);
    if (rc != 0) {
        /* Never roll back in-memory offsets after a failed sync. */
        wal->failed = 1;
        return MWAL_ERR_IO;
    }
    wal->durable_meta = wal->meta;
    return 0;
}

int mwal_sync(mwal_t* wal)
{
    int rc;
    if (wal == NULL || wal->log_file == NULL || wal->meta_file == NULL) {
        return MWAL_ERR_INVALID_ARG;
    }
    if (wal->failed) return MWAL_ERR_FAILED;
    rc = wal->log_file->methods->sync(wal->log_file, OS_SYNC_FULL);
    if (rc != OS_OK) {
        wal->failed = 1;
        return MWAL_ERR_IO;
    }
    rc = mwal_meta_store(wal, 1);
    if (rc != 0) {
        wal->failed = 1;
        return MWAL_ERR_IO;
    }
    wal->durable_meta = wal->meta;
    return 0;
}

static int mwal_replay_run(const uint8_t* run, size_t len,
                           mwal_replay_logfunc func, void* data)
{
    size_t pos = 0;
    while (pos < len) {
        size_t got = func(run + pos, len - pos, data);
        if (got > len - pos) return MWAL_ERR_INVALID_ARG;
        if (got == 0) return MWAL_ERR_IO;
        pos += got;
    }
    return 0;
}

int mwal_replay(mwal_t* wal, size_t offset, int64_t limit_len,
                mwal_replay_logfunc func, void* data)
{
    uint64_t total;
    uint64_t max_size;
    uint64_t pos;
    int rc;

    if (wal == NULL || wal->log_file == NULL || func == NULL) {
        return MWAL_ERR_INVALID_ARG;
    }
    rc = mwal_meta_verify(&wal->meta);
    if (rc < 0) return rc;
    if (offset < wal->meta.log_start_offset ||
        offset > wal->meta.log_end_offset) {
        return MWAL_ERR_INVALID_OFFSET;
    }
    rc = mwal_verify_cksm(wal);
    if (rc < 0) return rc;
    wal->last_replay_time = time(NULL);

    total = wal->meta.log_end_offset - offset;
    if (limit_len >= 0 && (uint64_t)limit_len < total) {
        total = (uint64_t)limit_len;
    }
    if (total == 0) return 0;

    if (wal->ring_cache != NULL &&
        offset >= wal->ring_cache_start_offset &&
        wal->meta.log_end_offset - offset <= wal->options.ring_cache_size) {
        size_t cache_size = wal->options.ring_cache_size;
        size_t distance = (size_t)(wal->meta.log_end_offset - offset);
        size_t idx = (wal->ring_cache_idx + cache_size - (distance % cache_size)) %
                     cache_size;
        if ((uint64_t)idx + total <= cache_size) {
            return mwal_replay_run((const uint8_t*)wal->ring_cache + idx,
                                   (size_t)total, func, data);
        } else {
            size_t first = cache_size - idx;
            rc = mwal_replay_run((const uint8_t*)wal->ring_cache + idx,
                                 first, func, data);
            if (rc != 0) return rc;
            return mwal_replay_run((const uint8_t*)wal->ring_cache,
                                   (size_t)total - first, func, data);
        }
    }

    max_size = wal->meta.log_file_size;
    pos = mwal_physical_pos(wal, offset);
    if (pos + total <= max_size) {
        uint8_t* buf = NULL;
        rc = mwal_read_logical(wal, offset, total, &buf);
        if (rc != 0) return rc;
        rc = mwal_replay_run(buf, (size_t)total, func, data);
        free(buf);
        return rc;
    } else {
        uint64_t first = max_size - pos;
        uint8_t* buf1 = NULL;
        uint8_t* buf2 = NULL;
        rc = mwal_read_logical(wal, offset, first, &buf1);
        if (rc != 0) return rc;
        rc = mwal_replay_run(buf1, (size_t)first, func, data);
        free(buf1);
        if (rc != 0) return rc;
        rc = mwal_read_logical(wal, offset + first, total - first, &buf2);
        if (rc != 0) return rc;
        rc = mwal_replay_run(buf2, (size_t)(total - first), func, data);
        free(buf2);
        return rc;
    }
}

int mwal_clear_replay_cache(mwal_t* wal)
{
    if (wal == NULL) return MWAL_ERR_INVALID_ARG;
    return 0;
}

int mwal_reset(mwal_t* wal, size_t offset, uint64_t cksm)
{
    if (wal == NULL) return MWAL_ERR_INVALID_ARG;
    if (wal->failed) return MWAL_ERR_FAILED;
    (void)mwal_clear_replay_cache(wal);
    wal->meta.log_start_offset = (uint64_t)offset;
    wal->meta.log_end_offset = (uint64_t)offset;
    wal->meta.log_file_pos = 0;
    wal->meta.cksm_base_offset = (uint64_t)offset;
    wal->meta.cksm_seed = cksm;
    wal->meta.cksm = cksm;
    if (wal->ring_cache != NULL) {
        wal->ring_cache_start_offset = (uint64_t)offset;
        wal->ring_cache_idx = 0;
    }
    wal->meta.cksm_meta = mwal_meta_cksm(&wal->meta);
    return 0;
}

int mwal_reclaim_prefix(mwal_t* wal, size_t new_start_offset)
{
    uint64_t new_start = (uint64_t)new_start_offset;
    uint64_t cksm = 0;

    if (wal == NULL) return MWAL_ERR_INVALID_ARG;
    if (wal->failed) return MWAL_ERR_FAILED;
    if (wal->log_file == NULL || wal->meta_file == NULL) {
        return MWAL_ERR_INVALID_ARG;
    }
    if (mwal_meta_verify(&wal->meta) < 0) return MWAL_ERR_CORRUPT_META;
    if (new_start < wal->meta.log_start_offset ||
        new_start > wal->meta.log_end_offset) {
        return MWAL_ERR_INVALID_OFFSET;
    }
    if (new_start == wal->meta.log_start_offset) return 0;

    if (wal->options.cksm_func != NULL) {
        uint64_t offset = new_start;
        cksm = wal->meta.cksm_seed;
        while (offset < wal->meta.log_end_offset) {
            uint64_t n = wal->meta.log_end_offset - offset;
            uint8_t* buf = NULL;
            int rc;
            if (n > 4096) n = 4096;
            rc = mwal_read_logical(wal, offset, n, &buf);
            if (rc != 0) return rc;
            cksm = wal->options.cksm_func(cksm, buf, n);
            free(buf);
            offset += n;
        }
    }

    /* Retained log bytes must be durable before metadata drops the prefix or
     * any later append can overwrite the reclaimed region. */
    if (wal->log_file->methods->sync(wal->log_file, OS_SYNC_FULL) != OS_OK) {
        wal->failed = 1;
        return MWAL_ERR_IO;
    }

    wal->meta.log_start_offset = new_start;
    if (wal->options.cksm_func != NULL) {
        wal->meta.cksm_base_offset = new_start;
        wal->meta.cksm = cksm;
    }
    if (wal->ring_cache != NULL &&
        wal->ring_cache_start_offset < new_start) {
        wal->ring_cache_start_offset = new_start;
    }
    wal->meta.cksm_meta = mwal_meta_cksm(&wal->meta);

    if (mwal_meta_store(wal, 1) != 0) {
        wal->failed = 1;
        return MWAL_ERR_IO;
    }
    wal->durable_meta = wal->meta;
    return 0;
}

int mwal_trim_tail(mwal_t* wal, size_t new_end_offset)
{
    uint64_t new_end = (uint64_t)new_end_offset;
    uint64_t new_pos;
    uint64_t cksm = 0;

    if (wal == NULL) return MWAL_ERR_INVALID_ARG;
    if (wal->failed) return MWAL_ERR_FAILED;
    if (mwal_meta_verify(&wal->meta) < 0) return MWAL_ERR_CORRUPT_META;
    if (new_end < wal->meta.log_start_offset ||
        new_end > wal->meta.log_end_offset) {
        return MWAL_ERR_INVALID_OFFSET;
    }
    if (new_end == wal->meta.log_end_offset) return 0;

    if (wal->options.cksm_func != NULL) {
        uint64_t offset = wal->meta.log_start_offset;
        cksm = wal->meta.cksm_seed;
        while (offset < new_end) {
            uint64_t n = new_end - offset;
            uint8_t* buf = NULL;
            int rc;
            if (n > 4096) n = 4096;
            rc = mwal_read_logical(wal, offset, n, &buf);
            if (rc != 0) return rc;
            cksm = wal->options.cksm_func(cksm, buf, n);
            free(buf);
            offset += n;
        }
    }

    new_pos = mwal_physical_pos(wal, new_end);
    wal->meta.log_end_offset = new_end;
    wal->meta.log_file_pos = new_pos;
    if (wal->options.cksm_func != NULL) {
        wal->meta.cksm_base_offset = wal->meta.log_start_offset;
        wal->meta.cksm = cksm;
    }
    if (wal->ring_cache != NULL) {
        wal->ring_cache_start_offset = new_end;
        wal->ring_cache_idx = 0;
    }
    wal->meta.cksm_meta = mwal_meta_cksm(&wal->meta);
    return 0;
}

uint64_t mwal_cksm(mwal_t* wal)
{
    return (wal != NULL) ? wal->meta.cksm : 0;
}

size_t mwal_start_offset(mwal_t* wal)
{
    return (wal != NULL) ? (size_t)wal->meta.log_start_offset : 0;
}

size_t mwal_end_offset(mwal_t* wal)
{
    return (wal != NULL) ? (size_t)wal->meta.log_end_offset : 0;
}

int mwal_close(mwal_t* wal)
{
    if (wal == NULL) return -1;
    mwal_close_file(wal->log_file);
    mwal_close_file(wal->meta_file);
    free(wal->ring_cache);
    free(wal->user_meta);
    free(wal->prefix);
    free(wal->dir);
    free(wal);
    return 0;
}

int mwal_dump_ring_cache(mwal_t* wal, const char* file)
{
    os_file* out;
    int rc;
    int r_off = 0;

    if (wal == NULL || wal->ring_cache == NULL || file == NULL) return -1;
    out = mwal_open_file(wal->vfs, file,
                         OS_OPEN_CREATE | OS_OPEN_READWRITE, &rc);
    if (out == NULL) return -1;
    if (out->methods->truncate(out, 0) != OS_OK) {
        mwal_close_file(out);
        return -1;
    }
    if (wal->options.ring_cache_size > 0) {
        size_t remaining = wal->options.ring_cache_size;
        const char* p = wal->ring_cache;
        while (remaining > 0) {
            int chunk = (remaining > (size_t)INT_MAX)
                            ? INT_MAX
                            : (int)remaining;
            int written = out->methods->write(out, p, chunk, r_off);
            if (written <= 0) {
                mwal_close_file(out);
                return -1;
            }
            p += written;
            r_off += written;
            remaining -= (size_t)written;
        }
    }
    if (out->methods->close(out) != OS_OK) {
        free(out);
        return -1;
    }
    free(out);
    return 0;
}
