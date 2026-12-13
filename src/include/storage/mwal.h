#ifndef __MWAL__
#define __MWAL__
/*
 * mwal - single-file C99 write-ahead log.
 * Files: <dir>/mwal.meta (1024-byte header + user_meta_size bytes) and
 * <dir>/mwal.log (max_file_size ring), or <prefix>.mwal.{meta,log}.
 * Single writer, not thread-safe. Replay yields raw bytes, not records, and an
 * externally truncated log is zero-filled on reopen (not detected).
 */

#include <stdint.h>
#include <stdio.h>

typedef struct mwal_options_t mwal_options_t;	/* Options block. */
typedef struct mwal_t mwal_t;					/* Opaque WAL handle. */

#define MWAL_ERR_CALLOC_FAIL		-100	/* Internal allocation failed. */
#define MWAL_ERR_META_OPEN_FAIL		-101	/* Meta file could not be opened/sized/mapped. */
#define MWAL_ERR_LOG_OPEN_FAIL		-102	/* Log file could not be opened/preallocated/mapped. */
#define MWAL_ERR_MISMATCH_LOG_SIZE  -103	/* Reserved; not returned. */
#define MWAL_ERR_INVALID_OFFSET		-104	/* Offset outside the replayable window. */
#define MWAL_ERR_INVALID_ARG		-105	/* NULL or unusable argument. */
#define MWAL_ERR_CORRUPT_META		-106	/* Header magic or checksum mismatch. */
#define MWAL_ERR_UNSUPPORTED_VER	-107	/* Unknown header version. */

/* Rolling checksum over appended payloads; never run on replay. NULL disables it. */
typedef uint64_t mwal_cksm_func(uint64_t cksm, const unsigned char* log, uint64_t len);

struct mwal_options_t
{
	int create_ifNotExist;			/* Create the meta file if missing; the log is always created. */
	size_t max_file_size;			/* Log segment size; the file is preallocated to it and wraps. */
	size_t user_meta_size;			/* Bytes after the header; must not overflow with 1024. */
	size_t ring_cache_size;			/* Recent payload bytes kept in memory; 0 disables. */
	mwal_cksm_func* cksm_func;		/* NULL = no checksumming. */
	const char* log_prefix;			/* NULL = mwal.*; else <prefix>.mwal.{meta,log}. */
};

/* New options: create_ifNotExist=1, max_file_size=1 GiB, rest 0/NULL. */
mwal_options_t* mwal_options_create(void);

/* Frees options; NULL is a no-op. */
void mwal_options_destroy(mwal_options_t* options);

/* Opens or creates the WAL. options must not be NULL and is copied. 0 or MWAL_ERR_*. */
int mwal_open(const char* dir, const mwal_options_t* options, mwal_t** wal);

/* User metadata area; NULL if user_meta_size == 0. Sync with mwal_sync_meta(). */
void* mwal_user_meta(mwal_t* wal);

/* Appends bytes. loglen == 0 is a no-op; > max_file_size keeps only the last bytes. */
int mwal_append(mwal_t* wal, const void* log, size_t loglen);

/* Flushes the log (fdatasync / F_FULLFSYNC / _commit). 0, MWAL_ERR_INVALID_ARG or -1. */
int mwal_sync(mwal_t* wal);

/* Flushes the header and user metadata. 0, MWAL_ERR_INVALID_ARG or -1. */
int mwal_sync_meta(mwal_t* wal);

/* Replay callback: one or two contiguous runs; returns bytes consumed (<= loglen). */
typedef size_t mwal_replay_logfunc(const void* log, size_t loglen, void* data);

/* Replays from offset. limit_len < 0 = to end, 0 = nothing, larger = clamped. */
int mwal_replay(mwal_t* wal, size_t offset, int64_t limit_len, mwal_replay_logfunc func, void* data);

/* Drops the cached log mapping: 1 if released, 0 if none, MWAL_ERR_INVALID_ARG. */
int mwal_clear_replay_cache(mwal_t* wal);

/* Moves the window to [offset, offset) and sets the checksum; clears the replay cache. */
int mwal_reset(mwal_t* wal, size_t offset, uint64_t cksm);

/* Running checksum; 0 unless cksm_func or mwal_reset() set it. */
uint64_t mwal_cksm(mwal_t* wal);

/* First readable offset. */
size_t mwal_start_offset(mwal_t* wal);

/* Write-head offset. */
size_t mwal_end_offset(mwal_t* wal);

/* Closes and frees; does NOT flush. -1 on NULL. */
int mwal_close(mwal_t* wal);

/* Debug: dumps the ring cache to file. 0 or -1. */
int mwal_dump_ring_cache(mwal_t* wal, const char* file);

#endif // !__MWAL__
