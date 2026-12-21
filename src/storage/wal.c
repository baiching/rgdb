#include "storage/wal.h"

#include "storage/mwal.h"

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define WAL_VERSION WAL_FORMAT_VERSION
#define WAL_HEADER_SIZE WAL_RECORD_HEADER_SIZE
#define WAL_TRAILER_SIZE WAL_RECORD_TRAILER_SIZE
#define WAL_RING_SIZE (16u * 1024u * 1024u)

#if defined(_WIN32)
#define WAL_PATH_SEP '\\'
#else
#define WAL_PATH_SEP '/'
#endif

struct Wal {
    const os_vfs *vfs;
    mwal_t *mwal;
    size_t page_size;
    uint64_t size;
    uint64_t latest_lsn;
    uint64_t durable_lsn;
    uint64_t highest_lsn_seen;
    int pending;
    uint64_t pending_end_size;
    uint64_t pending_lsn;
    int fatal;
};

static void put_u16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
}

static uint16_t get_u16(const uint8_t *p) {
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static void put_u32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static uint32_t get_u32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void put_u64(uint8_t *p, uint64_t v) {
    int i;
    for (i = 0; i < 8; i++) p[i] = (uint8_t)(v >> (8 * i));
}

static uint64_t get_u64(const uint8_t *p) {
    uint64_t v = 0;
    int i;
    for (i = 0; i < 8; i++) v |= (uint64_t)p[i] << (8 * i);
    return v;
}

/*
 * CRC32C (Castagnoli, reflected polynomial 0x82F63B78) using a nibble table.
 * This is a standard checksum, independent of native struct layout.
 */
static const uint32_t wal_crc32c_nibble[16] = {
    0x00000000u, 0x105EC76Fu, 0x20BD8EDEu, 0x30E349B1u,
    0x417B1DBCu, 0x5125DAD3u, 0x61C69362u, 0x7198540Du,
    0x82F63B78u, 0x92A8FC17u, 0xA24BB5A6u, 0xB21572C9u,
    0xC38D26C4u, 0xD3D3E1ABu, 0xE330A81Au, 0xF36E6F75u
};

static uint32_t crc32c_update(uint32_t crc, const uint8_t *buf, size_t len) {
    size_t i;
    for (i = 0; i < len; i++) {
        crc ^= (uint32_t)buf[i];
        crc = (crc >> 4) ^ wal_crc32c_nibble[crc & 0x0Fu];
        crc = (crc >> 4) ^ wal_crc32c_nibble[crc & 0x0Fu];
    }
    return crc;
}

static uint32_t record_checksum(const uint8_t *buf, size_t len) {
    return ~crc32c_update(0xFFFFFFFFu, buf, len);
}

static int wal_err_from_mwal(int rc) {
    if (rc == 0) return OS_OK;
    switch (rc) {
        case MWAL_ERR_CALLOC_FAIL: return OS_NOMEM;
        case MWAL_ERR_INVALID_ARG: return OS_INVAL;
        case MWAL_ERR_INVALID_OFFSET: return OS_INVAL;
        case MWAL_ERR_META_OPEN_FAIL: return OS_CANTOPEN;
        case MWAL_ERR_LOG_OPEN_FAIL: return OS_CANTOPEN;
        case MWAL_ERR_MISMATCH_LOG_SIZE: return WAL_ERR_CORRUPT;
        case MWAL_ERR_CORRUPT_META: return WAL_ERR_CORRUPT;
        case MWAL_ERR_UNSUPPORTED_VER: return WAL_ERR_CORRUPT;
        case MWAL_ERR_CORRUPT_LOG: return WAL_ERR_CORRUPT;
        case MWAL_ERR_FAILED: return WAL_ERR_FATAL;
        case MWAL_ERR_FULL: return WAL_ERR_FULL;
        case MWAL_ERR_IO: return OS_IOERR;
        default:
            if (rc <= OS_OK && rc > -100) return rc;
            return OS_IOERR;
    }
}

static char* dup_slice(const char* s, size_t n) {
    char* out = (char*)malloc(n + 1);
    if (out == NULL) return NULL;
    memcpy(out, s, n);
    out[n] = '\0';
    return out;
}

static int split_wal_path(const char* path, char** out_dir, char** out_prefix) {
    const char* last_sep = NULL;
    size_t i;
    *out_dir = NULL;
    *out_prefix = NULL;
    if (path == NULL || path[0] == '\0') return OS_INVAL;
    for (i = 0; path[i] != '\0'; i++) {
        if (path[i] == '/' || path[i] == '\\') last_sep = path + i;
    }
    if (last_sep == NULL) {
        *out_dir = dup_slice(".", 1);
        *out_prefix = dup_slice(path, strlen(path));
    } else {
        size_t dir_len = (size_t)(last_sep - path);
        if (dir_len == 0) {
            *out_dir = dup_slice(path, 1);
        } else {
            *out_dir = dup_slice(path, dir_len);
        }
        *out_prefix = dup_slice(last_sep + 1, strlen(last_sep + 1));
    }
    if (*out_dir == NULL || *out_prefix == NULL || (*out_prefix)[0] == '\0') {
        free(*out_dir);
        free(*out_prefix);
        *out_dir = NULL;
        *out_prefix = NULL;
        return OS_NOMEM;
    }
    return OS_OK;
}

static char* build_mwal_path(const char* dir, const char* prefix,
                             const char* kind) {
    size_t n = strlen(dir) + strlen(prefix) + strlen(kind) + 32;
    char* path = (char*)malloc(n);
    if (path == NULL) return NULL;
    snprintf(path, n, "%s%c%s.mwal.%s", dir, WAL_PATH_SEP, prefix, kind);
    return path;
}

typedef struct WalRecordInfo {
    size_t record_len;
    uint64_t lsn;
    uint64_t txn_id;
    uint32_t page_count;
    const uint8_t *payload;
} WalRecordInfo;

typedef enum WalParseResult {
    WAL_PARSE_OK = 0,
    WAL_PARSE_TORN = 1,
    WAL_PARSE_CORRUPT = 2
} WalParseResult;

/* Largest page id whose byte offset page_id * page_size fits in int64. */
static uint64_t wal_max_page_id(size_t page_size) {
    if (page_size == 0) return 0;
    return (uint64_t)(INT64_MAX / (int64_t)page_size);
}

static int cmp_u64(const void *a, const void *b) {
    uint64_t va = *(const uint64_t *)a;
    uint64_t vb = *(const uint64_t *)b;
    if (va < vb) return -1;
    if (va > vb) return 1;
    return 0;
}

/* Validates page ids as unique and addressable. page_id 0 is the pager meta
 * page and is therefore valid. Returns 1 if valid, 0 otherwise. */
static int validate_page_id_array(const uint64_t *ids, uint32_t count,
                                  size_t page_size) {
    uint64_t max_id = wal_max_page_id(page_size);
    uint64_t *copy;
    uint32_t i;
    int ok = 1;

    if (count == 0) return 0;
    if (count == 1) return ids[0] <= max_id;
    if ((uint64_t)count > (uint64_t)SIZE_MAX / sizeof(uint64_t)) return 0;
    copy = (uint64_t *)malloc((size_t)count * sizeof(uint64_t));
    if (copy == NULL) return 0;
    for (i = 0; i < count; i++) {
        if (ids[i] > max_id) {
            ok = 0;
            break;
        }
        copy[i] = ids[i];
    }
    if (ok) {
        qsort(copy, count, sizeof(uint64_t), cmp_u64);
        for (i = 1; i < count; i++) {
            if (copy[i] == copy[i - 1]) {
                ok = 0;
                break;
            }
        }
    }
    free(copy);
    return ok;
}

static int validate_payload_page_ids(const uint8_t *payload, uint32_t count,
                                     size_t page_size) {
    uint64_t max_id = wal_max_page_id(page_size);
    uint64_t *ids;
    uint32_t i;
    size_t stride = page_size + 8u;
    int ok = 1;

    if (count == 0) return 0;
    if ((uint64_t)count > (uint64_t)SIZE_MAX / sizeof(uint64_t)) return 0;
    ids = (uint64_t *)malloc((size_t)count * sizeof(uint64_t));
    if (ids == NULL) return 0;
    for (i = 0; i < count; i++) {
        uint64_t id = get_u64(payload + (size_t)i * stride);
        if (id > max_id) {
            ok = 0;
            break;
        }
        ids[i] = id;
    }
    if (ok && count > 1) {
        qsort(ids, count, sizeof(uint64_t), cmp_u64);
        for (i = 1; i < count; i++) {
            if (ids[i] == ids[i - 1]) {
                ok = 0;
                break;
            }
        }
    }
    free(ids);
    return ok;
}

static WalParseResult parse_record(const uint8_t *buf, size_t avail,
                                   size_t expected_page_size,
                                   WalRecordInfo *out, const char **why) {
    uint32_t magic;
    uint16_t version;
    uint16_t type;
    uint64_t txn_id;
    uint64_t lsn;
    uint32_t count;
    uint32_t page_size32;
    uint64_t payload_len;
    uint64_t record_len;
    uint64_t unit;
    uint32_t stored_crc;
    uint32_t calc_crc;

    if (why != NULL) *why = "";
    if (avail < WAL_HEADER_SIZE) {
        if (why != NULL) *why = "incomplete record header";
        return WAL_PARSE_TORN;
    }
    magic = get_u32(buf + 0);
    version = get_u16(buf + 4);
    type = get_u16(buf + 6);
    if (magic != WAL_RECORD_MAGIC) {
        if (why != NULL) *why = "bad record magic";
        return WAL_PARSE_CORRUPT;
    }
    if (version != WAL_VERSION) {
        if (why != NULL) *why = "unsupported format version";
        return WAL_PARSE_CORRUPT;
    }
    if (type != WAL_RECORD_TYPE_COMMIT) {
        if (why != NULL) *why = "unknown record type";
        return WAL_PARSE_CORRUPT;
    }
    txn_id = get_u64(buf + 8);
    lsn = get_u64(buf + 16);
    count = get_u32(buf + 24);
    page_size32 = get_u32(buf + 28);
    payload_len = get_u64(buf + 32);
    record_len = get_u64(buf + 40);
    if (lsn == 0 || txn_id == 0) {
        if (why != NULL) *why = "invalid transaction id or LSN";
        return WAL_PARSE_CORRUPT;
    }
    if ((uint64_t)page_size32 != (uint64_t)expected_page_size) {
        if (why != NULL) *why = "page size mismatch";
        return WAL_PARSE_CORRUPT;
    }
    if (count == 0) {
        if (why != NULL) *why = "zero page count";
        return WAL_PARSE_CORRUPT;
    }
    unit = (uint64_t)expected_page_size + 8u;
    if (unit == 0 ||
        (uint64_t)count > (UINT64_MAX - WAL_HEADER_SIZE - WAL_TRAILER_SIZE) /
                             unit) {
        if (why != NULL) *why = "page count overflow";
        return WAL_PARSE_CORRUPT;
    }
    if (payload_len != (uint64_t)count * unit) {
        if (why != NULL) *why = "payload length mismatch";
        return WAL_PARSE_CORRUPT;
    }
    if (record_len !=
        (uint64_t)WAL_HEADER_SIZE + payload_len + (uint64_t)WAL_TRAILER_SIZE) {
        if (why != NULL) *why = "record length mismatch";
        return WAL_PARSE_CORRUPT;
    }
    if (record_len > (uint64_t)WAL_RING_SIZE) {
        if (why != NULL) *why = "record exceeds WAL capacity";
        return WAL_PARSE_CORRUPT;
    }
    if (record_len > (uint64_t)avail) {
        if (why != NULL) *why = "incomplete record payload";
        return WAL_PARSE_TORN;
    }
    if (get_u32(buf + (size_t)record_len - 4) != WAL_TRAILER_MAGIC) {
        if (why != NULL) *why = "bad trailer magic";
        return WAL_PARSE_CORRUPT;
    }
    stored_crc = get_u32(buf + (size_t)record_len - 8);
    calc_crc = record_checksum(buf, (size_t)record_len - 8);
    if (stored_crc != calc_crc) {
        if (why != NULL) *why = "record checksum mismatch";
        return WAL_PARSE_CORRUPT;
    }
    if (out != NULL) {
        out->record_len = (size_t)record_len;
        out->lsn = lsn;
        out->txn_id = txn_id;
        out->page_count = count;
        out->payload = buf + WAL_HEADER_SIZE;
    }
    return WAL_PARSE_OK;
}

/* Recover an attempted LSN from an incomplete final record when the header
 * prefix through the LSN field is present and plausible. The record is NOT
 * committed; this only raises the LSN high-water mark so an attempted LSN is
 * never reused. */
static int torn_tail_lsn(const uint8_t *buf, size_t avail, size_t page_size,
                         uint64_t *out_lsn) {
    uint64_t txn_id;
    uint64_t lsn;
    if (avail < 24) return 0;
    if (get_u32(buf + 0) != WAL_RECORD_MAGIC) return 0;
    if (get_u16(buf + 4) != (uint16_t)WAL_VERSION) return 0;
    if (get_u16(buf + 6) != (uint16_t)WAL_RECORD_TYPE_COMMIT) return 0;
    txn_id = get_u64(buf + 8);
    lsn = get_u64(buf + 16);
    if (txn_id == 0 || lsn == 0) return 0;
    if (avail >= 32) {
        uint32_t count = get_u32(buf + 24);
        uint32_t page_size32 = get_u32(buf + 28);
        if (count == 0 || (uint64_t)page_size32 != (uint64_t)page_size) {
            return 0;
        }
    }
    *out_lsn = lsn;
    return 1;
}

typedef struct WalScan {
    size_t valid_len;
    uint64_t latest_lsn;
    uint64_t highest_lsn;
    uint64_t record_count;
    int torn;
} WalScan;

static int wal_scan(const uint8_t *data, size_t len, size_t page_size,
                    WalScan *out) {
    size_t pos = 0;
    uint64_t prev_lsn = 0;
    uint64_t records = 0;

    out->valid_len = 0;
    out->latest_lsn = 0;
    out->highest_lsn = 0;
    out->record_count = 0;
    out->torn = 0;

    while (pos < len) {
        WalRecordInfo info;
        const char *why = "";
        WalParseResult pr = parse_record(data + pos, len - pos, page_size,
                                         &info, &why);
        if (pr == WAL_PARSE_TORN) {
            uint64_t torn_lsn = 0;
            out->torn = 1;
            out->valid_len = pos;
            out->latest_lsn = prev_lsn;
            out->highest_lsn = prev_lsn;
            if (torn_tail_lsn(data + pos, len - pos, page_size, &torn_lsn) &&
                torn_lsn > out->highest_lsn) {
                out->highest_lsn = torn_lsn;
            }
            out->record_count = records;
            return OS_OK;
        }
        if (pr != WAL_PARSE_OK) {
            fprintf(stderr,
                    "wal: corruption at offset %llu (prev lsn %llu): %s\n",
                    (unsigned long long)pos, (unsigned long long)prev_lsn,
                    why);
            return WAL_ERR_CORRUPT;
        }
        if (info.lsn <= prev_lsn) {
            fprintf(stderr,
                    "wal: invalid LSN ordering at offset %llu: lsn %llu "
                    "after %llu\n",
                    (unsigned long long)pos,
                    (unsigned long long)info.lsn,
                    (unsigned long long)prev_lsn);
            return WAL_ERR_CORRUPT;
        }
        if (!validate_payload_page_ids(info.payload, info.page_count,
                                       page_size)) {
            fprintf(stderr,
                    "wal: invalid or duplicate page ids at offset %llu "
                    "(lsn %llu)\n",
                    (unsigned long long)pos,
                    (unsigned long long)info.lsn);
            return WAL_ERR_CORRUPT;
        }
        prev_lsn = info.lsn;
        records++;
        pos += info.record_len;
    }
    out->valid_len = pos;
    out->latest_lsn = prev_lsn;
    out->highest_lsn = prev_lsn;
    out->record_count = records;
    out->torn = 0;
    return OS_OK;
}

typedef struct ByteBuf {
    uint8_t *data;
    size_t len;
    size_t cap;
    int err;
} ByteBuf;

static int bytebuf_append(ByteBuf* b, const uint8_t* data, size_t len) {
    if (b->len + len > b->cap) {
        size_t new_cap = (b->cap == 0) ? 4096 : b->cap;
        uint8_t* p;
        while (new_cap < b->len + len) {
            if (new_cap > SIZE_MAX / 2) return OS_NOMEM;
            new_cap *= 2;
        }
        p = (uint8_t*)realloc(b->data, new_cap);
        if (p == NULL) return OS_NOMEM;
        b->data = p;
        b->cap = new_cap;
    }
    memcpy(b->data + b->len, data, len);
    b->len += len;
    return OS_OK;
}

static size_t collect_cb(const void* log, size_t loglen, void* data) {
    ByteBuf* b = (ByteBuf*)data;
    if (b->err != OS_OK) return 0;
    b->err = bytebuf_append(b, (const uint8_t*)log, loglen);
    if (b->err != OS_OK) return 0;
    return loglen;
}

static int read_all_mwal(Wal* wal, ByteBuf* out) {
    size_t start = mwal_start_offset(wal->mwal);
    size_t end = mwal_end_offset(wal->mwal);
    int rc;
    memset(out, 0, sizeof(*out));
    out->err = OS_OK;
    if (end < start) return WAL_ERR_CORRUPT;
    if (end == start) return OS_OK;
    rc = mwal_replay(wal->mwal, start, (int64_t)(end - start),
                     collect_cb, out);
    if (rc != 0) {
        free(out->data);
        memset(out, 0, sizeof(*out));
        return wal_err_from_mwal(rc);
    }
    if (out->err != OS_OK) {
        free(out->data);
        memset(out, 0, sizeof(*out));
        return out->err;
    }
    return OS_OK;
}

static int open_mwal_backend(const os_vfs* vfs, const char* path, int fresh,
                             Wal** out_wal) {
    char* dir = NULL;
    char* prefix = NULL;
    mwal_options_t* opts = NULL;
    mwal_t* mwal = NULL;
    Wal* wal;
    int rc = OS_OK;

    if (out_wal != NULL) *out_wal = NULL;
    rc = split_wal_path(path, &dir, &prefix);
    if (rc != OS_OK) return rc;
    if (fresh) {
        char* meta_path = build_mwal_path(dir, prefix, "meta");
        char* log_path = build_mwal_path(dir, prefix, "log");
        int remove_rc = OS_OK;
        int rc2;
        if (meta_path == NULL || log_path == NULL) {
            free(meta_path);
            free(log_path);
            free(dir);
            free(prefix);
            return OS_NOMEM;
        }
        rc = vfs->remove(vfs, meta_path, 0);
        if (rc != OS_OK && rc != OS_NOTFOUND) remove_rc = rc;
        rc2 = vfs->remove(vfs, log_path, 0);
        if (rc2 != OS_OK && rc2 != OS_NOTFOUND && remove_rc == OS_OK) {
            remove_rc = rc2;
        }
        free(meta_path);
        free(log_path);
        if (remove_rc != OS_OK) {
            free(dir);
            free(prefix);
            return remove_rc;
        }
    }
    opts = mwal_options_create();
    if (opts == NULL) {
        free(dir);
        free(prefix);
        return OS_NOMEM;
    }
    opts->create_ifNotExist = fresh ? 1 : 0;
    opts->max_file_size = WAL_RING_SIZE;
    opts->user_meta_size = 0;
    opts->ring_cache_size = 0;
    opts->cksm_func = NULL; /* record-level CRC32C covers header+payload */
    opts->log_prefix = prefix;
    opts->disallow_overwrite = 1;

    rc = mwal_open_vfs(vfs, dir, opts, &mwal);
    mwal_options_destroy(opts);
    free(dir);
    free(prefix);
    if (rc != 0) return wal_err_from_mwal(rc);

    wal = (Wal*)calloc(1, sizeof(*wal));
    if (wal == NULL) {
        mwal_close(mwal);
        return OS_NOMEM;
    }
    wal->vfs = vfs;
    wal->mwal = mwal;
    *out_wal = wal;
    return OS_OK;
}

static int load_existing_state(Wal* wal) {
    ByteBuf bytes;
    WalScan scan;
    int rc;
    rc = read_all_mwal(wal, &bytes);
    if (rc != OS_OK) return rc;

    rc = wal_scan(bytes.data, bytes.len, wal->page_size, &scan);
    if (rc != OS_OK) {
        free(bytes.data);
        return rc;
    }

    if (scan.torn) {
        uint64_t start = (uint64_t)mwal_start_offset(wal->mwal);
        uint64_t new_end = start + (uint64_t)scan.valid_len;
        if (new_end > (uint64_t)SIZE_MAX) {
            free(bytes.data);
            return WAL_ERR_CORRUPT;
        }
        rc = mwal_trim_tail(wal->mwal, (size_t)new_end);
        if (rc != 0) {
            free(bytes.data);
            return wal_err_from_mwal(rc);
        }
    }
    wal->size = (uint64_t)scan.valid_len;
    wal->latest_lsn = scan.latest_lsn;
    /* Complete valid records recovered from a synced WAL are durable. */
    wal->durable_lsn = scan.latest_lsn;
    wal->highest_lsn_seen = scan.highest_lsn;
    wal->pending = 0;
    wal->fatal = 0;
    free(bytes.data);
    return OS_OK;
}

int wal_create(const os_vfs *vfs, const char *path, size_t page_size,
               Wal **out_wal) {
    int rc;
    if (out_wal != NULL) *out_wal = NULL;
    if (vfs == NULL || path == NULL || out_wal == NULL) return OS_ERROR;
    if (page_size == 0 || page_size > (size_t)INT_MAX) return OS_INVAL;
    rc = open_mwal_backend(vfs, path, 1, out_wal);
    if (rc != OS_OK) return rc;
    (*out_wal)->page_size = page_size;
    (*out_wal)->size = 0;
    (*out_wal)->latest_lsn = 0;
    (*out_wal)->durable_lsn = 0;
    (*out_wal)->highest_lsn_seen = 0;
    return OS_OK;
}

int wal_open(const os_vfs *vfs, const char *path, size_t page_size,
             Wal **out_wal) {
    int rc;
    if (out_wal != NULL) *out_wal = NULL;
    if (vfs == NULL || path == NULL || out_wal == NULL) return OS_ERROR;
    if (page_size == 0 || page_size > (size_t)INT_MAX) return OS_INVAL;
    rc = open_mwal_backend(vfs, path, 0, out_wal);
    if (rc != OS_OK) return rc;
    (*out_wal)->page_size = page_size;
    rc = load_existing_state(*out_wal);
    if (rc != OS_OK) {
        wal_close(*out_wal);
        *out_wal = NULL;
        return rc;
    }
    return OS_OK;
}

int wal_close(Wal *wal) {
    int rc = 0;
    if (wal == NULL) return OS_OK;
    if (wal->mwal != NULL) {
        if (mwal_close(wal->mwal) != 0) rc = OS_ERROR;
    }
    free(wal);
    return rc;
}

int wal_append_txn(Wal *wal, uint64_t lsn, const uint64_t *page_ids,
                   const uint8_t **pages, size_t count) {
    uint64_t record_len;
    uint64_t payload_len;
    uint64_t unit;
    uint8_t *record;
    uint8_t *p;
    size_t i;
    uint32_t checksum;
    int rc;

    if (wal == NULL || wal->mwal == NULL || page_ids == NULL ||
        pages == NULL || count == 0) {
        return OS_ERROR;
    }
    if (wal->fatal) return WAL_ERR_FATAL;
    if (wal->pending) return OS_BUSY;
    if (count > UINT32_MAX) return OS_INVAL;
    if (wal->page_size == 0 || wal->page_size > (size_t)UINT32_MAX) {
        return OS_INVAL;
    }
    if (lsn == 0 || lsn <= wal->highest_lsn_seen) return OS_INVAL;
    if (wal->page_size > SIZE_MAX - 8u) return WAL_ERR_FULL;
    unit = (uint64_t)wal->page_size + 8u;
    if ((uint64_t)count >
        (UINT64_MAX - WAL_HEADER_SIZE - WAL_TRAILER_SIZE) / unit) {
        return WAL_ERR_FULL;
    }
    payload_len = (uint64_t)count * unit;
    record_len = (uint64_t)WAL_HEADER_SIZE + payload_len +
                 (uint64_t)WAL_TRAILER_SIZE;
    if (record_len > (uint64_t)WAL_RING_SIZE) return WAL_ERR_FULL;
    if (wal->size > (uint64_t)WAL_RING_SIZE ||
        record_len > (uint64_t)WAL_RING_SIZE - wal->size) {
        return WAL_ERR_FULL;
    }
    if (record_len > (uint64_t)SIZE_MAX) return WAL_ERR_FULL;
    /* count is now bounded by WAL_RING_SIZE before walking/allocating. */
    for (i = 0; i < count; i++) {
        if (pages[i] == NULL) return OS_INVAL;
    }
    if (!validate_page_id_array(page_ids, (uint32_t)count, wal->page_size)) {
        return OS_INVAL;
    }
    record = (uint8_t *)malloc((size_t)record_len);
    if (record == NULL) return OS_NOMEM;

    put_u32(record + 0, WAL_RECORD_MAGIC);
    put_u16(record + 4, (uint16_t)WAL_VERSION);
    put_u16(record + 6, (uint16_t)WAL_RECORD_TYPE_COMMIT);
    put_u64(record + 8, lsn);  /* transaction id */
    put_u64(record + 16, lsn);
    put_u32(record + 24, (uint32_t)count);
    put_u32(record + 28, (uint32_t)wal->page_size);
    put_u64(record + 32, payload_len);
    put_u64(record + 40, record_len);
    p = record + WAL_HEADER_SIZE;
    for (i = 0; i < count; i++) {
        put_u64(p, page_ids[i]);
        p += 8;
        memcpy(p, pages[i], wal->page_size);
        p += wal->page_size;
    }
    checksum = record_checksum(record, (size_t)record_len - WAL_TRAILER_SIZE);
    put_u32(p, checksum);
    put_u32(p + 4, WAL_TRAILER_MAGIC);

    rc = mwal_append(wal->mwal, record, (size_t)record_len);
    free(record);
    if (rc != 0) {
        if (rc == MWAL_ERR_FULL) return WAL_ERR_FULL;
        /* Bytes may already be on disk; never reuse this LSN or offset. */
        wal->fatal = 1;
        return WAL_ERR_FATAL;
    }

    wal->pending = 1;
    wal->pending_end_size = wal->size + record_len;
    wal->pending_lsn = lsn;
    wal->size = wal->pending_end_size;
    wal->highest_lsn_seen = lsn;
    return OS_OK;
}

int wal_sync_to(Wal *wal, uint64_t lsn) {
    if (wal == NULL || wal->mwal == NULL) return OS_ERROR;
    if (wal->fatal) return WAL_ERR_FATAL;
    if (wal->pending) {
        /* Never acknowledge an LSN that was never appended. */
        if (lsn > wal->pending_lsn) return OS_INVAL;
        if (mwal_sync(wal->mwal) != 0) {
            wal->fatal = 1;
            wal->pending = 0;
            /* Keep pending_end_size; do not roll back offsets/size. */
            return WAL_ERR_FATAL;
        }
        wal->latest_lsn = wal->pending_lsn;
        wal->durable_lsn = wal->pending_lsn;
        wal->size = wal->pending_end_size;
        wal->pending = 0;
        return (wal->durable_lsn >= lsn) ? OS_OK : WAL_ERR_FATAL;
    }
    if (lsn > wal->latest_lsn) return OS_INVAL;
    if (lsn <= wal->durable_lsn) return OS_OK;
    if (mwal_sync(wal->mwal) != 0) {
        wal->fatal = 1;
        return WAL_ERR_FATAL;
    }
    wal->durable_lsn = wal->latest_lsn;
    if (wal->durable_lsn < lsn) return WAL_ERR_FATAL;
    return OS_OK;
}

int wal_replay_from(Wal *wal, uint64_t checkpoint_lsn, WalReplayFn fn,
                    void *ctx) {
    ByteBuf bytes;
    WalScan scan;
    size_t pos = 0;
    int rc;

    if (wal == NULL || wal->mwal == NULL || fn == NULL) return OS_ERROR;
    if (wal->fatal) return WAL_ERR_FATAL;
    rc = read_all_mwal(wal, &bytes);
    if (rc != OS_OK) return rc;

    /* Pass 1: validate every retained record (including skipped ones) before
     * touching any page. */
    rc = wal_scan(bytes.data, bytes.len, wal->page_size, &scan);
    if (rc != OS_OK) {
        free(bytes.data);
        return rc;
    }
    if (scan.torn || scan.valid_len != bytes.len) {
        free(bytes.data);
        return WAL_ERR_CORRUPT;
    }

    /* Pass 2: apply only records newer than the durable checkpoint. */
    while (pos < bytes.len) {
        WalRecordInfo info;
        const char *why = "";
        const uint8_t *entry;
        size_t i;
        if (parse_record(bytes.data + pos, bytes.len - pos, wal->page_size,
                         &info, &why) != WAL_PARSE_OK) {
            free(bytes.data);
            return WAL_ERR_CORRUPT;
        }
        if (info.lsn <= checkpoint_lsn) {
            pos += info.record_len;
            continue;
        }
        entry = info.payload;
        for (i = 0; i < info.page_count; i++) {
            uint64_t page_id = get_u64(entry);
            entry += 8;
            rc = fn(ctx, info.lsn, page_id, entry, wal->page_size);
            if (rc != OS_OK) {
                free(bytes.data);
                return rc;
            }
            entry += wal->page_size;
        }
        pos += info.record_len;
    }
    free(bytes.data);
    return OS_OK;
}

int wal_replay(Wal *wal, WalReplayFn fn, void *ctx) {
    return wal_replay_from(wal, 0, fn, ctx);
}

int wal_reclaim(Wal *wal, uint64_t checkpoint_lsn) {
    ByteBuf bytes;
    WalScan scan;
    size_t pos = 0;
    size_t cut = 0;
    int rc;

    if (wal == NULL || wal->mwal == NULL) return OS_ERROR;
    if (wal->fatal) return WAL_ERR_FATAL;
    if (wal->pending) return OS_BUSY;
    if (wal->durable_lsn < wal->latest_lsn) return OS_BUSY;
    /* Never clamp: a checkpoint beyond retained/durable coverage is invalid
     * and must be rejected before scanning or mutating the WAL. */
    if (checkpoint_lsn > wal->latest_lsn ||
        checkpoint_lsn > wal->durable_lsn) {
        return OS_INVAL;
    }

    rc = read_all_mwal(wal, &bytes);
    if (rc != OS_OK) return rc;
    rc = wal_scan(bytes.data, bytes.len, wal->page_size, &scan);
    if (rc != OS_OK) {
        free(bytes.data);
        return rc;
    }
    if (scan.torn || scan.valid_len != bytes.len) {
        free(bytes.data);
        return WAL_ERR_CORRUPT;
    }

    while (pos < bytes.len) {
        WalRecordInfo info;
        const char *why = "";
        if (parse_record(bytes.data + pos, bytes.len - pos, wal->page_size,
                         &info, &why) != WAL_PARSE_OK) {
            free(bytes.data);
            return WAL_ERR_CORRUPT;
        }
        if (info.lsn > checkpoint_lsn) break;
        pos += info.record_len;
        cut = pos;
    }
    if (cut == 0) {
        free(bytes.data);
        return OS_OK;
    }

    if (cut == bytes.len) {
        size_t end = mwal_end_offset(wal->mwal);
        free(bytes.data);
        rc = wal_err_from_mwal(mwal_reset(wal->mwal, end, 0));
        if (rc != OS_OK) {
            if (rc == WAL_ERR_FATAL) wal->fatal = 1;
            return rc;
        }
        if (mwal_sync_meta(wal->mwal) != 0) {
            wal->fatal = 1;
            return WAL_ERR_FATAL;
        }
        wal->size = 0;
        wal->latest_lsn = 0;
        wal->durable_lsn = 0;
        return OS_OK;
    }

    {
        uint64_t start = (uint64_t)mwal_start_offset(wal->mwal);
        uint64_t new_start = start + (uint64_t)cut;
        if (new_start > (uint64_t)SIZE_MAX) {
            free(bytes.data);
            return WAL_ERR_CORRUPT;
        }
        free(bytes.data);
        rc = mwal_reclaim_prefix(wal->mwal, (size_t)new_start);
        if (rc != 0) {
            if (rc == MWAL_ERR_IO || rc == MWAL_ERR_FAILED) {
                wal->fatal = 1;
                return WAL_ERR_FATAL;
            }
            return wal_err_from_mwal(rc);
        }
        wal->size -= (uint64_t)cut;
    }
    return OS_OK;
}

int wal_truncate_empty(Wal *wal) {
    size_t end;
    int rc;
    if (wal == NULL || wal->mwal == NULL) return OS_ERROR;
    if (wal->fatal) return WAL_ERR_FATAL;
    if (wal->pending) return OS_BUSY;
    if (wal->durable_lsn < wal->latest_lsn) return OS_BUSY;
    end = mwal_end_offset(wal->mwal);
    rc = wal_err_from_mwal(mwal_reset(wal->mwal, end, 0));
    if (rc != OS_OK) {
        if (rc == WAL_ERR_FATAL) wal->fatal = 1;
        return rc;
    }
    if (mwal_sync_meta(wal->mwal) != 0) {
        wal->fatal = 1;
        return WAL_ERR_FATAL;
    }
    wal->size = 0;
    wal->latest_lsn = 0;
    wal->durable_lsn = 0;
    /* highest_lsn_seen intentionally retained so LSNs are not reused. */
    return OS_OK;
}

uint64_t wal_latest_lsn(const Wal *wal) {
    return (wal != NULL) ? wal->latest_lsn : 0;
}

uint64_t wal_durable_lsn(const Wal *wal) {
    return (wal != NULL) ? wal->durable_lsn : 0;
}

uint64_t wal_size(const Wal *wal) {
    return (wal != NULL) ? wal->size : 0;
}

int wal_is_fatal(const Wal *wal) {
    return (wal != NULL) ? wal->fatal : 0;
}

uint64_t wal_highest_lsn(const Wal *wal) {
    return (wal != NULL) ? wal->highest_lsn_seen : 0;
}

uint64_t wal_capacity(const Wal *wal) {
    return (wal != NULL) ? (uint64_t)WAL_RING_SIZE : 0;
}

uint64_t wal_bytes_used(const Wal *wal) {
    return (wal != NULL) ? wal->size : 0;
}

uint64_t wal_bytes_remaining(const Wal *wal) {
    if (wal == NULL || wal->fatal) return 0;
    if (wal->size >= (uint64_t)WAL_RING_SIZE) return 0;
    return (uint64_t)WAL_RING_SIZE - wal->size;
}

int wal_needs_checkpoint(const Wal *wal, uint64_t max_bytes) {
    if (wal == NULL) return 0;
    return wal->size >= max_bytes;
}

int wal_can_fit(const Wal *wal, size_t page_count) {
    uint64_t unit;
    uint64_t payload;
    uint64_t record_len;
    if (wal == NULL || page_count == 0 || wal->fatal) return 0;
    if (page_count > UINT32_MAX) return 0;
    if (wal->page_size == 0 || wal->page_size > SIZE_MAX - 8u) return 0;
    unit = (uint64_t)wal->page_size + 8u;
    if ((uint64_t)page_count >
        (UINT64_MAX - WAL_HEADER_SIZE - WAL_TRAILER_SIZE) / unit) {
        return 0;
    }
    payload = (uint64_t)page_count * unit;
    record_len = (uint64_t)WAL_HEADER_SIZE + payload +
                 (uint64_t)WAL_TRAILER_SIZE;
    if (record_len > (uint64_t)WAL_RING_SIZE) return 0;
    if (wal->size > (uint64_t)WAL_RING_SIZE) return 0;
    return record_len <= (uint64_t)WAL_RING_SIZE - wal->size;
}
