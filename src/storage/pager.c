#include "storage/pager.h"

#include "storage/clock_lru.h"
#include "storage/format.h"
#include "storage/wal.h"

#include <limits.h>
#include <stdlib.h>
#include <string.h>

typedef struct TxnPage {
    uint64_t page_id;
    uint8_t *data;
    int dirty;
} TxnPage;

struct PagerTxn {
    Pager *pager;
    PagerMeta meta;
    int meta_dirty;
    TxnPage *pages;
    size_t count;
    size_t cap;
};

struct Pager {
    const os_vfs *vfs;
    Lru *lru;
    Wal *wal;
    size_t page_size;
    PagerMeta meta;
    int fatal;
    char *db_path;
    int superblock_slot;
};

/* ------------------------------------------------------------------------- */
/* Small helpers                                                             */
/* ------------------------------------------------------------------------- */

static char *dup_cstr(const char *s) {
    size_t n;
    char *out;
    if (s == NULL) return NULL;
    n = strlen(s) + 1;
    out = (char *)malloc(n);
    if (out != NULL) memcpy(out, s, n);
    return out;
}

static int valid_page_size(size_t page_size) {
    if (page_size < RGDB_PAGE_MIN_SIZE) return 0;
    if (page_size > (size_t)INT_MAX) return 0;
    if ((page_size & (page_size - 1u)) != 0) return 0;
    if (page_size < RGDB_SUPERBLOCK_HEADER_SIZE) return 0;
    return 1;
}

static uint64_t max_page_id(size_t page_size) {
    if (page_size == 0) return 0;
    return (uint64_t)(INT64_MAX / (int64_t)page_size);
}

static int write_exact(os_file *file, const void *buf, size_t len,
                       int64_t offset) {
    const uint8_t *p = (const uint8_t *)buf;
    size_t done = 0;
    while (done < len) {
        int n;
        if (len - done > (size_t)INT_MAX) return OS_INVAL;
        n = file->methods->write(file, p + done, (int)(len - done),
                                 offset + (int64_t)done);
        if (n < 0) return n;
        if (n == 0) return OS_IOERR;
        done += (size_t)n;
    }
    return OS_OK;
}

static int read_exact(os_file *file, void *buf, size_t len, int64_t offset) {
    uint8_t *p = (uint8_t *)buf;
    size_t done = 0;
    while (done < len) {
        int n;
        if (len - done > (size_t)INT_MAX) return OS_INVAL;
        n = file->methods->read(file, p + done, (int)(len - done),
                                offset + (int64_t)done);
        if (n < 0) return n;
        if (n == 0) return OS_IOERR;
        done += (size_t)n;
    }
    return OS_OK;
}

static int meta_to_superblock(const PagerMeta *meta, RgdbSuperblock *sb) {
    if (meta == NULL || sb == NULL) return OS_INVAL;
    sb->version = RGDB_SUPERBLOCK_VERSION;
    sb->page_size = meta->page_size;
    sb->generation = meta->generation;
    sb->checkpoint_lsn = meta->checkpoint_lsn;
    sb->next_lsn = meta->next_lsn;
    sb->next_page_id = meta->next_page_id;
    sb->free_head = meta->free_head;
    sb->object_meta_page = RGDB_OBJECT_META_PAGE_ID;
    return OS_OK;
}

static int meta_to_object(const PagerMeta *meta, RgdbObjectMeta *obj) {
    if (meta == NULL || obj == NULL) return OS_INVAL;
    obj->root_page = meta->root_page;
    obj->height = meta->height;
    obj->count = meta->count;
    obj->max_keys = meta->max_keys;
    return OS_OK;
}

static void meta_apply_superblock(PagerMeta *meta, const RgdbSuperblock *sb) {
    meta->magic = RGDB_PAGER_MAGIC;
    meta->version = RGDB_PAGER_VERSION;
    meta->page_size = sb->page_size;
    meta->next_page_id = sb->next_page_id;
    meta->free_head = sb->free_head;
    meta->next_lsn = sb->next_lsn;
    meta->checkpoint_lsn = sb->checkpoint_lsn;
    meta->generation = sb->generation;
    meta->object_meta_page = sb->object_meta_page;
}

static void meta_apply_object(PagerMeta *meta, const RgdbObjectMeta *obj) {
    meta->root_page = obj->root_page;
    meta->height = obj->height;
    meta->count = obj->count;
    meta->max_keys = obj->max_keys;
}

static int encode_meta_page(const Pager *pager, const PagerMeta *meta,
                            uint8_t *buf) {
    RgdbSuperblock sb;
    int rc = meta_to_superblock(meta, &sb);
    if (rc != OS_OK) return rc;
    return rgdb_format_superblock_encode(buf, pager->page_size, &sb);
}

static int encode_object_page(const Pager *pager, const PagerMeta *meta,
                              uint64_t lsn, uint8_t *buf) {
    RgdbObjectMeta obj;
    int rc = meta_to_object(meta, &obj);
    if (rc != OS_OK) return rc;
    return rgdb_format_object_meta_page_encode(
        buf, pager->page_size, RGDB_OBJECT_META_PAGE_ID, lsn, &obj);
}

