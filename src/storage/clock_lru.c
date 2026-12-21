#include "storage/clock_lru.h"

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct Lru {
    const os_vfs *vfs;
    os_file *file;
    size_t page_size;
    size_t slot_count;
    LruFrame *frames;
    uint8_t *arena;
    size_t clock_hand;
    LruWriteGate write_gate;
    void *write_gate_ctx;
};

static void reset_frame(LruFrame *frame) {
    if (frame == NULL) return;
    frame->page_id = 0;
    frame->valid = false;
    frame->dirty = false;
    frame->pin_count = 0;
    frame->ref_bit = false;
    frame->lsn = 0;
}

static int page_offset(const Lru *lru, uint64_t page_id, int64_t *out_offset) {
    uint64_t max_page;
    if (lru == NULL || out_offset == NULL || lru->page_size == 0) {
        return OS_ERROR;
    }
    max_page = (uint64_t)(INT64_MAX / (int64_t)lru->page_size);
    if (page_id > max_page) return OS_INVAL;
    *out_offset = (int64_t)(page_id * (uint64_t)lru->page_size);
    return OS_OK;
}

static int write_frame(Lru *lru, LruFrame *frame) {
    int64_t offset;
    int written;
    int rc;

    if (lru == NULL || lru->file == NULL || frame == NULL) return OS_ERROR;
    if (!frame->valid || !frame->dirty) return OS_OK;

    rc = page_offset(lru, frame->page_id, &offset);
    if (rc != OS_OK) return rc;

    if (lru->write_gate != NULL) {
        rc = lru->write_gate(lru->write_gate_ctx, frame->page_id, frame->lsn);
        if (rc != OS_OK) return rc;
    }

    written = lru->file->methods->write(lru->file, frame->data,
                                        (int)lru->page_size, offset);
    if (written < 0) return written;
    if (written != (int)lru->page_size) return OS_IOERR;

    frame->dirty = false;
    return OS_OK;
}

static int read_page(Lru *lru, uint64_t page_id, void *buf) {
    int64_t offset;
    int got;
    int rc;

    if (lru == NULL || lru->file == NULL || buf == NULL) return OS_ERROR;
    rc = page_offset(lru, page_id, &offset);
    if (rc != OS_OK) return rc;

    got = lru->file->methods->read(lru->file, buf,
                                   (int)lru->page_size, offset);
    if (got < 0) return got;
    if (got != (int)lru->page_size) return OS_IOERR;
    return OS_OK;
}

static LruFrame *find_frame(Lru *lru, uint64_t page_id) {
    size_t i;
    if (lru == NULL) return NULL;
    for (i = 0; i < lru->slot_count; i++) {
        if (lru->frames[i].valid && lru->frames[i].page_id == page_id) {
            return &lru->frames[i];
        }
    }
    return NULL;
}

static int frame_index(const Lru *lru, const LruFrame *frame) {
    size_t i;
    if (lru == NULL || frame == NULL || lru->frames == NULL) return -1;
    for (i = 0; i < lru->slot_count; i++) {
        if (&lru->frames[i] == frame) return (int)i;
    }
    return -1;
}

static LruFrame *clock_next_victim(Lru *lru) {
    size_t pass;
    size_t step;

    if (lru == NULL || lru->frames == NULL || lru->slot_count == 0) {
        return NULL;
    }

    for (pass = 0; pass < 2; pass++) {
        for (step = 0; step < lru->slot_count; step++) {
            LruFrame *frame = &lru->frames[lru->clock_hand];
            lru->clock_hand = (lru->clock_hand + 1) % lru->slot_count;

            if (!frame->valid) return frame;
            if (frame->pin_count > 0) continue;
            if (frame->ref_bit) {
                frame->ref_bit = false;
                continue;
            }
            return frame;
        }
    }
    return NULL;
}

