#ifndef RGDB_WAL_H
#define RGDB_WAL_H

#include <stddef.h>
#include <stdint.h>

#include "os/os.h"

/*
 * Full-page after-image WAL stored through os_vfs.
 *
 * Persisted record format (all integers fixed-width little-endian, no native
 * struct layout):
 *
 *   header (48 bytes)
 *     0  u32 magic                WAL_RECORD_MAGIC
 *     4  u16 format version       WAL_FORMAT_VERSION
 *     6  u16 record type          WAL_RECORD_TYPE_COMMIT
 *     8  u64 transaction id       (currently equal to the record LSN)
 *    16  u64 LSN                  strictly increasing per WAL
 *    24  u32 page count           >= 1
 *    28  u32 page size            must match the WAL's page size
 *    32  u64 payload length       page_count * (8 + page_size)
 *    40  u64 record length        header + payload + trailer
 *   payload (payload length bytes)
 *     per page: u64 page id, then page_size bytes of complete page image
 *   trailer (8 bytes)
 *     u32 CRC32C (Castagnoli) over header + payload
 *     u32 trailer magic           WAL_TRAILER_MAGIC
 *
 * One complete valid record is one atomically committed transaction. Records
 * are only considered committed after wal_sync_to() succeeds.
 *
 * Error codes returned by this module are OS_* codes or the WAL_ERR_* codes
 * below.
 */

#define WAL_ERR_FULL     (-1001) /* Append would exceed bounded WAL capacity. */
#define WAL_FULL         WAL_ERR_FULL
#define WAL_ERR_CORRUPT  (-1002) /* Invalid/corrupt/truncated WAL contents. */
#define WAL_ERR_FATAL    (-1003) /* Fatal I/O state; close and reopen required. */

#define WAL_FORMAT_VERSION       2u
#define WAL_RECORD_MAGIC         0x57414C32u /* "WAL2" */
#define WAL_TRAILER_MAGIC        0x57414C45u /* "WALE" */
#define WAL_RECORD_TYPE_COMMIT   1u
#define WAL_RECORD_HEADER_SIZE   48u
#define WAL_RECORD_TRAILER_SIZE  8u
#define WAL_RECORD_CRC_SIZE      4u

typedef struct Wal Wal;
typedef int (*WalReplayFn)(void *ctx, uint64_t lsn, uint64_t page_id,
                           const uint8_t *data, size_t len);

int wal_create(const os_vfs *vfs, const char *path, size_t page_size,
               Wal **out_wal);

/*
 * Opens and validates an existing WAL read-only (no writes/truncation during
 * open or replay). An incomplete final record is treated as a torn tail and
 * ignored/overwritable by the next append; corruption anywhere else, missing
 * files, format/page-size mismatch or unexpected truncation returns
 * WAL_ERR_CORRUPT (or an OS_* open error).
 */
int wal_open(const os_vfs *vfs, const char *path, size_t page_size,
             Wal **out_wal);
int wal_close(Wal *wal);

/*
 * Appends one complete transaction record. lsn must be non-zero and strictly
 * greater than the previous record's LSN. Returns WAL_ERR_FULL if the record
 * can never fit or would wrap over retained records. Returns WAL_ERR_FATAL if
 * a previous append/sync failed; the WAL is then unusable until reopened.
 */
int wal_append_txn(Wal *wal, uint64_t lsn, const uint64_t *page_ids,
                   const uint8_t **pages, size_t count);
int wal_sync_to(Wal *wal, uint64_t lsn);

/*
 * Validates every record header, LSN ordering, page id set and checksum before
 * invoking fn for any page. On failure no page is applied (deterministic and
 * retryable).
 *
 * wal_replay_from() still validates the entire retained window read-only
 * (including records <= checkpoint_lsn), but only applies pages belonging to
 * records with lsn > checkpoint_lsn. Callbacks receive the record LSN for
 * page-LSN idempotence. wal_replay() is equivalent to checkpoint_lsn == 0.
 */
int wal_replay(Wal *wal, WalReplayFn fn, void *ctx);
int wal_replay_from(Wal *wal, uint64_t checkpoint_lsn, WalReplayFn fn,
                    void *ctx);

/*
 * Safely reclaims retained records with LSN <= checkpoint_lsn. The checkpoint
 * must be durable (checkpoint_lsn <= durable coverage); records with LSN >
 * checkpoint_lsn are preserved and remain replayable. Metadata sync ordering is
 * handled internally. Returns OS_BUSY if an append is pending, OS_INVAL if the
 * checkpoint exceeds durable coverage, WAL_ERR_FATAL on I/O/sync failure
 * (reopen required), or OS_OK. Does not mutate the WAL on validation failure.
 */
int wal_reclaim(Wal *wal, uint64_t checkpoint_lsn);

/* Discards the entire retained window (checkpointed all records). */
int wal_truncate_empty(Wal *wal);

uint64_t wal_latest_lsn(const Wal *wal);
uint64_t wal_durable_lsn(const Wal *wal);
/* Highest LSN ever attempted or committed, including a recoverable LSN from a
 * torn final record. Used to avoid LSN reuse after recovery. */
uint64_t wal_highest_lsn(const Wal *wal);
uint64_t wal_size(const Wal *wal);
int wal_is_fatal(const Wal *wal);

/* Space accounting / checkpoint trigger helpers. */
uint64_t wal_capacity(const Wal *wal);
uint64_t wal_bytes_used(const Wal *wal);
uint64_t wal_bytes_remaining(const Wal *wal);
/* Returns non-zero when retained bytes >= max_bytes (auto-checkpoint hint). */
int wal_needs_checkpoint(const Wal *wal, uint64_t max_bytes);
/* Returns non-zero if a transaction of page_count full pages fits in the
 * current retained window without overwriting retained records. */
int wal_can_fit(const Wal *wal, size_t page_count);

#endif