static int write_superblock_slot(const os_vfs *vfs, const char *path,
                                 size_t page_size, int slot,
                                 const uint8_t *page) {
    os_file *file;
    int rc;
    if (vfs == NULL || path == NULL || page == NULL || slot < 0 || slot > 1) {
        return OS_INVAL;
    }
    file = (os_file *)calloc(1, (size_t)vfs->os_file_size);
    if (file == NULL) return OS_NOMEM;
    rc = vfs->open(vfs, path, file, OS_OPEN_READWRITE, NULL);
    if (rc != OS_OK) {
        free(file);
        return rc;
    }
    rc = write_exact(file, page, page_size,
                     (int64_t)slot * (int64_t)page_size);
    if (rc == OS_OK) rc = file->methods->sync(file, OS_SYNC_FULL);
    {
        int crc = file->methods->close(file);
        if (rc == OS_OK && crc != OS_OK) rc = crc;
    }
    free(file);
    return rc;
}

/* Read and validate the three fixed header pages (superblocks 0/1, objmeta). */
static int read_header_pages(const os_vfs *vfs, const char *path,
                             size_t page_size, uint8_t *p0, uint8_t *p1,
                             uint8_t *p2) {
    os_file *file;
    int64_t size = 0;
    int rc;
    if (vfs == NULL || path == NULL || page_size == 0) return OS_INVAL;
    file = (os_file *)calloc(1, (size_t)vfs->os_file_size);
    if (file == NULL) return OS_NOMEM;
    rc = vfs->open(vfs, path, file, OS_OPEN_READONLY, NULL);
    if (rc != OS_OK) {
        free(file);
        return rc;
    }
    rc = file->methods->file_size(file, &size);
    if (rc != OS_OK) goto out;
    if (size < (int64_t)(RGDB_FIRST_DATA_PAGE_ID * page_size)) {
        rc = OS_IOERR;
        goto out;
    }
    if ((uint64_t)size % (uint64_t)page_size != 0) {
        rc = OS_IOERR;
        goto out;
    }
    rc = read_exact(file, p0, page_size, 0);
    if (rc == OS_OK) rc = read_exact(file, p1, page_size, (int64_t)page_size);
    if (rc == OS_OK) {
        rc = read_exact(file, p2, page_size,
                        (int64_t)RGDB_OBJECT_META_PAGE_ID *
                            (int64_t)page_size);
    }
out:
    {
        int crc = file->methods->close(file);
        if (rc == OS_OK && crc != OS_OK) rc = crc;
    }
    free(file);
    return rc;
}

static int create_db_file(const os_vfs *vfs, const char *path,
                          size_t page_size, const uint8_t *p0,
                          const uint8_t *p1_zero, const uint8_t *p2) {
    os_file *file;
    int rc;
    file = (os_file *)calloc(1, (size_t)vfs->os_file_size);
    if (file == NULL) return OS_NOMEM;
    rc = vfs->open(vfs, path, file,
                   OS_OPEN_CREATE | OS_OPEN_READWRITE | OS_OPEN_EXCLUSIVE,
                   NULL);
    if (rc != OS_OK) {
        free(file);
        return rc;
    }
    rc = write_exact(file, p0, page_size, 0);
    if (rc == OS_OK) {
        rc = write_exact(file, p1_zero, page_size, (int64_t)page_size);
    }
    if (rc == OS_OK) {
        rc = write_exact(file, p2, page_size,
                         (int64_t)RGDB_OBJECT_META_PAGE_ID *
                             (int64_t)page_size);
    }
    if (rc == OS_OK) rc = file->methods->sync(file, OS_SYNC_FULL);
    {
        int crc = file->methods->close(file);
        if (rc == OS_OK && crc != OS_OK) rc = crc;
    }
    free(file);
    return rc;
}

static int pager_write_gate(void *ctx, uint64_t page_id, uint64_t lsn) {
    Pager *pager = (Pager *)ctx;
    (void)page_id;
    if (pager == NULL || pager->wal == NULL) return OS_ERROR;
    return (lsn <= wal_durable_lsn(pager->wal)) ? OS_OK : OS_BUSY;
}

/* ------------------------------------------------------------------------- */
/* WAL replay                                                                */
/* ------------------------------------------------------------------------- */

static int validate_replay_page(Pager *pager, uint64_t page_id,
                                const uint8_t *data, size_t len) {
    if (pager == NULL || data == NULL || len != pager->page_size) {
        return OS_IOERR;
    }
    if (page_id == 0) {
        RgdbSuperblock sb;
        int rc = rgdb_format_superblock_decode(data, pager->page_size,
                                               RGDB_SUPERBLOCK_VERSION,
                                               pager->page_size, &sb);
        if (rc != OS_OK) return OS_IOERR;
        if (sb.object_meta_page != RGDB_OBJECT_META_PAGE_ID) {
            return OS_IOERR;
        }
        return OS_OK;
    }
    if (page_id == 1) return OS_IOERR;
    if (page_id == RGDB_OBJECT_META_PAGE_ID) {
        RgdbObjectMeta obj;
        int rc = rgdb_format_object_meta_page_decode(
            data, pager->page_size, RGDB_OBJECT_META_PAGE_ID, &obj);
        return (rc == OS_OK) ? OS_OK : OS_IOERR;
    }
    {
        RgdbPageEnvelope env;
        int rc = rgdb_format_page_validate(data, pager->page_size, page_id,
                                           &env);
        if (rc != OS_OK) return OS_IOERR;
        if (env.page_type != RGDB_PAGE_TYPE_BTREE_NODE &&
            env.page_type != RGDB_PAGE_TYPE_FREE) {
            return OS_IOERR;
        }
        return OS_OK;
    }
}

