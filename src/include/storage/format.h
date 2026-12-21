#ifndef RGDB_STORAGE_FORMAT_H
#define RGDB_STORAGE_FORMAT_H

#include <stddef.h>
#include <stdint.h>

#include "os/os.h"

/*
 * On-disk format contract for the storage engine (docs/STORAGE_SPEC.md).
 * All integers are fixed-width little-endian; pages are serialized with
 * explicit offset accessors, never native struct layouts or unaligned casts.
 */

/* Common page envelope (48 bytes at offset 0 of every data page). */
#define RGDB_PAGE_MAGIC              0x45474150u /* "PAGE" in LE bytes */
#define RGDB_PAGE_FORMAT_VERSION     1u
#define RGDB_PAGE_ENVELOPE_SIZE      48u
#define RGDB_PAGE_TYPE_BTREE_NODE    1u
#define RGDB_PAGE_TYPE_FREE          2u
#define RGDB_PAGE_TYPE_OBJECT_META   3u

#define RGDB_PAGE_MIN_SIZE           512u
#define RGDB_FREE_NEXT_OFFSET        48u

/* B-tree node header (32 bytes at offset 48). */
#define RGDB_NODE_MAGIC              0x4E4F4445u /* "NODE" */
#define RGDB_NODE_HEADER_OFFSET      48u
#define RGDB_NODE_HEADER_SIZE        32u
#define RGDB_NODE_PAYLOAD_OFFSET     80u
#define RGDB_NODE_TYPE_LEAF          1u
#define RGDB_NODE_TYPE_INTERNAL      2u

/* Object metadata page (fixed page id 2, payload at offset 48). */
#define RGDB_OBJECT_META_PAGE_ID     2u
#define RGDB_FIRST_DATA_PAGE_ID      3u
#define RGDB_OBJECT_META_MAGIC       0x4F424A4Du /* "OBJM" */
#define RGDB_OBJECT_META_VERSION     1u
#define RGDB_OBJECT_TYPE_BTREE       1u
#define RGDB_OBJECT_META_PAYLOAD_LEN 32u
#define RGDB_OBJECT_META_OFFSET      48u

/* Dual superblock (pages 0 and 1; 128-byte header). */
#define RGDB_SUPERBLOCK_MAGIC        0x5247444250474D31ULL
#define RGDB_SUPERBLOCK_VERSION      1u
#define RGDB_SUPERBLOCK_HEADER_SIZE  128u
#define RGDB_SUPERBLOCK_CHECKSUM_OFF 120u
#define RGDB_SUPERBLOCK_TRAILER_OFF  124u
#define RGDB_SUPERBLOCK_TRAILER      0x53424752u /* "RGBS" in LE bytes */
#define RGDB_SUPERBLOCK_SLOT0        0u
#define RGDB_SUPERBLOCK_SLOT1        1u

typedef struct RgdbPageEnvelope {
    uint32_t magic;
    uint16_t version;
    uint16_t page_type;
    uint32_t flags;
    uint64_t page_id;
    uint64_t lsn;
} RgdbPageEnvelope;

typedef struct RgdbNodeHeader {
    uint32_t magic;
    uint16_t type;
    uint16_t nkeys;
    uint64_t next_page;
} RgdbNodeHeader;

typedef struct RgdbObjectMeta {
    uint64_t root_page;
    uint64_t height;
    uint64_t count;
    uint64_t max_keys;
} RgdbObjectMeta;

typedef struct RgdbSuperblock {
    uint32_t version;
    uint32_t page_size;
    uint64_t generation;
    uint64_t checkpoint_lsn;
    uint64_t next_lsn;
    uint64_t next_page_id;
    uint64_t free_head;
    uint64_t object_meta_page;
} RgdbSuperblock;

/* Explicit little-endian scalar helpers. */
void rgdb_put_u16_le(uint8_t *p, uint16_t v);
void rgdb_put_u32_le(uint8_t *p, uint32_t v);
void rgdb_put_u64_le(uint8_t *p, uint64_t v);
void rgdb_put_i64_le(uint8_t *p, int64_t v);
uint16_t rgdb_get_u16_le(const uint8_t *p);
uint32_t rgdb_get_u32_le(const uint8_t *p);
uint64_t rgdb_get_u64_le(const uint8_t *p);
int64_t rgdb_get_i64_le(const uint8_t *p);

