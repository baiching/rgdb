#include "storage/clock_lru.h"
#include "../rgdb_sysconf.h"
#include "common/logger.h"

#include <stdbool.h>
#include <stdio.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

static void setRefBit(BufferDesc *b, uint64_t v) {
  c89atomic_store_64(&b->refBit, v);
}

static int64_t refBitOf(const BufferDesc* b) {
    /* atomic load on a const object: the value is only observed here */
    return c89atomic_load_64((c89atomic_int64*)&b->refBit);
}

/* 
* Finds victim to evict in the cache 
* we go through the cache twice if first time we don't get hits
* set the bits to 0 if they are not pinned by others
*/
static BufferDesc* clockNextVictim(Lru* pool) {
    size_t i;

    /* TODO: to check if the page is pinned */

    for (i = 0; i < (size_t)rgdb_config_cacheTotalSlots * 2; i++) {
        BufferDesc* b = &pool->buffer[pool->clockHand];

        pool->clockHand = (pool->clockHand + 1) % (size_t)rgdb_config_cacheTotalSlots;

        if (!b->is_valid)
            return b;

        if (refBitOf(b) == 0)
            return b;

        setRefBit(b, 0); /* second chance */
    }

    return NULL;
}

static void resetFrame(BufferDesc *b) {

  if (b == NULL)
    return;
  
  b->is_valid = false;
  b->is_dirty = false;
  setRefBit(b, 0);
  memset(&b->tag, 0, sizeof(b->tag));

  if (b->data != NULL) {
    memset(b->data, 0, rgdb_config_pageSize);
  }

} 

/* ----------------- */
/* Currently it doesn't write to the disk */
/* this part is a TODO */
static int writePageToDisk(const BufferDesc* b) {
    (void)b;
    return 0;
}

static int flushFrame(BufferDesc* b) {
    if (b == NULL)
        return -1;
    if (!b->is_valid || !b->is_dirty)
        return 0;
    if (writePageToDisk(b) != 0) {
        LOG("clock_lru: write-back failed");
        return -1;
    }
    b->is_dirty = false;
    return 0;
}
/* ---------------------- */

/* claims an available frame */
static BufferDesc* allocFrame(Lru* pool, BufferTag* tag) {
    BufferDesc* b = clockNextVictim(pool); /* finding eviction victim */

    if (b == NULL) {
        LOG("No victim frames were found.\n");
        return NULL;
    }

    if (b->is_valid && b->is_dirty && flushFrame(b) != 0) {
        LOG("flushing failed.\n");
        return NULL;
    }

    resetFrame(b);
    b->tag = *tag; /* puting new tag values */
    b->is_valid = true;

    /* storage manager needs to be implemented */

    return b;
}

Lru *lruInit(void) {

  Lru *pool = calloc(1, sizeof(*pool));

  if (pool == NULL)
    return NULL;

  size_t arena_size = (size_t)rgdb_config_pageSize * rgdb_config_numOfPages;
  pool->arena = malloc(arena_size);

  if (pool->arena == NULL) {
    free(pool);
    return NULL;
  }

  memset(pool->arena, 0, arena_size);

  for (int i = 0; i < rgdb_config_cacheTotalSlots; i++) {

    pool->buffer[i].buf_id = i;
    pool->buffer[i].data = (uint8_t *)pool->arena + (size_t)i * rgdb_config_pageSize;
    resetFrame(&pool->buffer[i]);
  }

  pool->clockHand = 0;

  return pool;
}

int lruDestroy(Lru *pool) {
  if (pool == NULL) {
    LOG("Lru is already null");
    return -1;
  }

  lruFlush_all(pool); /* if not empty flush it all first */

  /* cleaning up pages individually */
  /*
  for (int i = 0; i < rgdb_config_cacheTotalSlots; i++){
    free(pool->buffer[i].data);
  }
  */
  free(pool->arena);

  free(pool); /* cleaning the whole thing */
  
  return 0;
}

int lruLookUp(Lru *pool, BufferTag *tag) {

  if (pool == NULL || tag == NULL) {
    return -1;
  }

  for (int i = 0; i < rgdb_config_cacheTotalSlots; i++) {
    BufferDesc *b = &pool->buffer[i];

    if (b->is_valid && b->tag.relNode == tag->relNode &&
        b->tag.blockNum == tag->blockNum) {
      return b->buf_id;
    }
  }
  return -1;
}