static int pager_replay_validate_cb(void *ctx, uint64_t lsn, uint64_t page_id,
                                    const uint8_t *data, size_t len) {
    Pager *pager = (Pager *)ctx;
    (void)lsn;
    return validate_replay_page(pager, page_id, data, len);
}

static int pager_replay_apply_cb(void *ctx, uint64_t lsn, uint64_t page_id,
                                 const uint8_t *data, size_t len) {
    Pager *pager = (Pager *)ctx;
    int rc;
    if (len != pager->page_size) return OS_IOERR;
    if (page_id == 0) {
        RgdbSuperblock sb;
        rc = rgdb_format_superblock_decode(data, pager->page_size,
                                           RGDB_SUPERBLOCK_VERSION,
                                           pager->page_size, &sb);
        if (rc != OS_OK) return OS_IOERR;
        if (sb.object_meta_page != RGDB_OBJECT_META_PAGE_ID) return OS_IOERR;
        meta_apply_superblock(&pager->meta, &sb);
        return OS_OK;
    }
    if (page_id == RGDB_OBJECT_META_PAGE_ID) {
        RgdbObjectMeta obj;
        rc = rgdb_format_object_meta_page_decode(
            data, pager->page_size, RGDB_OBJECT_META_PAGE_ID, &obj);
        if (rc != OS_OK) return OS_IOERR;
        meta_apply_object(&pager->meta, &obj);
        return lru_store_page(pager->lru, page_id, data, lsn);
    }
    rc = validate_replay_page(pager, page_id, data, len);
    if (rc != OS_OK) return rc;
    return lru_store_page(pager->lru, page_id, data, lsn);
}

/* ------------------------------------------------------------------------- */
/* Create / open / close / checkpoint                                        */
/* ------------------------------------------------------------------------- */

int pager_create(const os_vfs *vfs, const char *db_path, const char *wal_path,
                 size_t page_size, size_t slot_count, Pager **out_pager) {
    Pager *pager = NULL;
    Lru *lru = NULL;
    Wal *wal = NULL;
    uint8_t *p0 = NULL;
    uint8_t *p1 = NULL;
    uint8_t *p2 = NULL;
    int rc;

    if (out_pager != NULL) *out_pager = NULL;
    if (vfs == NULL || db_path == NULL || wal_path == NULL ||
        out_pager == NULL) {
        return OS_ERROR;
    }
    if (!valid_page_size(page_size)) return OS_INVAL;
    if (slot_count == 0 || slot_count > (size_t)INT_MAX ||
        slot_count > SIZE_MAX / page_size) {
        return OS_INVAL;
    }

    pager = (Pager *)calloc(1, sizeof(*pager));
    if (pager == NULL) return OS_NOMEM;
    pager->db_path = dup_cstr(db_path);
    p0 = (uint8_t *)calloc(1, page_size);
    p1 = (uint8_t *)calloc(1, page_size);
    p2 = (uint8_t *)calloc(1, page_size);
    if (pager->db_path == NULL || p0 == NULL || p1 == NULL || p2 == NULL) {
        rc = OS_NOMEM;
        goto fail;
    }

    pager->vfs = vfs;
    pager->page_size = page_size;
    pager->superblock_slot = (int)RGDB_SUPERBLOCK_SLOT0;
    pager->meta.magic = RGDB_PAGER_MAGIC;
    pager->meta.version = RGDB_PAGER_VERSION;
    pager->meta.page_size = (uint32_t)page_size;
    pager->meta.next_page_id = RGDB_FIRST_DATA_PAGE_ID;
    pager->meta.free_head = 0;
    pager->meta.root_page = 0;
    pager->meta.height = 1;
    pager->meta.count = 0;
    pager->meta.max_keys = 0;
    pager->meta.next_lsn = 1;
    pager->meta.checkpoint_lsn = 0;
    pager->meta.generation = 1;
    pager->meta.object_meta_page = RGDB_OBJECT_META_PAGE_ID;

    rc = encode_meta_page(pager, &pager->meta, p0);
    if (rc != OS_OK) goto fail;
    rc = encode_object_page(pager, &pager->meta, 0, p2);
    if (rc != OS_OK) goto fail;
    rc = create_db_file(vfs, db_path, page_size, p0, p1, p2);
    if (rc != OS_OK) goto fail;

    rc = lru_open(vfs, db_path, page_size, slot_count, &lru);
    if (rc != OS_OK) goto fail;
    pager->lru = lru;
    rc = wal_create(vfs, wal_path, page_size, &wal);
    if (rc != OS_OK) goto fail;
    pager->wal = wal;

    lru_set_write_gate(lru, pager_write_gate, pager);
    free(p0);
    free(p1);
    free(p2);
    *out_pager = pager;
    return OS_OK;

fail:
    free(p0);
    free(p1);
    free(p2);
    if (pager != NULL) {
        if (pager->wal != NULL) (void)wal_close(pager->wal);
        if (pager->lru != NULL) (void)lru_close_force(pager->lru);
        free(pager->db_path);
        free(pager);
    }
    return rc;
}