int lru_open(const os_vfs *vfs, const char *path, size_t page_size,
             size_t slot_count, Lru **out_lru) {
    Lru *lru;
    os_file *file;
    size_t arena_size;
    size_t i;

    if (out_lru != NULL) *out_lru = NULL;
    if (vfs == NULL || path == NULL || out_lru == NULL) return OS_ERROR;
    if (vfs->open == NULL || vfs->os_file_size == 0) return OS_ERROR;
    if (page_size == 0 || page_size > (size_t)INT_MAX) return OS_INVAL;
    if (slot_count == 0 || slot_count > (size_t)INT_MAX) return OS_INVAL;
    if (slot_count > SIZE_MAX / page_size) return OS_INVAL;

    arena_size = page_size * slot_count;
    file = (os_file *)calloc(1, (size_t)vfs->os_file_size);
    if (file == NULL) return OS_NOMEM;

    {
        int rc = vfs->open(vfs, path, file, OS_OPEN_READWRITE, NULL);
        if (rc != OS_OK) {
            free(file);
            return rc;
        }
    }

    lru = (Lru *)calloc(1, sizeof(*lru));
    if (lru == NULL) {
        file->methods->close(file);
        free(file);
        return OS_NOMEM;
    }

    lru->frames = (LruFrame *)calloc(slot_count, sizeof(*lru->frames));
    lru->arena = (uint8_t *)calloc(1, arena_size);
    if (lru->frames == NULL || lru->arena == NULL) {
        free(lru->frames);
        free(lru->arena);
        free(lru);
        file->methods->close(file);
        free(file);
        return OS_NOMEM;
    }

    lru->vfs = vfs;
    lru->file = file;
    lru->page_size = page_size;
    lru->slot_count = slot_count;
    lru->clock_hand = 0;

    for (i = 0; i < slot_count; i++) {
        lru->frames[i].buf_id = (int)i;
        lru->frames[i].data = lru->arena + i * page_size;
        reset_frame(&lru->frames[i]);
    }

    *out_lru = lru;
    return OS_OK;
}

int lru_close_force(Lru *lru) {
    int rc = OS_OK;

    if (lru == NULL) return OS_OK;
    if (lru->file != NULL) {
        rc = lru->file->methods->close(lru->file);
        if (rc != OS_OK) return rc;
        free(lru->file);
        lru->file = NULL;
    }
    free(lru->arena);
    free(lru->frames);
    free(lru);
    return OS_OK;
}

int lru_close(Lru *lru) {
    int rc;
    if (lru == NULL) return OS_OK;
    rc = lru_flush_all(lru, true);
    if (rc != OS_OK) return rc;
    return lru_close_force(lru);
}

int lru_fetch(Lru *lru, uint64_t page_id, LruFrame **out_frame) {
    LruFrame *frame;
    int rc;

    if (out_frame != NULL) *out_frame = NULL;
    if (lru == NULL || lru->file == NULL || out_frame == NULL) {
        return OS_ERROR;
    }

    frame = find_frame(lru, page_id);
    if (frame != NULL) {
        if (frame->pin_count == INT_MAX) return OS_ERROR;
        frame->pin_count++;
        frame->ref_bit = true;
        *out_frame = frame;
        return OS_OK;
    }

    frame = clock_next_victim(lru);
    if (frame == NULL) return OS_BUSY;

    if (frame->valid && frame->dirty) {
        rc = write_frame(lru, frame);
        if (rc != OS_OK) return rc;
    }

    reset_frame(frame);
    rc = read_page(lru, page_id, frame->data);
    if (rc != OS_OK) return rc;

    frame->page_id = page_id;
    frame->valid = true;
    frame->dirty = false;
    frame->pin_count = 1;
    frame->ref_bit = true;
    frame->lsn = 0;
    *out_frame = frame;
    return OS_OK;
}

int lru_unpin(Lru *lru, LruFrame *frame, bool dirty) {
    if (frame_index(lru, frame) < 0) return OS_ERROR;
    if (!frame->valid) return OS_ERROR;
    if (frame->pin_count <= 0) return OS_ERROR;

    if (dirty) {
        frame->dirty = true;
        frame->ref_bit = true;
    }
    frame->pin_count--;
    return OS_OK;
}

int lru_flush(Lru *lru, LruFrame *frame) {
    if (frame_index(lru, frame) < 0) return OS_ERROR;
    if (!frame->valid) return OS_ERROR;
    return write_frame(lru, frame);
}

int lru_flush_all(Lru *lru, bool sync) {
    int rc = OS_OK;
    size_t i;

    if (lru == NULL || lru->file == NULL) return OS_ERROR;

    for (i = 0; i < lru->slot_count; i++) {
        LruFrame *frame = &lru->frames[i];
        if (frame->valid && frame->dirty) {
            int wrc = write_frame(lru, frame);
            if (wrc != OS_OK && rc == OS_OK) rc = wrc;
        }
    }

    if (sync) {
        int src = lru->file->methods->sync(lru->file, OS_SYNC_FULL);
        if (src != OS_OK && rc == OS_OK) rc = src;
    }
    return rc;
}