BufferDesc* lruGetDesciption(Lru* pool, int buf_id) {
    if (pool == NULL) return NULL;

    if (buf_id < 0 || buf_id >= rgdb_config_cacheTotalSlots)
    {
        return NULL;
    }

    BufferDesc* buf = &pool->buffer[buf_id];

    /* return null if the slot is empty */
    if (buf->is_valid == false) {
        LOG("the slot %d is empty or doesn't exist on the cache.\n", buf_id);
        return NULL;
    }
    /* if buffer_id is legit */
    return &pool->buffer[buf_id];
}

void* lruRead(Lru* pool, BufferTag* tag) {
    BufferDesc* b;
    int buf_id;

    if (pool == NULL || tag == NULL) {
        LOG("lru or buffer tag is empty.\n");
        return NULL;
    }

    buf_id = lruLookUp(pool, tag);

    if (buf_id >= 0) {
        b = &pool->buffer[buf_id];
    }
    else {
        b = allocFrame(pool, tag);

        if (b == NULL) {
            LOG("No frames are allocated.\n");
            return NULL;
        }
    }
    /* TODO: read from the disk */
    setRefBit(b, 1);

    return b->data;
}

void *lruWrite(Lru* pool, BufferTag* tag) {
    BufferDesc* b;
    int buf_id;

    if (pool == NULL || tag == NULL) {
        LOG("lru or buffer tag is empty.\n");
        return NULL;
    }

    buf_id = lruLookUp(pool, tag);

    if (buf_id >= 0 && (&pool->buffer[buf_id])->is_valid == true) {
        b = &pool->buffer[buf_id];
    }
    else {
        b = allocFrame(pool, tag);
        if (b == NULL) {
            LOG("No frames are allocated.\n");
            return NULL;
        }   
    }

    b->is_dirty = true;
    setRefBit(b, 1);
    return b;
}

int lruEvict(Lru* pool) {
    BufferDesc* victim;

    if (pool == NULL) {
        LOG("lruEvict::lru is empty.\n");
        return -1;
    }

    victim = clockNextVictim(pool);
    if (victim == NULL) {
        LOG("lruEvict::No Cache hits, no victims found.\n");
        return -1;
    }

    /* dirty victim must reach disk before it is reused */
    if (victim->is_valid && victim->is_dirty && flushFrame(victim) != 0) {
        LOG("lruEvict::Flushing failed.\n");
        return -1;
    }

    resetFrame(victim);
    return 0;
}

/* Just skeletons */
void lruFlush(Lru* pool, int buf_id) {
    if (pool == NULL)
        return;

    if (buf_id < 0 || buf_id >= rgdb_config_cacheTotalSlots)
        return;

    (void)flushFrame(&pool->buffer[buf_id]);
}

void lruFlush_all(Lru* pool) {
    int i;

    if (pool == NULL)
        return;

    for (i = 0; i < rgdb_config_cacheTotalSlots; i++) {
        if (flushFrame(&pool->buffer[i]) != 0)
            LOG("clock_lru: flush_all skipped a frame");
    }
}

/* ---------- */

void lruInvalidate(Lru* pool, int buf_id) {
    BufferDesc* b;

    if (pool == NULL) {
        LOG("Pool is empty. lruInValidate failed.\n");
        return;
    }

    if (buf_id < 0 || buf_id >= rgdb_config_cacheTotalSlots) {
        LOG("wrong buffer id. lruInValidate failed.\n");
        return;
    }

    b = &pool->buffer[buf_id];

    /* never silently drop dirty data */
    if (b->is_valid && b->is_dirty && flushFrame(b) != 0) {
        LOG("Flushing failed. lruInValidate failed.\n");
        return;
    }

    resetFrame(b);
}

void lruInvalidateAll(Lru* pool) {
    if (pool == NULL) {
        LOG("lruInvalidateAll::Pool is NULL.\n");
        return;
    }

    for (int i = 0; i < BUFFER_POOL_SIZE; i++)
        lruInvalidate(pool, i);
    LOG("lruInvalidateAll::Pool is Completely cleaned.\n");
}

void lruPrintPool(const Lru* pool) {
    int i;

    if (pool == NULL) {
        fprintf(stderr, "clock_lru: <null pool>\n");
        return;
    }

    fprintf(stderr,
        "clock_lru: %d frames, clockHand=%zu\n",
        (int)BUFFER_POOL_SIZE, pool->clockHand);

    for (i = 0; i < BUFFER_POOL_SIZE; i++) {
        const BufferDesc* b = &pool->buffer[i];

        fprintf(stderr,
            "  [%d] valid=%d dirty=%d ref=%lld tag=(rel=%llu, blk=%llu)\n",
            b->buf_id,
            (int)b->is_valid,
            (int)b->is_dirty,
            (long long)refBitOf(b),
            (unsigned long long)b->tag.relNode,
            (unsigned long long)b->tag.blockNum);
    }
}