int pager_open(const os_vfs *vfs, const char *db_path, const char *wal_path,
               size_t page_size, size_t slot_count, Pager **out_pager) {
    Pager *pager = NULL;
    Lru *lru = NULL;
    Wal *wal = NULL;
    uint8_t *p0 = NULL;
    uint8_t *p1 = NULL;
    uint8_t *p2 = NULL;
    RgdbSuperblock sb0;
    RgdbSuperblock sb1;
    RgdbSuperblock selected;
    RgdbObjectMeta obj;
    RgdbPageEnvelope obj_env;
    uint64_t obj_lsn = 0;
    int valid0 = 0;
    int valid1 = 0;
    int selected_slot = 0;
    int rc;

    if (out_pager != NULL) *out_pager = NULL;
    if (vfs == NULL || db_path == NULL || wal_path == NULL ||
        out_pager == NULL) {
        return OS_ERROR;
    }
    if (!valid_page_size(page_size)) return OS_INVAL;
    if (slot_count == 0 || slot_count > (size_t)INT_MAX ||
        slot_count > SIZE_MAX / page_size) {
        return OS_INVAL;
    }

    p0 = (uint8_t *)calloc(1, page_size);
    p1 = (uint8_t *)calloc(1, page_size);
    p2 = (uint8_t *)calloc(1, page_size);
    if (p0 == NULL || p1 == NULL || p2 == NULL) {
        rc = OS_NOMEM;
        goto fail;
    }
    rc = read_header_pages(vfs, db_path, page_size, p0, p1, p2);
    if (rc != OS_OK) goto fail;

    if (rgdb_format_superblock_decode(p0, page_size, RGDB_SUPERBLOCK_VERSION,
                                      page_size, &sb0) == OS_OK) {
        valid0 = 1;
    }
    if (rgdb_format_superblock_decode(p1, page_size, RGDB_SUPERBLOCK_VERSION,
                                      page_size, &sb1) == OS_OK) {
        valid1 = 1;
    }
    if (!valid0 && !valid1) {
        rc = OS_IOERR;
        goto fail;
    }
    if (valid0 && valid1) {
        if (sb0.generation == sb1.generation) {
            if (memcmp(p0, p1, page_size) != 0) {
                rc = OS_IOERR;
                goto fail;
            }
            selected = sb0;
            selected_slot = (int)RGDB_SUPERBLOCK_SLOT0;
        } else if (sb0.generation > sb1.generation) {
            selected = sb0;
            selected_slot = (int)RGDB_SUPERBLOCK_SLOT0;
        } else {
            selected = sb1;
            selected_slot = (int)RGDB_SUPERBLOCK_SLOT1;
        }
    } else if (valid0) {
        selected = sb0;
        selected_slot = (int)RGDB_SUPERBLOCK_SLOT0;
    } else {
        selected = sb1;
        selected_slot = (int)RGDB_SUPERBLOCK_SLOT1;
    }

    if (selected.version != RGDB_SUPERBLOCK_VERSION ||
        selected.page_size != (uint32_t)page_size) {
        rc = OS_IOERR;
        goto fail;
    }
    if (selected.object_meta_page != RGDB_OBJECT_META_PAGE_ID) {
        rc = OS_IOERR;
        goto fail;
    }
    if (selected.free_head != 0 &&
        selected.free_head >= selected.next_page_id) {
        rc = OS_IOERR;
        goto fail;
    }
    rc = rgdb_format_object_meta_page_decode(p2, page_size,
                                             RGDB_OBJECT_META_PAGE_ID, &obj);
    if (rc != OS_OK) {
        rc = OS_IOERR;
        goto fail;
    }
    rc = rgdb_format_page_validate(p2, page_size, RGDB_OBJECT_META_PAGE_ID,
                                   &obj_env);
    if (rc != OS_OK) {
        rc = OS_IOERR;
        goto fail;
    }
    obj_lsn = obj_env.lsn;
    if (obj.root_page != 0 && obj.root_page < RGDB_FIRST_DATA_PAGE_ID) {
        rc = OS_IOERR;
        goto fail;
    }

    pager = (Pager *)calloc(1, sizeof(*pager));
    if (pager == NULL) {
        rc = OS_NOMEM;
        goto fail;
    }
    pager->db_path = dup_cstr(db_path);
    if (pager->db_path == NULL) {
        rc = OS_NOMEM;
        goto fail;
    }
    pager->vfs = vfs;
    pager->page_size = page_size;
    pager->superblock_slot = selected_slot;
    meta_apply_superblock(&pager->meta, &selected);
    meta_apply_object(&pager->meta, &obj);

    rc = lru_open(vfs, db_path, page_size, slot_count, &lru);
    if (rc != OS_OK) goto fail;
    pager->lru = lru;
    rc = wal_open(vfs, wal_path, page_size, &wal);
    if (rc != OS_OK) goto fail;
    pager->wal = wal;
    lru_set_write_gate(lru, pager_write_gate, pager);

    /* Stale-fallback guard: if the selected superblock's checkpoint predates
     * the persisted object metadata page, the WAL must retain records through
     * that page LSN (crash during checkpoint/superblock write). A completed
     * checkpoint truncated the WAL; falling back to an older superblock slot
     * after corruption/torn write of the newest slot therefore cannot describe
     * the persisted newer pages and is corruption, not a valid recovery. */
    if (obj_lsn > pager->meta.checkpoint_lsn &&
        wal_latest_lsn(wal) < obj_lsn) {
        rc = OS_IOERR;
        goto fail;
    }

    /* Phase A: validate every retained WAL page image read-only. */
    rc = wal_replay(wal, pager_replay_validate_cb, pager);
    if (rc != OS_OK) goto fail;

    /* Phase B: apply records newer than the durable checkpoint, then flush. */
    rc = wal_replay_from(wal, pager->meta.checkpoint_lsn,
                         pager_replay_apply_cb, pager);
    if (rc != OS_OK) goto fail;
    if (pager->meta.next_lsn == 0 ||
        (pager->meta.free_head != 0 &&
         pager->meta.free_head >= pager->meta.next_page_id) ||
        (pager->meta.root_page != 0 &&
         (pager->meta.root_page < RGDB_FIRST_DATA_PAGE_ID ||
          pager->meta.root_page >= pager->meta.next_page_id))) {
        rc = OS_IOERR;
        goto fail;
    }
    rc = lru_flush_all(lru, true);
    if (rc != OS_OK) goto fail;

    /* A torn final WAL record may have consumed an LSN without committing. */
    if (wal_highest_lsn(wal) >= pager->meta.next_lsn) {
        if (wal_highest_lsn(wal) == UINT64_MAX) {
            rc = WAL_ERR_CORRUPT;
            goto fail;
        }
        pager->meta.next_lsn = wal_highest_lsn(wal) + 1;
    }

    free(p0);
    free(p1);
    free(p2);
    *out_pager = pager;
    return OS_OK;

fail:
    free(p0);
    free(p1);
    free(p2);
    if (pager != NULL) {
        if (pager->wal != NULL) (void)wal_close(pager->wal);
        if (pager->lru != NULL) (void)lru_close_force(pager->lru);
        free(pager->db_path);
        free(pager);
    }
    return rc;
}