/* CRC32C (Castagnoli, reflected polynomial 0x82F63B78). */
uint32_t rgdb_crc32c(const void *data, size_t len);

/* Common page envelope. */
uint32_t rgdb_format_page_crc(const uint8_t *page, size_t page_size);
int rgdb_format_page_init(uint8_t *page, size_t page_size, uint16_t page_type,
                          uint64_t page_id, uint64_t lsn);
int rgdb_format_page_validate(const uint8_t *page, size_t page_size,
                              uint64_t expected_page_id,
                              RgdbPageEnvelope *out);
int rgdb_format_page_finalize(uint8_t *page, size_t page_size,
                              uint64_t page_id, uint64_t lsn);

/* Free page payload. */
int rgdb_format_free_page_init(uint8_t *page, size_t page_size,
                               uint64_t page_id, uint64_t lsn,
                               uint64_t next_free);
int rgdb_format_free_page_get_next(const uint8_t *page, size_t page_size,
                                   uint64_t expected_page_id,
                                   uint64_t *out_next);

/* B-tree node page geometry and accessors. */
int rgdb_format_node_max_keys(size_t page_size);
int rgdb_format_node_sizes_fit(size_t page_size, int max_keys);
int rgdb_format_node_page_init(uint8_t *page, size_t page_size,
                               uint64_t page_id, uint16_t node_type,
                               uint64_t lsn);
int rgdb_format_node_header_decode(const uint8_t *page, size_t page_size,
                                   uint64_t expected_page_id, int max_keys,
                                   RgdbNodeHeader *out);
int rgdb_format_node_header_encode(uint8_t *page, size_t page_size,
                                   uint64_t expected_page_id, int max_keys,
                                   const RgdbNodeHeader *hdr);
int rgdb_format_node_clear_unused(uint8_t *page, size_t page_size,
                                  int max_keys, const RgdbNodeHeader *hdr);
int rgdb_format_node_validate(const uint8_t *page, size_t page_size,
                              uint64_t expected_page_id, int max_keys);
int rgdb_format_node_get_key(const uint8_t *page, size_t page_size,
                             int max_keys, uint32_t index, int64_t *out);
int rgdb_format_node_set_key(uint8_t *page, size_t page_size, int max_keys,
                             uint32_t index, int64_t key);
int rgdb_format_node_get_value(const uint8_t *page, size_t page_size,
                               int max_keys, uint32_t index, uint64_t *out);
int rgdb_format_node_set_value(uint8_t *page, size_t page_size, int max_keys,
                               uint32_t index, uint64_t value);
int rgdb_format_node_get_child(const uint8_t *page, size_t page_size,
                               int max_keys, uint32_t index, uint64_t *out);
int rgdb_format_node_set_child(uint8_t *page, size_t page_size, int max_keys,
                               uint32_t index, uint64_t child);
int rgdb_format_node_keys_move(uint8_t *page, size_t page_size, int max_keys,
                               uint32_t dst, uint32_t src, uint32_t count);
int rgdb_format_node_values_move(uint8_t *page, size_t page_size,
                                 int max_keys, uint32_t dst, uint32_t src,
                                 uint32_t count);
int rgdb_format_node_children_move(uint8_t *page, size_t page_size,
                                   int max_keys, uint32_t dst, uint32_t src,
                                   uint32_t count);

/* Object metadata page (decoupled from generic pager superblock). */
int rgdb_format_object_meta_page_encode(uint8_t *page, size_t page_size,
                                        uint64_t page_id, uint64_t lsn,
                                        const RgdbObjectMeta *meta);
int rgdb_format_object_meta_page_decode(const uint8_t *page, size_t page_size,
                                        uint64_t expected_page_id,
                                        RgdbObjectMeta *out);

/* Superblock slot encode/decode/validation. */
int rgdb_format_superblock_encode(uint8_t *page, size_t page_size,
                                  const RgdbSuperblock *sb);
int rgdb_format_superblock_decode(const uint8_t *page, size_t page_size,
                                  uint32_t expected_version,
                                  size_t expected_page_size,
                                  RgdbSuperblock *out);

#endif
