#ifndef RGDB_MWAL_H
#define RGDB_MWAL_H
/*
 * mwal - VFS-backed single-writer write-ahead log.
 * Files: <dir>/mwal.meta (1024-byte header + user_meta_size bytes) and
 * <dir>/mwal.log (max_file_size ring), or <prefix>.mwal.{meta,log}.
 * Single writer, not thread-safe. Replay yields raw bytes, not interpreted
 * records. Truncated logs and corrupt metadata are detected on open.
 */

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#include "os/os.h"

typedef struct mwal_options_t mwal_options_t;	/* Options block. */
typedef struct mwal_t mwal_t;					/* Opaque WAL handle. */

#define MWAL_ERR_CALLOC_FAIL		-100	/* Internal allocation failed. */
#define MWAL_ERR_META_OPEN_FAIL		-101	/* Meta file could not be opened/sized/read. */
#define MWAL_ERR_LOG_OPEN_FAIL		-102	/* Log file could not be opened/truncated. */
#define MWAL_ERR_MISMATCH_LOG_SIZE  -103	/* Configured/expected ring size mismatch or truncation. */
#define MWAL_ERR_INVALID_OFFSET		-104	/* Offset outside the replayable window. */
#define MWAL_ERR_INVALID_ARG		-105	/* NULL or unusable argument. */
#define MWAL_ERR_CORRUPT_META		-106	/* Header magic or checksum mismatch. */
#define MWAL_ERR_UNSUPPORTED_VER	-107	/* Unknown header version. */
#define MWAL_ERR_IO					-108	/* VFS I/O failure. */
#define MWAL_ERR_CORRUPT_LOG		-109	/* Retained log checksum mismatch. */
#define MWAL_ERR_FAILED			-110	/* Earlier write/sync failed; reopen required. */
#define MWAL_ERR_FULL			-111	/* Append would overwrite retained log records. */

/* Rolling checksum over appended payloads. NULL disables it. */
typedef uint64_t mwal_cksm_func(uint64_t cksm, const unsigned char* log, uint64_t len);

struct mwal_options_t
{
	int create_ifNotExist;			/* Create the meta file if missing; the log is always created. */
	size_t max_file_size;			/* Log segment size; the file is preallocated to it and wraps. */
	size_t user_meta_size;			/* Bytes after the header; must not overflow with 1024. */
	size_t ring_cache_size;			/* Recent payload bytes kept in memory; 0 disables. */
	mwal_cksm_func* cksm_func;		/* NULL = no checksumming. */
	const char* log_prefix;			/* NULL = mwal.*; else <prefix>.mwal.{meta,log}. */
	int disallow_overwrite;		/* Non-zero: refuse appends that would wrap/lose retained bytes. */
};

/* New options: create_ifNotExist=1, max_file_size=1 GiB, rest 0/NULL. */
mwal_options_t* mwal_options_create(void);

/* Frees options; NULL is a no-op. */
void mwal_options_destroy(mwal_options_t* options);

/* Opens or creates the WAL using the default VFS. Options are copied. */
int mwal_open(const char* dir, const mwal_options_t* options, mwal_t** wal);

/* Opens or creates the WAL through an explicit VFS. Options are copied. */
int mwal_open_vfs(const os_vfs* vfs, const char* dir,
                  const mwal_options_t* options, mwal_t** wal);

/* User metadata area; NULL if user_meta_size == 0. Sync with mwal_sync_meta(). */
void* mwal_user_meta(mwal_t* wal);

/* Appends bytes. loglen == 0 is a no-op. With disallow_overwrite set, an
 * append that would wrap/lose retained bytes returns MWAL_ERR_FULL.
 * A failed write/sync marks the handle failed (MWAL_ERR_FAILED) until reopen. */
int mwal_append(mwal_t* wal, const void* log, size_t loglen);

/* Syncs log data, then writes and syncs metadata. */
int mwal_sync(mwal_t* wal);

/* Writes and syncs header and user metadata. */
int mwal_sync_meta(mwal_t* wal);

/*
 * Replay callback: receives one or two contiguous runs in logical order.
 * Returns bytes consumed from the supplied run (<= loglen). If it consumes a
 * prefix, replay resumes with the remaining bytes of that run.
 */
typedef size_t mwal_replay_logfunc(const void* log, size_t loglen, void* data);

/* Replays from offset. limit_len < 0 = to end, 0 = nothing, larger = clamped. */
int mwal_replay(mwal_t* wal, size_t offset, int64_t limit_len, mwal_replay_logfunc func, void* data);

/* Clears any cached file read state; returns 0 when none was active. */
int mwal_clear_replay_cache(mwal_t* wal);

/* Moves the window to [offset, offset) and sets the checksum; clears replay cache. */
int mwal_reset(mwal_t* wal, size_t offset, uint64_t cksm);

/* Reclaims a prefix: advances log_start_offset to new_start_offset (within
 * [start, end]) while preserving bytes after it. Syncs log data, then writes
 * and syncs metadata before returning so reclaimed space is safe to reuse.
 * On I/O failure the handle is marked failed; reopen is required. */
int mwal_reclaim_prefix(mwal_t* wal, size_t new_start_offset);

/* Logically trims the tail to new_end_offset (must be within the window).
 * Does not write or sync; the next synced append persists the trim. */
int mwal_trim_tail(mwal_t* wal, size_t new_end_offset);

/* Running checksum; 0 unless cksm_func or mwal_reset() set it. */
uint64_t mwal_cksm(mwal_t* wal);

/* First readable offset. */
size_t mwal_start_offset(mwal_t* wal);

/* Write-head offset. */
size_t mwal_end_offset(mwal_t* wal);

/* Closes and frees; does NOT flush. -1 on NULL. */
int mwal_close(mwal_t* wal);

/* Debug: dumps the ring cache to a VFS file. 0 or -1. */
int mwal_dump_ring_cache(mwal_t* wal, const char* file);

#endif