int pager_close(Pager *pager) {
    int rc = OS_OK;
    int first_err = OS_OK;
    if (pager == NULL) return OS_OK;
    if (pager->fatal || wal_is_fatal(pager->wal)) {
        (void)wal_close(pager->wal);
        (void)lru_close_force(pager->lru);
        free(pager->db_path);
        free(pager);
        return WAL_ERR_FATAL;
    }
    rc = wal_sync_to(pager->wal, wal_latest_lsn(pager->wal));
    if (rc != OS_OK) {
        pager->fatal = 1;
        first_err = rc;
    } else {
        rc = lru_flush_all(pager->lru, true);
        if (rc != OS_OK) {
            pager->fatal = 1;
            first_err = rc;
        }
    }
    rc = lru_close_force(pager->lru);
    if (rc != OS_OK && first_err == OS_OK) first_err = rc;
    rc = wal_close(pager->wal);
    if (rc != OS_OK && first_err == OS_OK) first_err = rc;
    free(pager->db_path);
    free(pager);
    return first_err;
}

int pager_checkpoint(Pager *pager) {
    uint8_t *sb_page = NULL;
    RgdbSuperblock sb;
    uint64_t lsn;
    uint64_t new_gen;
    int new_slot;
    int rc;

    if (pager == NULL) return OS_ERROR;
    if (pager->fatal || wal_is_fatal(pager->wal)) return WAL_ERR_FATAL;
    lsn = wal_latest_lsn(pager->wal);
    rc = wal_sync_to(pager->wal, lsn);
    if (rc != OS_OK) {
        pager->fatal = 1;
        return rc;
    }
    rc = lru_flush_all(pager->lru, true);
    if (rc != OS_OK) {
        pager->fatal = 1;
        return rc;
    }
    if (pager->meta.generation == UINT64_MAX) {
        pager->fatal = 1;
        return WAL_ERR_FATAL;
    }
    new_gen = pager->meta.generation + 1;
    new_slot = (pager->superblock_slot == (int)RGDB_SUPERBLOCK_SLOT0)
                   ? (int)RGDB_SUPERBLOCK_SLOT1
                   : (int)RGDB_SUPERBLOCK_SLOT0;
    sb_page = (uint8_t *)calloc(1, pager->page_size);
    if (sb_page == NULL) return OS_NOMEM;
    pager->meta.checkpoint_lsn = lsn;
    pager->meta.generation = new_gen;
    pager->meta.object_meta_page = RGDB_OBJECT_META_PAGE_ID;
    rc = meta_to_superblock(&pager->meta, &sb);
    if (rc == OS_OK) {
        rc = rgdb_format_superblock_encode(sb_page, pager->page_size, &sb);
    }
    if (rc == OS_OK) {
        rc = write_superblock_slot(pager->vfs, pager->db_path,
                                   pager->page_size, new_slot, sb_page);
    }
    free(sb_page);
    if (rc != OS_OK) {
        pager->fatal = 1;
        return rc;
    }
    pager->superblock_slot = new_slot;
    rc = wal_truncate_empty(pager->wal);
    if (rc != OS_OK) {
        pager->fatal = 1;
        return rc;
    }
    return OS_OK;
}

/* ------------------------------------------------------------------------- */
/* Page access                                                               */
/* ------------------------------------------------------------------------- */

size_t pager_page_size(const Pager *pager) {
    return (pager != NULL) ? pager->page_size : 0;
}

const PagerMeta *pager_meta(const Pager *pager) {
    if (pager == NULL) return NULL;
    if (pager->fatal || wal_is_fatal(pager->wal)) return NULL;
    return &pager->meta;
}

