#include "corruption.h"

#include <stdlib.h>
#include <string.h>

static int read_byte(FaultStore *store, const char *path, size_t offset,
                     uint8_t *out) {
    size_t got = 0;
    int rc = fault_store_read_at(store, path, offset, out, 1, &got);
    if (rc != OS_OK) return rc;
    if (got != 1) return OS_INVAL;
    return OS_OK;
}

int corruption_flip_bit(FaultStore *store, const char *path, size_t offset,
                        unsigned bit) {
    uint8_t b;
    int rc;
    if (bit > 7) return OS_INVAL;
    rc = read_byte(store, path, offset, &b);
    if (rc != OS_OK) return rc;
    b ^= (uint8_t)(1u << bit);
    return fault_store_patch(store, path, offset, &b, 1);
}

int corruption_flip_bits(FaultStore *store, const char *path, size_t offset,
                         size_t count, uint32_t seed) {
    size_t size = 0;
    size_t i;
    uint32_t x;
    int rc;
    if (store == NULL || path == NULL) return OS_INVAL;
    rc = fault_store_file_size(store, path, &size);
    if (rc != OS_OK) return rc;
    if (count == 0) return OS_OK;
    if (offset >= size || count > size - offset) return OS_INVAL;
    x = (seed == 0) ? 0xA5A5A5A5u : seed;
    for (i = 0; i < count; i++) {
        size_t off;
        unsigned bit;
        x ^= x << 13;
        x ^= x >> 17;
        x ^= x << 5;
        off = offset + (size_t)(x % count);
        bit = (unsigned)(x >> 8) & 7u;
        rc = corruption_flip_bit(store, path, off, bit);
        if (rc != OS_OK) return rc;
    }
    return OS_OK;
}

int corruption_xor_const(FaultStore *store, const char *path, size_t offset,
                         size_t len, uint8_t mask) {
    size_t size = 0;
    uint8_t *buf;
    size_t i;
    int rc;
    if (store == NULL || path == NULL) return OS_INVAL;
    rc = fault_store_file_size(store, path, &size);
    if (rc != OS_OK) return rc;
    if (offset > size || len > size - offset) return OS_INVAL;
    if (len == 0) return OS_OK;
    buf = (uint8_t *)malloc(len);
    if (buf == NULL) return OS_NOMEM;
    rc = fault_store_read_at(store, path, offset, buf, len, NULL);
    if (rc == OS_OK) {
        for (i = 0; i < len; i++) buf[i] ^= mask;
        rc = fault_store_patch(store, path, offset, buf, len);
    }
    free(buf);
    return rc;
}

int corruption_fill(FaultStore *store, const char *path, size_t offset,
                    size_t len, uint8_t value) {
    size_t size = 0;
    uint8_t *buf;
    int rc;
    if (store == NULL || path == NULL) return OS_INVAL;
    rc = fault_store_file_size(store, path, &size);
    if (rc != OS_OK) return rc;
    if (offset > size || len > size - offset) return OS_INVAL;
    if (len == 0) return OS_OK;
    buf = (uint8_t *)malloc(len);
    if (buf == NULL) return OS_NOMEM;
    memset(buf, value, len);
    rc = fault_store_patch(store, path, offset, buf, len);
    free(buf);
    return rc;
}

int corruption_zero(FaultStore *store, const char *path, size_t offset,
                    size_t len) {
    return corruption_fill(store, path, offset, len, 0);
}

int corruption_patch_u32(FaultStore *store, const char *path, size_t offset,
                         uint32_t value) {
    uint8_t b[4];
    if (store == NULL || path == NULL) return OS_INVAL;
    b[0] = (uint8_t)(value & 0xFFu);
    b[1] = (uint8_t)((value >> 8) & 0xFFu);
    b[2] = (uint8_t)((value >> 16) & 0xFFu);
    b[3] = (uint8_t)((value >> 24) & 0xFFu);
    return fault_store_patch(store, path, offset, b, sizeof(b));
}

int corruption_patch_u64(FaultStore *store, const char *path, size_t offset,
                         uint64_t value) {
    uint8_t b[8];
    int i;
    if (store == NULL || path == NULL) return OS_INVAL;
    for (i = 0; i < 8; i++) b[i] = (uint8_t)(value >> (8 * i));
    return fault_store_patch(store, path, offset, b, sizeof(b));
}

int corruption_truncate(FaultStore *store, const char *path, size_t new_size) {
    return fault_store_truncate_file(store, path, new_size);
}

int corruption_remove(FaultStore *store, const char *path) {
    return fault_store_remove_file(store, path);
}

int corruption_copy_file(const FaultStore *src, const char *src_path,
                         FaultStore *dst, const char *dst_path) {
    uint8_t *data = NULL;
    size_t len = 0;
    int rc;
    if (src == NULL || src_path == NULL || dst == NULL || dst_path == NULL) {
        return OS_INVAL;
    }
    rc = fault_store_read_file(src, src_path, &data, &len);
    if (rc != OS_OK) return rc;
    rc = fault_store_write_file(dst, dst_path, data, len);
    free(data);
    return rc;
}

static uint32_t rd_u32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t rd_u64(const uint8_t *p) {
    uint64_t v = 0;
    int i;
    for (i = 0; i < 8; i++) v |= (uint64_t)p[i] << (8 * i);
    return v;
}