int lru_evict(Lru *lru) {
    LruFrame *victim;
    int rc;

    if (lru == NULL || lru->file == NULL) return OS_ERROR;
    victim = clock_next_victim(lru);
    if (victim == NULL) return OS_BUSY;

    if (victim->valid && victim->dirty) {
        rc = write_frame(lru, victim);
        if (rc != OS_OK) return rc;
    }
    reset_frame(victim);
    return OS_OK;
}

int lru_invalidate(Lru *lru, uint64_t page_id) {
    LruFrame *frame;
    int rc;

    if (lru == NULL || lru->file == NULL) return OS_ERROR;
    frame = find_frame(lru, page_id);
    if (frame == NULL) return OS_OK;
    if (frame->pin_count > 0) return OS_BUSY;

    if (frame->valid && frame->dirty) {
        rc = write_frame(lru, frame);
        if (rc != OS_OK) return rc;
    }
    reset_frame(frame);
    return OS_OK;
}

int lru_invalidate_all(Lru *lru) {
    size_t i;
    int rc;

    if (lru == NULL || lru->file == NULL) return OS_ERROR;
    for (i = 0; i < lru->slot_count; i++) {
        if (lru->frames[i].pin_count > 0) return OS_BUSY;
    }

    rc = lru_flush_all(lru, false);
    if (rc != OS_OK) return rc;

    for (i = 0; i < lru->slot_count; i++) {
        reset_frame(&lru->frames[i]);
    }
    return OS_OK;
}

int lru_store_page(Lru *lru, uint64_t page_id, const void *data, uint64_t lsn) {
    LruFrame *frame;
    int rc;

    if (lru == NULL || lru->file == NULL || data == NULL) return OS_ERROR;
    frame = find_frame(lru, page_id);
    if (frame != NULL) {
        if (frame->pin_count > 0) return OS_BUSY;
        memcpy(frame->data, data, lru->page_size);
        frame->dirty = true;
        frame->ref_bit = true;
        frame->lsn = lsn;
        return OS_OK;
    }

    frame = clock_next_victim(lru);
    if (frame == NULL) return OS_BUSY;
    if (frame->valid && frame->dirty) {
        rc = write_frame(lru, frame);
        if (rc != OS_OK) return rc;
    }

    reset_frame(frame);
    memcpy(frame->data, data, lru->page_size);
    frame->page_id = page_id;
    frame->valid = true;
    frame->dirty = true;
    frame->pin_count = 0;
    frame->ref_bit = true;
    frame->lsn = lsn;
    return OS_OK;
}

int lru_set_frame_lsn(Lru *lru, LruFrame *frame, uint64_t lsn) {
    if (frame_index(lru, frame) < 0) return OS_ERROR;
    if (!frame->valid) return OS_ERROR;
    frame->lsn = lsn;
    return OS_OK;
}

int lru_set_write_gate(Lru *lru, LruWriteGate gate, void *ctx) {
    if (lru == NULL) return OS_ERROR;
    lru->write_gate = gate;
    lru->write_gate_ctx = ctx;
    return OS_OK;
}

int lru_lookup(const Lru *lru, uint64_t page_id) {
    LruFrame *frame;
    if (lru == NULL || lru->frames == NULL) return -1;
    frame = find_frame((Lru *)lru, page_id);
    if (frame == NULL) return -1;
    return frame->buf_id;
}

size_t lru_slot_count(const Lru *lru) {
    return (lru != NULL) ? lru->slot_count : 0;
}

const LruFrame *lru_frame_at(const Lru *lru, size_t index) {
    if (lru == NULL || lru->frames == NULL || index >= lru->slot_count) {
        return NULL;
    }
    return &lru->frames[index];
}

void lru_print_pool(const Lru *lru) {
    size_t i;

    if (lru == NULL) {
        fprintf(stderr, "clock_lru: <null pool>\n");
        return;
    }

    fprintf(stderr, "clock_lru: %zu frames, page_size=%zu, clock_hand=%zu\n",
            lru->slot_count, lru->page_size, lru->clock_hand);
    for (i = 0; i < lru->slot_count; i++) {
        const LruFrame *frame = &lru->frames[i];
        fprintf(stderr,
                "  [%d] valid=%d dirty=%d pins=%d ref=%d page=%llu\n",
                frame->buf_id, (int)frame->valid, (int)frame->dirty,
                frame->pin_count, (int)frame->ref_bit,
                (unsigned long long)frame->page_id);
    }
}