int pager_read_page(Pager *pager, uint64_t page_id, void *buf) {
    LruFrame *frame = NULL;
    int rc;
    if (pager == NULL || buf == NULL) return OS_ERROR;
    if (pager->fatal || wal_is_fatal(pager->wal)) return WAL_ERR_FATAL;
    if (page_id == 0) {
        rc = encode_meta_page(pager, &pager->meta, (uint8_t *)buf);
        return (rc == OS_OK) ? OS_OK : OS_IOERR;
    }
    if (page_id == 1) return OS_INVAL;
    if (page_id > max_page_id(pager->page_size)) return OS_INVAL;
    rc = lru_fetch(pager->lru, page_id, &frame);
    if (rc != OS_OK) return rc;
    if (page_id == RGDB_OBJECT_META_PAGE_ID) {
        RgdbObjectMeta obj;
        rc = rgdb_format_object_meta_page_decode(frame->data,
                                                 pager->page_size, page_id,
                                                 &obj);
    } else {
        RgdbPageEnvelope env;
        rc = rgdb_format_page_validate(frame->data, pager->page_size, page_id,
                                       &env);
        if (rc == OS_OK && env.page_type != RGDB_PAGE_TYPE_BTREE_NODE &&
            env.page_type != RGDB_PAGE_TYPE_FREE) {
            rc = OS_IOERR;
        }
    }
    if (rc != OS_OK) {
        (void)lru_unpin(pager->lru, frame, false);
        return OS_IOERR;
    }
    memcpy(buf, frame->data, pager->page_size);
    return lru_unpin(pager->lru, frame, false);
}

/* ------------------------------------------------------------------------- */
/* Transactions                                                              */
/* ------------------------------------------------------------------------- */

static int txn_find_page(const PagerTxn *txn, uint64_t page_id) {
    size_t i;
    for (i = 0; i < txn->count; i++) {
        if (txn->pages[i].page_id == page_id) return (int)i;
    }
    return -1;
}

static int txn_add_slot(PagerTxn *txn, uint64_t page_id, uint8_t *data,
                        int dirty, TxnPage **out_slot) {
    TxnPage *slot;
    if (txn->count == txn->cap) {
        size_t new_cap = (txn->cap == 0) ? 8 : txn->cap * 2;
        TxnPage *new_pages = (TxnPage *)realloc(
            txn->pages, new_cap * sizeof(TxnPage));
        if (new_pages == NULL) return OS_NOMEM;
        txn->pages = new_pages;
        txn->cap = new_cap;
    }
    slot = &txn->pages[txn->count++];
    slot->page_id = page_id;
    slot->data = data;
    slot->dirty = dirty;
    if (out_slot != NULL) *out_slot = slot;
    return OS_OK;
}

static int txn_ensure_slot(PagerTxn *txn, uint64_t page_id,
                           TxnPage **out_slot) {
    int idx = txn_find_page(txn, page_id);
    uint8_t *data;
    int rc;
    if (idx >= 0) {
        *out_slot = &txn->pages[idx];
        return OS_OK;
    }
    data = (uint8_t *)calloc(1, txn->pager->page_size);
    if (data == NULL) return OS_NOMEM;
    rc = txn_add_slot(txn, page_id, data, 0, out_slot);
    if (rc != OS_OK) free(data);
    return rc;
}

static int txn_load_slot(PagerTxn *txn, uint64_t page_id, TxnPage **out_slot) {
    int idx = txn_find_page(txn, page_id);
    uint8_t *data;
    int rc;
    if (idx >= 0) {
        *out_slot = &txn->pages[idx];
        return OS_OK;
    }
    if (page_id == 1) return OS_INVAL;
    if (page_id > max_page_id(txn->pager->page_size)) return OS_INVAL;
    data = (uint8_t *)malloc(txn->pager->page_size);
    if (data == NULL) return OS_NOMEM;
    if (page_id == 0) {
        rc = encode_meta_page(txn->pager, &txn->meta, data);
        if (rc != OS_OK) rc = OS_IOERR;
    } else {
        rc = pager_read_page(txn->pager, page_id, data);
    }
    if (rc != OS_OK) {
        free(data);
        return rc;
    }
    rc = txn_add_slot(txn, page_id, data, 0, out_slot);
    if (rc != OS_OK) free(data);
    return rc;
}

static int txn_blank_page_slot(PagerTxn *txn, uint64_t page_id,
                               TxnPage **out_slot) {
    TxnPage *slot;
    int rc = txn_ensure_slot(txn, page_id, &slot);
    if (rc != OS_OK) return rc;
    rc = rgdb_format_page_init(slot->data, txn->pager->page_size,
                               RGDB_PAGE_TYPE_FREE, page_id, 0);
    if (rc != OS_OK) return OS_IOERR;
    slot->dirty = 1;
    if (out_slot != NULL) *out_slot = slot;
    return OS_OK;
}

int pager_txn_begin(Pager *pager, PagerTxn **out_txn) {
    PagerTxn *txn;
    if (out_txn != NULL) *out_txn = NULL;
    if (pager == NULL || pager->lru == NULL || pager->wal == NULL ||
        out_txn == NULL) {
        return OS_ERROR;
    }
    if (pager->fatal || wal_is_fatal(pager->wal)) return WAL_ERR_FATAL;
    txn = (PagerTxn *)calloc(1, sizeof(*txn));
    if (txn == NULL) return OS_NOMEM;
    txn->pager = pager;
    txn->meta = pager->meta;
    *out_txn = txn;
    return OS_OK;
}

