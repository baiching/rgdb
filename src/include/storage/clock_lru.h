#ifndef RGDB_CLOCK_LRU_H
#define RGDB_CLOCK_LRU_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "os/os.h"

/*
 * CLOCK page cache backed by an os_vfs file.
 *
 * Threading: an Lru instance is not thread-safe. Callers must serialize all
 * calls on the same cache and must not modify page contents while a frame is
 * unpinned. Different Lru instances have no shared mutable state.
 *
 * Page identity is a uint64_t page_id; its byte offset is page_id*page_size.
 * fetch() only loads pages that already exist in the backing file. It does
 * not silently create zero-filled pages on EOF.
 */

typedef struct Lru Lru;

typedef struct LruFrame {
    int buf_id;
    uint64_t page_id;
    void *data;
    bool valid;
    bool dirty;
    int pin_count;
    bool ref_bit;
    uint64_t lsn;
} LruFrame;

typedef int (*LruWriteGate)(void *ctx, uint64_t page_id, uint64_t lsn);

/*
 * Opens an existing file through vfs and initialises a cache with slot_count
 * frames of page_size bytes each. On success stores the new cache in *out_lru.
 * Returns OS_OK or an OS_* error code.
 */
int lru_open(const os_vfs *vfs, const char *path, size_t page_size,
             size_t slot_count, Lru **out_lru);

/*
 * Flushes dirty pages, syncs the file, closes it, and frees the cache.
 * If flushing or syncing fails, returns the error and leaves the cache open
 * and usable so the caller can retry or call lru_close_force().
 */
int lru_close(Lru *lru);

/*
 * Explicit force-close: closes the file and frees the cache without flushing.
 * Unflushed dirty pages are discarded. Returns OS_OK or a close error.
 */
int lru_close_force(Lru *lru);

/*
 * Fetches a page and returns its pinned frame in *out_frame. On a miss the
 * page is read from the file; on contention/eviction a victim is written back
 * first. Returns OS_OK, OS_BUSY if every frame is pinned, or an OS_* error.
 * The loaded page must be released with lru_unpin().
 */
int lru_fetch(Lru *lru, uint64_t page_id, LruFrame **out_frame);

/*
 * Releases one pin on frame. If dirty is true, marks the page dirty.
 * Returns OS_OK or OS_ERROR for invalid arguments/unbalanced unpin.
 */
int lru_unpin(Lru *lru, LruFrame *frame, bool dirty);

/* Writes one dirty valid frame to the file. Clears dirty only on success. */
int lru_flush(Lru *lru, LruFrame *frame);

/*
 * Writes every dirty page. If sync is true, also calls file sync (full sync)
 * once after the writes. Returns the first OS_* error encountered.
 */
int lru_flush_all(Lru *lru, bool sync);

/* Evicts one unpinned frame using CLOCK, flushing it first if dirty. */
int lru_evict(Lru *lru);

/*
 * Drops a page from the cache by page_id. Flushes first if dirty; returns
 * OS_BUSY if the page is pinned. Missing pages are a no-op.
 */
int lru_invalidate(Lru *lru, uint64_t page_id);

/*
 * Drops all pages. Returns OS_BUSY if any frame is pinned; flushes dirty
 * pages first and does not drop any page on failure.
 */
int lru_invalidate_all(Lru *lru);

/* Writes a complete page image into the cache, marking it dirty at lsn. */
int lru_store_page(Lru *lru, uint64_t page_id, const void *data, uint64_t lsn);

/* Associates a page LSN with a valid frame and installs an optional write gate
 * invoked before any data-file writeback. */
int lru_set_frame_lsn(Lru *lru, LruFrame *frame, uint64_t lsn);
int lru_set_write_gate(Lru *lru, LruWriteGate gate, void *ctx);

/* Returns the resident frame id for page_id, or -1 if not resident. */
int lru_lookup(const Lru *lru, uint64_t page_id);

/* Diagnostics. */
size_t lru_slot_count(const Lru *lru);
const LruFrame *lru_frame_at(const Lru *lru, size_t index);
void lru_print_pool(const Lru *lru);

#endif