static uint16_t rd_u16(const uint8_t *p) {
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

int corruption_scan_wal_records(const uint8_t *data, size_t len,
                                size_t page_size, CorruptionWalRecord *out,
                                size_t max_out) {
    const size_t hdr = CORRUPTION_WAL_HEADER_SIZE;
    const size_t trl = CORRUPTION_WAL_TRAILER_SIZE;
    size_t pos = 0;
    size_t n = 0;
    if (data == NULL || page_size == 0) return OS_INVAL;
    while (pos + hdr + trl <= len) {
        uint32_t magic = rd_u32(data + pos);
        uint16_t version = rd_u16(data + pos + 4);
        uint16_t type = rd_u16(data + pos + 6);
        uint32_t count;
        uint32_t page_size_field;
        uint64_t payload_len;
        uint64_t rec_len;
        uint64_t unit = (uint64_t)page_size + 8u;
        if (magic != CORRUPTION_WAL_MAGIC ||
            version != WAL_FORMAT_VERSION ||
            type != WAL_RECORD_TYPE_COMMIT) {
            break;
        }
        count = rd_u32(data + pos + 24);
        page_size_field = rd_u32(data + pos + 28);
        payload_len = rd_u64(data + pos + 32);
        rec_len = rd_u64(data + pos + 40);
        if (count == 0 || page_size_field != page_size) break;
        if ((uint64_t)count > (UINT64_MAX - hdr - trl) / unit) break;
        if (payload_len != (uint64_t)count * unit) break;
        if (rec_len != (uint64_t)hdr + payload_len + trl) break;
        if (rec_len > len - pos) break;
        if (out != NULL && n < max_out) {
            out[n].offset = pos;
            out[n].length = (size_t)rec_len;
            out[n].lsn = rd_u64(data + pos + 16);
            out[n].count = count;
        }
        n++;
        pos += (size_t)rec_len;
    }
    return (int)n;
}

int corruption_wal_corrupt_header(FaultStore *store, const char *path,
                                  const CorruptionWalRecord *rec) {
    if (rec == NULL) return OS_INVAL;
    return corruption_xor_const(store, path, rec->offset, 4, 0xFFu);
}

int corruption_wal_corrupt_payload(FaultStore *store, const char *path,
                                   const CorruptionWalRecord *rec,
                                   uint8_t xor_mask) {
    size_t off;
    if (rec == NULL || rec->length <= CORRUPTION_WAL_HEADER_SIZE) {
        return OS_INVAL;
    }
    /* First byte after the 8-byte page_id in the first page entry. */
    off = rec->offset + CORRUPTION_WAL_HEADER_SIZE + 8;
    if (off >= rec->offset + rec->length) return OS_INVAL;
    return corruption_xor_const(store, path, off, 1, xor_mask);
}

int corruption_wal_corrupt_checksum(FaultStore *store, const char *path,
                                    const CorruptionWalRecord *rec) {
    size_t off;
    if (rec == NULL || rec->length < CORRUPTION_WAL_HEADER_SIZE +
                                       CORRUPTION_WAL_TRAILER_SIZE) {
        return OS_INVAL;
    }
    off = rec->offset + rec->length - CORRUPTION_WAL_TRAILER_SIZE;
    return corruption_xor_const(store, path, off, 1, 0x5Au);
}

int corruption_wal_corrupt_trailer(FaultStore *store, const char *path,
                                   const CorruptionWalRecord *rec) {
    size_t off;
    if (rec == NULL ||
        rec->length < CORRUPTION_WAL_HEADER_SIZE +
                          CORRUPTION_WAL_TRAILER_SIZE) {
        return OS_INVAL;
    }
    off = rec->offset + rec->length - 4;
    return corruption_xor_const(store, path, off, 4, 0xFFu);
}

int corruption_wal_set_lsn(FaultStore *store, const char *path,
                           const CorruptionWalRecord *rec, uint64_t lsn) {
    if (rec == NULL) return OS_INVAL;
    return corruption_patch_u64(store, path, rec->offset + 16, lsn);
}

int corruption_wal_set_count(FaultStore *store, const char *path,
                             const CorruptionWalRecord *rec, uint32_t count) {
    if (rec == NULL) return OS_INVAL;
    return corruption_patch_u32(store, path, rec->offset + 24, count);
}

int corruption_wal_set_page_size(FaultStore *store, const char *path,
                                 const CorruptionWalRecord *rec,
                                 uint32_t page_size) {
    if (rec == NULL) return OS_INVAL;
    return corruption_patch_u32(store, path, rec->offset + 28, page_size);
}

int corruption_wal_set_page_id(FaultStore *store, const char *path,
                               const CorruptionWalRecord *rec,
                               size_t page_index, size_t page_size,
                               uint64_t page_id) {
    size_t off;
    if (rec == NULL || page_size == 0) return OS_INVAL;
    if (page_index >= rec->count) return OS_INVAL;
    off = rec->offset + CORRUPTION_WAL_HEADER_SIZE +
          page_index * (page_size + 8u);
    if (off + 8 > rec->offset + rec->length) return OS_INVAL;
    return corruption_patch_u64(store, path, off, page_id);
}