PagerMeta *pager_txn_meta(PagerTxn *txn) {
    if (txn == NULL || txn->pager == NULL) return NULL;
    if (txn->pager->fatal || wal_is_fatal(txn->pager->wal)) return NULL;
    txn->meta_dirty = 1;
    return &txn->meta;
}

int pager_txn_read_page(PagerTxn *txn, uint64_t page_id,
                        const uint8_t **out_data) {
    TxnPage *slot;
    int rc;
    if (txn == NULL || out_data == NULL) return OS_ERROR;
    if (txn->pager == NULL) return OS_ERROR;
    if (txn->pager->fatal || wal_is_fatal(txn->pager->wal)) {
        return WAL_ERR_FATAL;
    }
    rc = txn_load_slot(txn, page_id, &slot);
    if (rc != OS_OK) return rc;
    *out_data = slot->data;
    return OS_OK;
}

int pager_txn_modify_page(PagerTxn *txn, uint64_t page_id,
                          uint8_t **out_data) {
    TxnPage *slot;
    int rc;
    if (txn == NULL || out_data == NULL) return OS_ERROR;
    if (txn->pager == NULL) return OS_ERROR;
    if (txn->pager->fatal || wal_is_fatal(txn->pager->wal)) {
        return WAL_ERR_FATAL;
    }
    if (page_id < RGDB_FIRST_DATA_PAGE_ID) return OS_INVAL;
    if (page_id >= txn->meta.next_page_id) return OS_INVAL;
    rc = txn_load_slot(txn, page_id, &slot);
    if (rc != OS_OK) return rc;
    slot->dirty = 1;
    *out_data = slot->data;
    return OS_OK;
}

int pager_txn_alloc_page(PagerTxn *txn, uint64_t *out_page_id,
                         uint8_t **out_data) {
    uint64_t page_id;
    TxnPage *slot;
    Pager *pager;
    int rc;
    if (txn == NULL || out_page_id == NULL || out_data == NULL) {
        return OS_ERROR;
    }
    pager = txn->pager;
    if (pager == NULL) return OS_ERROR;
    if (pager->fatal || wal_is_fatal(pager->wal)) return WAL_ERR_FATAL;
    if (txn->meta.next_page_id < RGDB_FIRST_DATA_PAGE_ID) {
        txn->meta.next_page_id = RGDB_FIRST_DATA_PAGE_ID;
    }
    txn->meta_dirty = 1;
    if (txn->meta.free_head != 0) {
        TxnPage *free_slot;
        uint64_t next_free = 0;
        page_id = txn->meta.free_head;
        if (page_id < RGDB_FIRST_DATA_PAGE_ID ||
            page_id >= txn->meta.next_page_id) {
            return OS_IOERR;
        }
        rc = txn_load_slot(txn, page_id, &free_slot);
        if (rc != OS_OK) return rc;
        rc = rgdb_format_free_page_get_next(free_slot->data, pager->page_size,
                                            page_id, &next_free);
        if (rc != OS_OK) return OS_IOERR;
        if (next_free != 0 &&
            (next_free < RGDB_FIRST_DATA_PAGE_ID ||
             next_free >= txn->meta.next_page_id || next_free == page_id)) {
            return OS_IOERR;
        }
        txn->meta.free_head = next_free;
        rc = txn_blank_page_slot(txn, page_id, &slot);
        if (rc != OS_OK) return rc;
    } else {
        page_id = txn->meta.next_page_id;
        if (page_id < RGDB_FIRST_DATA_PAGE_ID || page_id == UINT64_MAX ||
            page_id > max_page_id(pager->page_size)) {
            return OS_NOMEM;
        }
        txn->meta.next_page_id++;
        rc = txn_blank_page_slot(txn, page_id, &slot);
        if (rc != OS_OK) return rc;
    }
    *out_page_id = page_id;
    *out_data = slot->data;
    return OS_OK;
}

int pager_txn_free_page(PagerTxn *txn, uint64_t page_id) {
    TxnPage *slot;
    Pager *pager;
    int rc;
    if (txn == NULL) return OS_ERROR;
    pager = txn->pager;
    if (pager == NULL) return OS_ERROR;
    if (pager->fatal || wal_is_fatal(pager->wal)) {
        return WAL_ERR_FATAL;
    }
    if (page_id < RGDB_FIRST_DATA_PAGE_ID ||
        page_id >= txn->meta.next_page_id) {
        return OS_ERROR;
    }
    rc = txn_load_slot(txn, page_id, &slot);
    if (rc != OS_OK) return rc;
    rc = rgdb_format_free_page_init(slot->data, pager->page_size, page_id, 0,
                                    txn->meta.free_head);
    if (rc != OS_OK) return OS_IOERR;
    slot->dirty = 1;
    txn->meta_dirty = 1;
    txn->meta.free_head = page_id;
    return OS_OK;
}

static void txn_free(PagerTxn *txn) {
    size_t i;
    if (txn == NULL) return;
    for (i = 0; i < txn->count; i++) free(txn->pages[i].data);
    free(txn->pages);
    free(txn);
}

void pager_txn_abort(PagerTxn *txn) {
    txn_free(txn);
}

