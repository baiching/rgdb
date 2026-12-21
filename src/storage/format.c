#include "storage/format.h"

#include <limits.h>
#include <string.h>

/* ------------------------------------------------------------------------- */
/* Little-endian scalar helpers                                              */
/* ------------------------------------------------------------------------- */

void rgdb_put_u16_le(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
}

void rgdb_put_u32_le(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

void rgdb_put_u64_le(uint8_t *p, uint64_t v) {
    int i;
    for (i = 0; i < 8; i++) p[i] = (uint8_t)((v >> (8 * i)) & 0xFFu);
}

void rgdb_put_i64_le(uint8_t *p, int64_t v) {
    rgdb_put_u64_le(p, (uint64_t)v);
}

uint16_t rgdb_get_u16_le(const uint8_t *p) {
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

uint32_t rgdb_get_u32_le(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

uint64_t rgdb_get_u64_le(const uint8_t *p) {
    uint64_t v = 0;
    int i;
    for (i = 0; i < 8; i++) v |= (uint64_t)p[i] << (8 * i);
    return v;
}

int64_t rgdb_get_i64_le(const uint8_t *p) {
    return (int64_t)rgdb_get_u64_le(p);
}

/* ------------------------------------------------------------------------- */
/* CRC32C (Castagnoli, reflected polynomial 0x82F63B78)                      */
/* ------------------------------------------------------------------------- */

static uint32_t crc32c_update_raw(uint32_t crc, const uint8_t *p, size_t n) {
    size_t i;
    for (i = 0; i < n; i++) {
        int bit;
        crc ^= (uint32_t)p[i];
        for (bit = 0; bit < 8; bit++) {
            uint32_t mask = (uint32_t)-(int32_t)(crc & 1u);
            crc = (crc >> 1) ^ (0x82F63B78u & mask);
        }
    }
    return crc;
}

uint32_t rgdb_crc32c(const void *data, size_t len) {
    const uint8_t *p = (const uint8_t *)data;
    uint32_t crc = 0xFFFFFFFFu;
    if (len == 0) return 0u;
    if (p != NULL) crc = crc32c_update_raw(crc, p, len);
    return ~crc;
}

/* ------------------------------------------------------------------------- */
/* Page envelope                                                             */
/* ------------------------------------------------------------------------- */

static int parse_envelope(const uint8_t *page, size_t page_size,
                          RgdbPageEnvelope *out) {
    RgdbPageEnvelope e;
    if (page == NULL || page_size < RGDB_PAGE_ENVELOPE_SIZE) return OS_INVAL;
    e.magic = rgdb_get_u32_le(page + 0);
    e.version = rgdb_get_u16_le(page + 4);
    e.page_type = rgdb_get_u16_le(page + 6);
    e.flags = rgdb_get_u32_le(page + 8);
    e.page_id = rgdb_get_u64_le(page + 16);
    e.lsn = rgdb_get_u64_le(page + 24);
    if (e.magic != RGDB_PAGE_MAGIC) return OS_IOERR;
    if (e.version != RGDB_PAGE_FORMAT_VERSION) return OS_IOERR;
    if (e.page_type != RGDB_PAGE_TYPE_BTREE_NODE &&
        e.page_type != RGDB_PAGE_TYPE_FREE &&
        e.page_type != RGDB_PAGE_TYPE_OBJECT_META) {
        return OS_IOERR;
    }
    if (e.flags != 0) return OS_IOERR;
    if (rgdb_get_u32_le(page + 12) != 0) return OS_IOERR;
    if (rgdb_get_u32_le(page + 32) != 0) return OS_IOERR;
    if (rgdb_get_u32_le(page + 36) != 0) return OS_IOERR;
    if (rgdb_get_u32_le(page + 44) != 0) return OS_IOERR;
    if (out != NULL) *out = e;
    return OS_OK;
}

uint32_t rgdb_format_page_crc(const uint8_t *page, size_t page_size) {
    uint32_t crc = 0xFFFFFFFFu;
    uint8_t zeros[4] = {0, 0, 0, 0};
    if (page == NULL || page_size < RGDB_PAGE_ENVELOPE_SIZE) return 0u;
    crc = crc32c_update_raw(crc, page, 40u);
    crc = crc32c_update_raw(crc, zeros, sizeof(zeros));
    crc = crc32c_update_raw(crc, page + 44, page_size - 44u);
    return ~crc;
}

int rgdb_format_page_init(uint8_t *page, size_t page_size, uint16_t page_type,
                          uint64_t page_id, uint64_t lsn) {
    uint32_t crc;
    if (page == NULL || page_size < RGDB_PAGE_ENVELOPE_SIZE) return OS_INVAL;
    if (page_type != RGDB_PAGE_TYPE_BTREE_NODE &&
        page_type != RGDB_PAGE_TYPE_FREE &&
        page_type != RGDB_PAGE_TYPE_OBJECT_META) {
        return OS_INVAL;
    }
    memset(page, 0, page_size);
    rgdb_put_u32_le(page + 0, RGDB_PAGE_MAGIC);
    rgdb_put_u16_le(page + 4, (uint16_t)RGDB_PAGE_FORMAT_VERSION);
    rgdb_put_u16_le(page + 6, page_type);
    rgdb_put_u32_le(page + 8, 0);
    rgdb_put_u64_le(page + 16, page_id);
    rgdb_put_u64_le(page + 24, lsn);
    crc = rgdb_format_page_crc(page, page_size);
    rgdb_put_u32_le(page + 40, crc);
    return OS_OK;
}

int rgdb_format_page_validate(const uint8_t *page, size_t page_size,
                              uint64_t expected_page_id,
                              RgdbPageEnvelope *out) {
    RgdbPageEnvelope e;
    uint32_t stored, calc;
    int rc = parse_envelope(page, page_size, &e);
    if (rc != OS_OK) return rc;
    if (e.page_id != expected_page_id) return OS_IOERR;
    stored = rgdb_get_u32_le(page + 40);
    calc = rgdb_format_page_crc(page, page_size);
    if (stored != calc) return OS_IOERR;
    if (out != NULL) *out = e;
    return OS_OK;
}

int rgdb_format_page_finalize(uint8_t *page, size_t page_size,
                              uint64_t page_id, uint64_t lsn) {
    RgdbPageEnvelope e;
    uint32_t crc;
    int rc = parse_envelope(page, page_size, &e);
    if (rc != OS_OK) return rc;
    if (e.page_id != page_id) return OS_IOERR;
    /* Checksum is recomputed after payload edits; do not validate old CRC. */
    rgdb_put_u64_le(page + 24, lsn);
    crc = rgdb_format_page_crc(page, page_size);
    rgdb_put_u32_le(page + 40, crc);
    return OS_OK;
}

/* ------------------------------------------------------------------------- */
/* Free page                                                                 */
/* ------------------------------------------------------------------------- */

int rgdb_format_free_page_init(uint8_t *page, size_t page_size,
                               uint64_t page_id, uint64_t lsn,
                               uint64_t next_free) {
    int rc;
    if (page == NULL || page_size < RGDB_FREE_NEXT_OFFSET + 8u) {
        return OS_INVAL;
    }
    rc = rgdb_format_page_init(page, page_size, RGDB_PAGE_TYPE_FREE, page_id,
                               lsn);
    if (rc != OS_OK) return rc;
    rgdb_put_u64_le(page + RGDB_FREE_NEXT_OFFSET, next_free);
    rgdb_put_u32_le(page + 40, rgdb_format_page_crc(page, page_size));
    return OS_OK;
}

int rgdb_format_free_page_get_next(const uint8_t *page, size_t page_size,
                                   uint64_t expected_page_id,
                                   uint64_t *out_next) {
    RgdbPageEnvelope e;
    int rc;
    if (out_next == NULL) return OS_INVAL;
    if (page_size < RGDB_FREE_NEXT_OFFSET + 8u) return OS_INVAL;
    rc = rgdb_format_page_validate(page, page_size, expected_page_id, &e);
    if (rc != OS_OK) return rc;
    if (e.page_type != RGDB_PAGE_TYPE_FREE) return OS_IOERR;
    *out_next = rgdb_get_u64_le(page + RGDB_FREE_NEXT_OFFSET);
    return OS_OK;
}

/* ------------------------------------------------------------------------- */
/* B-tree node pages                                                         */
/* ------------------------------------------------------------------------- */

int rgdb_format_node_max_keys(size_t page_size) {
    size_t avail;
    size_t maxk;
    if (page_size <= RGDB_NODE_PAYLOAD_OFFSET) return -1;
    avail = page_size - RGDB_NODE_PAYLOAD_OFFSET;
    if (avail < 24u) return -1;
    maxk = (avail - 24u) / 16u;
    if (maxk > (size_t)INT_MAX) return -1;
    if (maxk < 3u) return -1;
    return (int)maxk;
}

int rgdb_format_node_sizes_fit(size_t page_size, int max_keys) {
    size_t keys;
    size_t leaf;
    size_t internal;
    if (max_keys < 3) return 0;
    keys = (size_t)(max_keys + 1) * 8u;
    leaf = RGDB_NODE_PAYLOAD_OFFSET + keys +
           (size_t)(max_keys + 1) * 8u;
    internal = RGDB_NODE_PAYLOAD_OFFSET + keys +
               (size_t)(max_keys + 2) * 8u;
    return leaf <= page_size && internal <= page_size;
}

int rgdb_format_node_page_init(uint8_t *page, size_t page_size,
                               uint64_t page_id, uint16_t node_type,
                               uint64_t lsn) {
    int rc;
    if (node_type != RGDB_NODE_TYPE_LEAF &&
        node_type != RGDB_NODE_TYPE_INTERNAL) {
        return OS_INVAL;
    }
    if (page_size < RGDB_NODE_PAYLOAD_OFFSET + RGDB_NODE_HEADER_SIZE) {
        return OS_INVAL;
    }
    rc = rgdb_format_page_init(page, page_size, RGDB_PAGE_TYPE_BTREE_NODE,
                               page_id, lsn);
    if (rc != OS_OK) return rc;
    rgdb_put_u32_le(page + RGDB_NODE_HEADER_OFFSET + 0, RGDB_NODE_MAGIC);
    rgdb_put_u16_le(page + RGDB_NODE_HEADER_OFFSET + 4, node_type);
    rgdb_put_u16_le(page + RGDB_NODE_HEADER_OFFSET + 6, 0);
    rgdb_put_u32_le(page + RGDB_NODE_HEADER_OFFSET + 8, 0);
    rgdb_put_u32_le(page + RGDB_NODE_HEADER_OFFSET + 12, 0);
    rgdb_put_u64_le(page + RGDB_NODE_HEADER_OFFSET + 16, 0);
    rgdb_put_u64_le(page + RGDB_NODE_HEADER_OFFSET + 24, 0);
    rgdb_put_u32_le(page + 40, rgdb_format_page_crc(page, page_size));
    return OS_OK;
}

int rgdb_format_node_header_decode(const uint8_t *page, size_t page_size,
                                   uint64_t expected_page_id, int max_keys,
                                   RgdbNodeHeader *out) {
    RgdbPageEnvelope e;
    RgdbNodeHeader h;
    int rc;
    if (page == NULL || out == NULL || max_keys < 3 ||
        !rgdb_format_node_sizes_fit(page_size, max_keys)) {
        return OS_INVAL;
    }
    rc = parse_envelope(page, page_size, &e);
    if (rc != OS_OK) return rc;
    if (e.page_id != expected_page_id) return OS_IOERR;
    if (e.page_type != RGDB_PAGE_TYPE_BTREE_NODE) return OS_IOERR;
    h.magic = rgdb_get_u32_le(page + RGDB_NODE_HEADER_OFFSET + 0);
    h.type = rgdb_get_u16_le(page + RGDB_NODE_HEADER_OFFSET + 4);
    h.nkeys = rgdb_get_u16_le(page + RGDB_NODE_HEADER_OFFSET + 6);
    h.next_page = rgdb_get_u64_le(page + RGDB_NODE_HEADER_OFFSET + 16);
    if (h.magic != RGDB_NODE_MAGIC) return OS_IOERR;
    if (h.type != RGDB_NODE_TYPE_LEAF && h.type != RGDB_NODE_TYPE_INTERNAL) {
        return OS_IOERR;
    }
    if ((int)h.nkeys > max_keys) return OS_IOERR;
    if (rgdb_get_u32_le(page + RGDB_NODE_HEADER_OFFSET + 8) != 0) {
        return OS_IOERR;
    }
    if (rgdb_get_u32_le(page + RGDB_NODE_HEADER_OFFSET + 12) != 0) {
        return OS_IOERR;
    }
    if (rgdb_get_u64_le(page + RGDB_NODE_HEADER_OFFSET + 24) != 0) {
        return OS_IOERR;
    }
    *out = h;
    return OS_OK;
}

int rgdb_format_node_clear_unused(uint8_t *page, size_t page_size,
                                  int max_keys, const RgdbNodeHeader *hdr) {
    size_t keys_base;
    size_t vals_base;
    size_t keys_used_end;
    size_t vals_used_end;
    uint32_t used_vals;
    if (page == NULL || hdr == NULL) return OS_INVAL;
    if (hdr->type != RGDB_NODE_TYPE_LEAF &&
        hdr->type != RGDB_NODE_TYPE_INTERNAL) {
        return OS_INVAL;
    }
    if (max_keys < 3 || (int)hdr->nkeys > max_keys ||
        !rgdb_format_node_sizes_fit(page_size, max_keys)) {
        return OS_INVAL;
    }
    keys_base = RGDB_NODE_PAYLOAD_OFFSET;
    vals_base = keys_base + (size_t)(max_keys + 1) * 8u;
    keys_used_end = keys_base + (size_t)hdr->nkeys * 8u;
    used_vals = (hdr->type == RGDB_NODE_TYPE_LEAF)
                    ? (uint32_t)hdr->nkeys
                    : (uint32_t)hdr->nkeys + 1u;
    if (used_vals > (uint32_t)max_keys + 2u) return OS_INVAL;
    vals_used_end = vals_base + (size_t)used_vals * 8u;
    if (vals_used_end > page_size) return OS_INVAL;
    /* Unused keys slots up to the value/child array base. */
    if (vals_base > keys_used_end) {
        memset(page + keys_used_end, 0, vals_base - keys_used_end);
    }
    /* Unused value/child slots and any unused page tail bytes. */
    if (page_size > vals_used_end) {
        memset(page + vals_used_end, 0, page_size - vals_used_end);
    }
    return OS_OK;
}

int rgdb_format_node_header_encode(uint8_t *page, size_t page_size,
                                   uint64_t expected_page_id, int max_keys,
                                   const RgdbNodeHeader *hdr) {
    RgdbNodeHeader cur;
    int rc;
    if (hdr == NULL) return OS_INVAL;
    if (hdr->magic != RGDB_NODE_MAGIC) return OS_INVAL;
    if (hdr->type != RGDB_NODE_TYPE_LEAF &&
        hdr->type != RGDB_NODE_TYPE_INTERNAL) {
        return OS_INVAL;
    }
    if (max_keys < 3 || (int)hdr->nkeys > max_keys ||
        !rgdb_format_node_sizes_fit(page_size, max_keys)) {
        return OS_INVAL;
    }
    rc = rgdb_format_node_header_decode(page, page_size, expected_page_id,
                                        max_keys, &cur);
    if (rc != OS_OK) return rc;
    rgdb_put_u32_le(page + RGDB_NODE_HEADER_OFFSET + 0, hdr->magic);
    rgdb_put_u16_le(page + RGDB_NODE_HEADER_OFFSET + 4, hdr->type);
    rgdb_put_u16_le(page + RGDB_NODE_HEADER_OFFSET + 6, hdr->nkeys);
    rgdb_put_u64_le(page + RGDB_NODE_HEADER_OFFSET + 16, hdr->next_page);
    rc = rgdb_format_node_clear_unused(page, page_size, max_keys, hdr);
    if (rc != OS_OK) return rc;
    return OS_OK;
}

int rgdb_format_node_validate(const uint8_t *page, size_t page_size,
                              uint64_t expected_page_id, int max_keys) {
    RgdbPageEnvelope e;
    RgdbNodeHeader h;
    int rc;
    rc = rgdb_format_page_validate(page, page_size, expected_page_id, &e);
    if (rc != OS_OK) return rc;
    if (e.page_type != RGDB_PAGE_TYPE_BTREE_NODE) return OS_IOERR;
    rc = rgdb_format_node_header_decode(page, page_size, expected_page_id,
                                        max_keys, &h);
    if (rc != OS_OK) return rc;
    return OS_OK;
}

static int node_key_offset(size_t page_size, int max_keys, uint32_t index,
                           size_t *off) {
    size_t o;
    if (max_keys < 3 || !rgdb_format_node_sizes_fit(page_size, max_keys)) {
        return OS_INVAL;
    }
    if (index > (uint32_t)max_keys) return OS_INVAL;
    o = RGDB_NODE_PAYLOAD_OFFSET + (size_t)index * 8u;
    if (o + 8u > page_size) return OS_INVAL;
    if (off != NULL) *off = o;
    return OS_OK;
}

static int node_array_offset(size_t page_size, int max_keys, uint32_t index,
                             uint32_t extra, size_t *off) {
    size_t base;
    size_t o;
    if (max_keys < 3 || !rgdb_format_node_sizes_fit(page_size, max_keys)) {
        return OS_INVAL;
    }
    /* values allow max_keys+1 entries; children allow max_keys+2. */
    if (index >= (uint32_t)max_keys + extra) return OS_INVAL;
    base = RGDB_NODE_PAYLOAD_OFFSET + (size_t)(max_keys + 1) * 8u;
    o = base + (size_t)index * 8u;
    if (o + 8u > page_size) return OS_INVAL;
    if (off != NULL) *off = o;
    return OS_OK;
}

int rgdb_format_node_get_key(const uint8_t *page, size_t page_size,
                             int max_keys, uint32_t index, int64_t *out) {
    size_t off;
    int rc;
    if (page == NULL || out == NULL) return OS_INVAL;
    rc = node_key_offset(page_size, max_keys, index, &off);
    if (rc != OS_OK) return rc;
    *out = rgdb_get_i64_le(page + off);
    return OS_OK;
}

int rgdb_format_node_set_key(uint8_t *page, size_t page_size, int max_keys,
                             uint32_t index, int64_t key) {
    size_t off;
    int rc;
    if (page == NULL) return OS_INVAL;
    rc = node_key_offset(page_size, max_keys, index, &off);
    if (rc != OS_OK) return rc;
    rgdb_put_i64_le(page + off, key);
    return OS_OK;
}

int rgdb_format_node_get_value(const uint8_t *page, size_t page_size,
                               int max_keys, uint32_t index, uint64_t *out) {
    size_t off;
    int rc;
    if (page == NULL || out == NULL) return OS_INVAL;
    rc = node_array_offset(page_size, max_keys, index, 1u, &off);
    if (rc != OS_OK) return rc;
    *out = rgdb_get_u64_le(page + off);
    return OS_OK;
}

int rgdb_format_node_set_value(uint8_t *page, size_t page_size, int max_keys,
                               uint32_t index, uint64_t value) {
    size_t off;
    int rc;
    if (page == NULL) return OS_INVAL;
    rc = node_array_offset(page_size, max_keys, index, 1u, &off);
    if (rc != OS_OK) return rc;
    rgdb_put_u64_le(page + off, value);
    return OS_OK;
}

int rgdb_format_node_get_child(const uint8_t *page, size_t page_size,
                               int max_keys, uint32_t index, uint64_t *out) {
    size_t off;
    int rc;
    if (page == NULL || out == NULL) return OS_INVAL;
    rc = node_array_offset(page_size, max_keys, index, 2u, &off);
    if (rc != OS_OK) return rc;
    *out = rgdb_get_u64_le(page + off);
    return OS_OK;
}

int rgdb_format_node_set_child(uint8_t *page, size_t page_size, int max_keys,
                               uint32_t index, uint64_t child) {
    size_t off;
    int rc;
    if (page == NULL) return OS_INVAL;
    rc = node_array_offset(page_size, max_keys, index, 2u, &off);
    if (rc != OS_OK) return rc;
    rgdb_put_u64_le(page + off, child);
    return OS_OK;
}

static int node_move_bytes(uint8_t *page, size_t page_size, size_t start,
                           size_t count, uint32_t dst, uint32_t src,
                           uint32_t n) {
    size_t total;
    size_t d;
    size_t s;
    if (page == NULL) return OS_INVAL;
    if (n == 0) return OS_OK;
    if (dst > src && (uint64_t)dst + n > (uint64_t)count) return OS_INVAL;
    if (src > dst && (uint64_t)src + n > (uint64_t)count) return OS_INVAL;
    if (dst == src) return OS_OK;
    total = (size_t)count * 8u;
    d = start + (size_t)dst * 8u;
    s = start + (size_t)src * 8u;
    if (start + total > page_size) return OS_INVAL;
    if (d > page_size || s > page_size) return OS_INVAL;
    if ((size_t)n * 8u > total) return OS_INVAL;
    memmove(page + d, page + s, (size_t)n * 8u);
    return OS_OK;
}

int rgdb_format_node_keys_move(uint8_t *page, size_t page_size, int max_keys,
                               uint32_t dst, uint32_t src, uint32_t count) {
    if (max_keys < 3 || !rgdb_format_node_sizes_fit(page_size, max_keys)) {
        return OS_INVAL;
    }
    if (count > (uint32_t)max_keys + 1u) return OS_INVAL;
    return node_move_bytes(page, page_size, RGDB_NODE_PAYLOAD_OFFSET,
                           (size_t)max_keys + 1u, dst, src, count);
}

int rgdb_format_node_values_move(uint8_t *page, size_t page_size,
                                 int max_keys, uint32_t dst, uint32_t src,
                                 uint32_t count) {
    size_t start;
    if (max_keys < 3 || !rgdb_format_node_sizes_fit(page_size, max_keys)) {
        return OS_INVAL;
    }
    if (count > (uint32_t)max_keys + 1u) return OS_INVAL;
    start = RGDB_NODE_PAYLOAD_OFFSET + (size_t)(max_keys + 1) * 8u;
    return node_move_bytes(page, page_size, start, (size_t)max_keys + 1u, dst,
                           src, count);
}

int rgdb_format_node_children_move(uint8_t *page, size_t page_size,
                                   int max_keys, uint32_t dst, uint32_t src,
                                   uint32_t count) {
    size_t start;
    if (max_keys < 3 || !rgdb_format_node_sizes_fit(page_size, max_keys)) {
        return OS_INVAL;
    }
    if (count > (uint32_t)max_keys + 2u) return OS_INVAL;
    start = RGDB_NODE_PAYLOAD_OFFSET + (size_t)(max_keys + 1) * 8u;
    return node_move_bytes(page, page_size, start, (size_t)max_keys + 2u, dst,
                           src, count);
}

/* ------------------------------------------------------------------------- */
/* Object metadata page                                                      */
/* ------------------------------------------------------------------------- */

int rgdb_format_object_meta_page_encode(uint8_t *page, size_t page_size,
                                        uint64_t page_id, uint64_t lsn,
                                        const RgdbObjectMeta *meta) {
    int rc;
    if (page == NULL || meta == NULL ||
        page_size < RGDB_OBJECT_META_OFFSET + RGDB_OBJECT_META_PAYLOAD_LEN) {
        return OS_INVAL;
    }
    rc = rgdb_format_page_init(page, page_size, RGDB_PAGE_TYPE_OBJECT_META,
                               page_id, lsn);
    if (rc != OS_OK) return rc;
    rgdb_put_u32_le(page + 48, RGDB_OBJECT_META_MAGIC);
    rgdb_put_u16_le(page + 52, (uint16_t)RGDB_OBJECT_META_VERSION);
    rgdb_put_u16_le(page + 54, (uint16_t)RGDB_OBJECT_TYPE_BTREE);
    rgdb_put_u32_le(page + 56, RGDB_OBJECT_META_PAYLOAD_LEN);
    rgdb_put_u32_le(page + 60, 0);
    rgdb_put_u64_le(page + 64, meta->root_page);
    rgdb_put_u64_le(page + 72, meta->height);
    rgdb_put_u64_le(page + 80, meta->count);
    rgdb_put_u64_le(page + 88, meta->max_keys);
    rgdb_put_u32_le(page + 40, rgdb_format_page_crc(page, page_size));
    return OS_OK;
}

int rgdb_format_object_meta_page_decode(const uint8_t *page, size_t page_size,
                                        uint64_t expected_page_id,
                                        RgdbObjectMeta *out) {
    RgdbPageEnvelope e;
    RgdbObjectMeta m;
    int rc;
    if (page == NULL || out == NULL ||
        page_size < RGDB_OBJECT_META_OFFSET + RGDB_OBJECT_META_PAYLOAD_LEN) {
        return OS_INVAL;
    }
    rc = rgdb_format_page_validate(page, page_size, expected_page_id, &e);
    if (rc != OS_OK) return rc;
    if (e.page_type != RGDB_PAGE_TYPE_OBJECT_META) return OS_IOERR;
    if (rgdb_get_u32_le(page + 48) != RGDB_OBJECT_META_MAGIC) return OS_IOERR;
    if (rgdb_get_u16_le(page + 52) != RGDB_OBJECT_META_VERSION) {
        return OS_IOERR;
    }
    if (rgdb_get_u16_le(page + 54) != RGDB_OBJECT_TYPE_BTREE) {
        return OS_IOERR;
    }
    if (rgdb_get_u32_le(page + 56) != RGDB_OBJECT_META_PAYLOAD_LEN) {
        return OS_IOERR;
    }
    if (rgdb_get_u32_le(page + 60) != 0) return OS_IOERR;
    m.root_page = rgdb_get_u64_le(page + 64);
    m.height = rgdb_get_u64_le(page + 72);
    m.count = rgdb_get_u64_le(page + 80);
    m.max_keys = rgdb_get_u64_le(page + 88);
    if (m.root_page != 0 && m.root_page < RGDB_FIRST_DATA_PAGE_ID) {
        return OS_IOERR;
    }
    if (m.root_page != 0 && m.height == 0) return OS_IOERR;
    *out = m;
    return OS_OK;
}

/* ------------------------------------------------------------------------- */
/* Superblock slots                                                          */
/* ------------------------------------------------------------------------- */

int rgdb_format_superblock_encode(uint8_t *page, size_t page_size,
                                  const RgdbSuperblock *sb) {
    uint32_t crc;
    if (page == NULL || sb == NULL ||
        page_size < RGDB_SUPERBLOCK_HEADER_SIZE) {
        return OS_INVAL;
    }
    if (sb->version != RGDB_SUPERBLOCK_VERSION) return OS_INVAL;
    if (sb->page_size != (uint32_t)page_size) return OS_INVAL;
    if (sb->generation == 0) return OS_INVAL;
    if (sb->object_meta_page != 0 &&
        sb->object_meta_page != RGDB_OBJECT_META_PAGE_ID) {
        return OS_INVAL;
    }
    if (sb->next_page_id != 0 &&
        sb->next_page_id < RGDB_FIRST_DATA_PAGE_ID) {
        return OS_INVAL;
    }
    memset(page, 0, page_size);
    rgdb_put_u64_le(page + 0, RGDB_SUPERBLOCK_MAGIC);
    rgdb_put_u32_le(page + 8, sb->version);
    rgdb_put_u32_le(page + 12, sb->page_size);
    rgdb_put_u64_le(page + 16, sb->generation);
    rgdb_put_u64_le(page + 24, sb->checkpoint_lsn);
    rgdb_put_u64_le(page + 32, sb->next_lsn);
    rgdb_put_u64_le(page + 40, sb->next_page_id);
    rgdb_put_u64_le(page + 48, sb->free_head);
    rgdb_put_u64_le(page + 56, sb->object_meta_page);
    crc = rgdb_crc32c(page, RGDB_SUPERBLOCK_CHECKSUM_OFF);
    rgdb_put_u32_le(page + RGDB_SUPERBLOCK_CHECKSUM_OFF, crc);
    rgdb_put_u32_le(page + RGDB_SUPERBLOCK_TRAILER_OFF,
                    RGDB_SUPERBLOCK_TRAILER);
    return OS_OK;
}

int rgdb_format_superblock_decode(const uint8_t *page, size_t page_size,
                                  uint32_t expected_version,
                                  size_t expected_page_size,
                                  RgdbSuperblock *out) {
    RgdbSuperblock sb;
    uint32_t stored;
    uint32_t calc;
    size_t i;
    if (page == NULL || out == NULL ||
        page_size < RGDB_SUPERBLOCK_HEADER_SIZE) {
        return OS_INVAL;
    }
    if (expected_page_size != page_size) return OS_INVAL;
    if (rgdb_get_u64_le(page + 0) != RGDB_SUPERBLOCK_MAGIC) return OS_IOERR;
    sb.version = rgdb_get_u32_le(page + 8);
    sb.page_size = rgdb_get_u32_le(page + 12);
    sb.generation = rgdb_get_u64_le(page + 16);
    sb.checkpoint_lsn = rgdb_get_u64_le(page + 24);
    sb.next_lsn = rgdb_get_u64_le(page + 32);
    sb.next_page_id = rgdb_get_u64_le(page + 40);
    sb.free_head = rgdb_get_u64_le(page + 48);
    sb.object_meta_page = rgdb_get_u64_le(page + 56);
    if (sb.version != expected_version) return OS_IOERR;
    if (sb.page_size != (uint32_t)expected_page_size) return OS_IOERR;
    if (rgdb_get_u32_le(page + RGDB_SUPERBLOCK_TRAILER_OFF) !=
        RGDB_SUPERBLOCK_TRAILER) {
        return OS_IOERR;
    }
    stored = rgdb_get_u32_le(page + RGDB_SUPERBLOCK_CHECKSUM_OFF);
    calc = rgdb_crc32c(page, RGDB_SUPERBLOCK_CHECKSUM_OFF);
    if (stored != calc) return OS_IOERR;
    if (sb.generation == 0) return OS_IOERR;
    if (sb.object_meta_page != 0 &&
        sb.object_meta_page != RGDB_OBJECT_META_PAGE_ID) {
        return OS_IOERR;
    }
    if (sb.next_page_id != 0 && sb.next_page_id < RGDB_FIRST_DATA_PAGE_ID) {
        return OS_IOERR;
    }
    if (sb.next_lsn == 0) return OS_IOERR;
    if (sb.free_head != 0 && sb.free_head < RGDB_FIRST_DATA_PAGE_ID) {
        return OS_IOERR;
    }
    /* Reserved header bytes and the page tail must be zero. */
    for (i = 64; i < RGDB_SUPERBLOCK_CHECKSUM_OFF; i++) {
        if (page[i] != 0) return OS_IOERR;
    }
    for (i = RGDB_SUPERBLOCK_HEADER_SIZE; i < page_size; i++) {
        if (page[i] != 0) return OS_IOERR;
    }
    *out = sb;
    return OS_OK;
}
