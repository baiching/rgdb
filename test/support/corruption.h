/*
 * corruption.h - deterministic corruption utilities for a persisted FaultStore.
 *
 * All byte offsets are absolute offsets in a named backing-store file.
 * Generic helpers provide deterministic bit flips, fills, field patches,
 * truncation and file removal. The WAL helpers target the public WAL record
 * format v2 declared in src/include/storage/wal.h (48-byte explicit LE header,
 * payload of page entries, 8-byte CRC32C + trailer). If the WAL format changes,
 * update the implementation together with the regression tests that use it.
 */
#ifndef RGDB_TEST_CORRUPTION_H
#define RGDB_TEST_CORRUPTION_H

#include <stddef.h>
#include <stdint.h>

#include "fault_vfs.h"
#include "storage/wal.h"

#define CORRUPTION_WAL_MAGIC WAL_RECORD_MAGIC
#define CORRUPTION_WAL_TRAILER_MAGIC WAL_TRAILER_MAGIC
#define CORRUPTION_WAL_HEADER_SIZE WAL_RECORD_HEADER_SIZE
#define CORRUPTION_WAL_TRAILER_SIZE WAL_RECORD_TRAILER_SIZE

typedef struct CorruptionWalRecord {
    size_t offset;
    size_t length;
    uint64_t lsn;
    uint32_t count;
} CorruptionWalRecord;

/* Deterministic single-bit flip at byte offset, bit in [0,7]. */
int corruption_flip_bit(FaultStore *store, const char *path, size_t offset,
                        unsigned bit);
/* Flip count pseudo-random (deterministic from seed) bits in a byte range. */
int corruption_flip_bits(FaultStore *store, const char *path, size_t offset,
                         size_t count, uint32_t seed);
int corruption_xor_const(FaultStore *store, const char *path, size_t offset,
                         size_t len, uint8_t mask);
int corruption_fill(FaultStore *store, const char *path, size_t offset,
                    size_t len, uint8_t value);
int corruption_zero(FaultStore *store, const char *path, size_t offset,
                    size_t len);
int corruption_patch_u32(FaultStore *store, const char *path, size_t offset,
                         uint32_t value);
int corruption_patch_u64(FaultStore *store, const char *path, size_t offset,
                         uint64_t value);
int corruption_truncate(FaultStore *store, const char *path, size_t new_size);
int corruption_remove(FaultStore *store, const char *path);
int corruption_copy_file(const FaultStore *src, const char *src_path,
                         FaultStore *dst, const char *dst_path);

/* Scan sequentially from offset 0 for valid-looking WAL v2 records (header
 * magic/version/type and consistent lengths; does not require valid CRC).
 * Stops at the first record that does not parse. Returns number of records
 * found (may exceed max_out) or a negative OS_* error. */
int corruption_scan_wal_records(const uint8_t *data, size_t len,
                                size_t page_size, CorruptionWalRecord *out,
                                size_t max_out);

/* WAL-targeted corruptions using a record returned by the scanner. */
int corruption_wal_corrupt_header(FaultStore *store, const char *path,
                                  const CorruptionWalRecord *rec);
int corruption_wal_corrupt_payload(FaultStore *store, const char *path,
                                   const CorruptionWalRecord *rec,
                                   uint8_t xor_mask);
int corruption_wal_corrupt_checksum(FaultStore *store, const char *path,
                                    const CorruptionWalRecord *rec);
int corruption_wal_corrupt_trailer(FaultStore *store, const char *path,
                                   const CorruptionWalRecord *rec);
int corruption_wal_set_lsn(FaultStore *store, const char *path,
                           const CorruptionWalRecord *rec, uint64_t lsn);
int corruption_wal_set_count(FaultStore *store, const char *path,
                             const CorruptionWalRecord *rec, uint32_t count);
int corruption_wal_set_page_size(FaultStore *store, const char *path,
                                 const CorruptionWalRecord *rec,
                                 uint32_t page_size);
int corruption_wal_set_page_id(FaultStore *store, const char *path,
                               const CorruptionWalRecord *rec,
                               size_t page_index, size_t page_size,
                               uint64_t page_id);

#endif