int pager_txn_commit(PagerTxn *txn) {
    Pager *pager;
    uint64_t lsn;
    uint64_t *page_ids = NULL;
    const uint8_t **pages = NULL;
    size_t dirty_count = 0;
    size_t i;
    int rc;
    TxnPage *meta_slot = NULL;
    TxnPage *obj_slot = NULL;

    if (txn == NULL || txn->pager == NULL) return OS_ERROR;
    pager = txn->pager;
    if (pager->fatal || wal_is_fatal(pager->wal)) {
        txn_free(txn);
        return WAL_ERR_FATAL;
    }

    for (i = 0; i < txn->count; i++) {
        if (txn->pages[i].page_id >= RGDB_FIRST_DATA_PAGE_ID &&
            txn->pages[i].dirty) {
            dirty_count++;
        }
    }
    if (dirty_count == 0 && !txn->meta_dirty) {
        txn_free(txn);
        return OS_OK;
    }

    lsn = txn->meta.next_lsn;
    if (lsn == 0) lsn = 1;
    if (lsn == UINT64_MAX) {
        txn_free(txn);
        return WAL_ERR_FATAL;
    }
    txn->meta.next_lsn = lsn + 1;
    txn->meta_dirty = 1;
    txn->meta.object_meta_page = RGDB_OBJECT_META_PAGE_ID;

    /* Serialize the generic pager metadata (WAL page 0) and object metadata
     * page (page 2) explicitly; neither is a raw PagerMeta struct on disk. */
    rc = txn_ensure_slot(txn, 0, &meta_slot);
    if (rc != OS_OK) {
        txn_free(txn);
        return rc;
    }
    rc = encode_meta_page(pager, &txn->meta, meta_slot->data);
    if (rc != OS_OK) {
        txn_free(txn);
        return rc;
    }
    meta_slot->dirty = 1;

    rc = txn_ensure_slot(txn, RGDB_OBJECT_META_PAGE_ID, &obj_slot);
    if (rc != OS_OK) {
        txn_free(txn);
        return rc;
    }
    rc = encode_object_page(pager, &txn->meta, lsn, obj_slot->data);
    if (rc != OS_OK) {
        txn_free(txn);
        return rc;
    }
    obj_slot->dirty = 1;

    for (i = 0; i < txn->count; i++) {
        uint64_t pid = txn->pages[i].page_id;
        if (!txn->pages[i].dirty) continue;
        if (pid == 0 || pid == RGDB_OBJECT_META_PAGE_ID) continue;
        if (pid < RGDB_FIRST_DATA_PAGE_ID) {
            txn_free(txn);
            return OS_IOERR;
        }
        rc = rgdb_format_page_finalize(txn->pages[i].data, pager->page_size,
                                       pid, lsn);
        if (rc != OS_OK) {
            txn_free(txn);
            return OS_IOERR;
        }
    }

    dirty_count = 0;
    for (i = 0; i < txn->count; i++) {
        if (txn->pages[i].dirty) dirty_count++;
    }
    page_ids = (uint64_t *)malloc(dirty_count * sizeof(uint64_t));
    pages = (const uint8_t **)malloc(dirty_count * sizeof(const uint8_t *));
    if (page_ids == NULL || pages == NULL) {
        free(page_ids);
        free(pages);
        txn_free(txn);
        return OS_NOMEM;
    }
    {
        size_t n = 0;
        /* Put metadata records first for deterministic replay ordering. */
        for (i = 0; i < txn->count; i++) {
            if (txn->pages[i].dirty && txn->pages[i].page_id == 0) {
                page_ids[n] = 0;
                pages[n] = txn->pages[i].data;
                n++;
            }
        }
        for (i = 0; i < txn->count; i++) {
            if (txn->pages[i].dirty &&
                txn->pages[i].page_id == RGDB_OBJECT_META_PAGE_ID) {
                page_ids[n] = RGDB_OBJECT_META_PAGE_ID;
                pages[n] = txn->pages[i].data;
                n++;
            }
        }
        for (i = 0; i < txn->count; i++) {
            uint64_t pid = txn->pages[i].page_id;
            if (txn->pages[i].dirty && pid >= RGDB_FIRST_DATA_PAGE_ID) {
                page_ids[n] = pid;
                pages[n] = txn->pages[i].data;
                n++;
            }
        }
    }

    rc = wal_append_txn(pager->wal, lsn, page_ids, pages, dirty_count);
    if (rc == OS_OK) rc = wal_sync_to(pager->wal, lsn);
    if (rc != OS_OK) {
        if (rc == WAL_ERR_FATAL || wal_is_fatal(pager->wal)) {
            pager->fatal = 1;
            rc = WAL_ERR_FATAL;
        }
        free(page_ids);
        free(pages);
        txn_free(txn);
        return rc;
    }

    for (i = 0; i < dirty_count; i++) {
        if (page_ids[i] == 0) continue; /* generic superblock stays in WAL/slot */
        rc = lru_store_page(pager->lru, page_ids[i], pages[i], lsn);
        if (rc != OS_OK) break;
    }
    if (rc == OS_OK) {
        pager->meta = txn->meta;
    } else {
        /* Transaction is already durable in the WAL, but in-memory state
         * could not be updated. Fail stop; reopen recovers from WAL. */
        pager->fatal = 1;
        rc = WAL_ERR_FATAL;
    }
    free(page_ids);
    free(pages);
    txn_free(txn);
    return rc;
}
