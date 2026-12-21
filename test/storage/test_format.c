/*
 * test_format.c - on-disk format contract tests: LE encoding, CRC32C,
 * page envelope, node/object-metadata roundtrips, dual superblock fallback,
 * format/page-size rejection, file-size checks, freelist bounds, and
 * checksum corruption detection.
 */
#include <os/os.h>
#include <storage/bptree_disk.h>
#include <storage/format.h>
#include <storage/pager.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures = 0;

#define CHECK(cond)                                                    \
    do {                                                               \
        if (!(cond)) {                                                 \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);     \
            failures++;                                                \
        }                                                              \
    } while (0)

#define CHECK_ERR(expr, expect)                                        \
    do {                                                               \
        int _rc = (expr);                                              \
        if (_rc != (expect)) {                                         \
            printf("FAIL %s:%d: %s = %d, expected %d\n",               \
                   __FILE__, __LINE__, #expr, _rc, (expect));           \
            failures++;                                                \
        }                                                              \
    } while (0)

static void remove_path(const os_vfs *vfs, const char *path) {
    if (vfs != NULL && path != NULL) (void)vfs->remove(vfs, path, 0);
}

static void cleanup_db(const os_vfs *vfs, const char *db, const char *wal) {
    char meta[128];
    char log[128];
    remove_path(vfs, db);
    remove_path(vfs, wal);
    snprintf(meta, sizeof(meta), "%s.mwal.meta", wal);
    snprintf(log, sizeof(log), "%s.mwal.log", wal);
    remove_path(vfs, meta);
    remove_path(vfs, log);
}

static int file_read_all(const os_vfs *vfs, const char *path,
                         uint8_t **out_data, size_t *out_len) {
    os_file *f;
    int64_t size = 0;
    uint8_t *data;
    int rc;
    size_t done = 0;
    if (out_data == NULL || out_len == NULL) return OS_INVAL;
    *out_data = NULL;
    *out_len = 0;
    f = os_alloc_file(vfs);
    if (f == NULL) return OS_NOMEM;
    rc = vfs->open(vfs, path, f, OS_OPEN_READONLY, NULL);
    if (rc != OS_OK) {
        os_free_file(f);
        return rc;
    }
    rc = f->methods->file_size(f, &size);
    if (rc != OS_OK || size < 0) {
        (void)f->methods->close(f);
        os_free_file(f);
        return (rc == OS_OK) ? OS_IOERR : rc;
    }
    data = (uint8_t *)malloc((size_t)size + 1u);
    if (data == NULL) {
        (void)f->methods->close(f);
        os_free_file(f);
        return OS_NOMEM;
    }
    while (done < (size_t)size) {
        int n = f->methods->read(f, data + done, (int)((size_t)size - done),
                                 (int64_t)done);
        if (n <= 0) {
            rc = (n < 0) ? n : OS_IOERR;
            free(data);
            (void)f->methods->close(f);
            os_free_file(f);
            return rc;
        }
        done += (size_t)n;
    }
    (void)f->methods->close(f);
    os_free_file(f);
    *out_data = data;
    *out_len = (size_t)size;
    return OS_OK;
}

static int file_write_at(const os_vfs *vfs, const char *path,
                         int64_t offset, const void *buf, size_t len) {
    os_file *f = os_alloc_file(vfs);
    int rc;
    size_t done = 0;
    if (f == NULL) return OS_NOMEM;
    rc = vfs->open(vfs, path, f, OS_OPEN_READWRITE, NULL);
    if (rc != OS_OK) {
        os_free_file(f);
        return rc;
    }
    while (done < len) {
        int n = f->methods->write(f, (const uint8_t *)buf + done,
                                  (int)(len - done),
                                  offset + (int64_t)done);
        if (n <= 0) {
            rc = (n < 0) ? n : OS_IOERR;
            break;
        }
        done += (size_t)n;
    }
    if (rc == OS_OK) rc = f->methods->sync(f, OS_SYNC_FULL);
    {
        int crc = f->methods->close(f);
        if (rc == OS_OK && crc != OS_OK) rc = crc;
    }
    os_free_file(f);
    return rc;
}

static int file_append_byte(const os_vfs *vfs, const char *path,
                            uint8_t byte) {
    int64_t size = 0;
    os_file *f = os_alloc_file(vfs);
    int rc;
    if (f == NULL) return OS_NOMEM;
    rc = vfs->open(vfs, path, f, OS_OPEN_READWRITE, NULL);
    if (rc != OS_OK) {
        os_free_file(f);
        return rc;
    }
    rc = f->methods->file_size(f, &size);
    if (rc == OS_OK) {
        int n = f->methods->write(f, &byte, 1, size);
        rc = (n == 1) ? OS_OK : ((n < 0) ? n : OS_IOERR);
    }
    {
        int crc = f->methods->close(f);
        if (rc == OS_OK && crc != OS_OK) rc = crc;
    }
    os_free_file(f);
    return rc;
}

/* ------------------------------------------------------------------------- */

static void test_le_and_crc(void) {
    uint8_t b[8];
    rgdb_put_u16_le(b, 0x1234u);
    CHECK(b[0] == 0x34 && b[1] == 0x12);
    CHECK(rgdb_get_u16_le(b) == 0x1234u);

    rgdb_put_u32_le(b, 0x89ABCDEFu);
    CHECK(b[0] == 0xEF && b[1] == 0xCD && b[2] == 0xAB && b[3] == 0x89);
    CHECK(rgdb_get_u32_le(b) == 0x89ABCDEFu);

    rgdb_put_u64_le(b, 0x0123456789ABCDEFULL);
    CHECK(b[0] == 0xEF && b[7] == 0x01);
    CHECK(rgdb_get_u64_le(b) == 0x0123456789ABCDEFULL);

    rgdb_put_i64_le(b, (int64_t)-2);
    CHECK(rgdb_get_i64_le(b) == (int64_t)-2);

    /* Castagnoli CRC32C known vector and corruption sensitivity. */
    CHECK(rgdb_crc32c("123456789", 9) == 0xE3069283u);
    CHECK(rgdb_crc32c("123456788", 9) != 0xE3069283u);
    CHECK(rgdb_crc32c("", 0) == 0u);
}

static void test_page_envelope_and_node(void) {
    uint8_t page[512];
    RgdbPageEnvelope env;
    RgdbNodeHeader hdr;
    RgdbObjectMeta obj;
    RgdbObjectMeta obj_out;
    uint64_t next = 0;
    int64_t k = 0;
    uint64_t v = 0;
    int max_keys = rgdb_format_node_max_keys(512);

    CHECK(max_keys == 25);
    CHECK(rgdb_format_node_sizes_fit(512, 25) == 1);
    CHECK(rgdb_format_node_sizes_fit(512, 26) == 0);
    CHECK(rgdb_format_node_max_keys(128) < 0);

    CHECK_ERR(rgdb_format_page_init(page, 512, RGDB_PAGE_TYPE_BTREE_NODE,
                                    7, 9),
              OS_OK);
    CHECK_ERR(rgdb_format_page_validate(page, 512, 7, &env), OS_OK);
    CHECK(env.page_id == 7 && env.lsn == 9 &&
          env.page_type == RGDB_PAGE_TYPE_BTREE_NODE);
    CHECK_ERR(rgdb_format_page_validate(page, 512, 8, &env), OS_IOERR);
    page[100] ^= 0x01u;
    CHECK_ERR(rgdb_format_page_validate(page, 512, 7, &env), OS_IOERR);
    CHECK_ERR(rgdb_format_page_finalize(page, 512, 7, 10), OS_OK);
    CHECK_ERR(rgdb_format_page_validate(page, 512, 7, &env), OS_OK);
    CHECK(env.lsn == 10);
    page[0] ^= 0xFFu;
    CHECK_ERR(rgdb_format_page_validate(page, 512, 7, &env), OS_IOERR);

    /* Free page payload at offset 48 and bounds checks. */
    CHECK_ERR(rgdb_format_free_page_init(page, 512, 4, 5, 9), OS_OK);
    CHECK_ERR(rgdb_format_free_page_get_next(page, 512, 4, &next), OS_OK);
    CHECK(next == 9);
    CHECK_ERR(rgdb_format_free_page_get_next(page, 512, 5, &next), OS_IOERR);
    CHECK_ERR(rgdb_format_free_page_get_next(page, 32, 4, &next), OS_INVAL);
    page[60] ^= 0x10u;
    CHECK_ERR(rgdb_format_free_page_get_next(page, 512, 4, &next), OS_IOERR);

    /* Node page roundtrip and geometric bounds. */
    CHECK_ERR(rgdb_format_node_page_init(page, 512, 8,
                                         RGDB_NODE_TYPE_LEAF, 0),
              OS_OK);
    CHECK_ERR(rgdb_format_node_header_decode(page, 512, 8, max_keys, &hdr),
              OS_OK);
    CHECK(hdr.type == RGDB_NODE_TYPE_LEAF && hdr.nkeys == 0);
    hdr.nkeys = 3;
    hdr.next_page = 12;
    CHECK_ERR(rgdb_format_node_header_encode(page, 512, 8, max_keys, &hdr),
              OS_OK);
    CHECK_ERR(rgdb_format_node_set_key(page, 512, max_keys, 0, -5), OS_OK);
    CHECK_ERR(rgdb_format_node_set_key(page, 512, max_keys, 1, 10), OS_OK);
    CHECK_ERR(rgdb_format_node_set_value(page, 512, max_keys, 0, 100), OS_OK);
    CHECK_ERR(rgdb_format_node_set_value(page, 512, max_keys, 1, 200), OS_OK);
    CHECK_ERR(rgdb_format_node_set_child(page, 512, max_keys, 2, 33), OS_OK);
    CHECK_ERR(rgdb_format_node_get_key(page, 512, max_keys, 0, &k), OS_OK);
    CHECK(k == -5);
    CHECK_ERR(rgdb_format_node_get_key(page, 512, max_keys, 1, &k), OS_OK);
    CHECK(k == 10);
    CHECK_ERR(rgdb_format_node_get_value(page, 512, max_keys, 1, &v), OS_OK);
    CHECK(v == 200);
    CHECK_ERR(rgdb_format_node_get_child(page, 512, max_keys, 2, &v), OS_OK);
    CHECK(v == 33);
    CHECK_ERR(rgdb_format_node_get_key(page, 512, max_keys, 26, &k),
              OS_INVAL);
    CHECK_ERR(rgdb_format_node_get_value(page, 512, max_keys, 26, &v),
              OS_INVAL);
    CHECK_ERR(rgdb_format_node_get_child(page, 512, max_keys, 27, &v),
              OS_INVAL);
    CHECK_ERR(rgdb_format_node_keys_move(page, 512, max_keys, 1, 0, 2),
              OS_OK);
    CHECK_ERR(rgdb_format_node_get_key(page, 512, max_keys, 1, &k), OS_OK);
    CHECK(k == -5);
    CHECK_ERR(rgdb_format_node_header_decode(page, 512, 8, max_keys, &hdr),
              OS_OK);
    CHECK(hdr.nkeys == 3 && hdr.next_page == 12);
    CHECK_ERR(rgdb_format_page_finalize(page, 512, 8, 11), OS_OK);
    CHECK_ERR(rgdb_format_node_validate(page, 512, 8, max_keys), OS_OK);
    page[300] ^= 0x02u;
    CHECK_ERR(rgdb_format_node_validate(page, 512, 8, max_keys), OS_IOERR);
    CHECK_ERR(rgdb_format_node_validate(page, 512, 9, max_keys), OS_IOERR);

    /* Encoding a header with fewer keys zeroes vacated key/value slots. */
    CHECK_ERR(rgdb_format_node_page_init(page, 512, 20,
                                         RGDB_NODE_TYPE_LEAF, 0),
              OS_OK);
    CHECK_ERR(rgdb_format_node_header_decode(page, 512, 20, max_keys, &hdr),
              OS_OK);
    CHECK_ERR(rgdb_format_node_set_key(page, 512, max_keys, 0, 1), OS_OK);
    CHECK_ERR(rgdb_format_node_set_key(page, 512, max_keys, 1, 2), OS_OK);
    CHECK_ERR(rgdb_format_node_set_value(page, 512, max_keys, 0, 3), OS_OK);
    CHECK_ERR(rgdb_format_node_set_value(page, 512, max_keys, 1, 4), OS_OK);
    hdr.nkeys = 1;
    CHECK_ERR(rgdb_format_node_header_encode(page, 512, 20, max_keys, &hdr),
              OS_OK);
    CHECK_ERR(rgdb_format_node_get_key(page, 512, max_keys, 1, &k), OS_OK);
    CHECK(k == 0);
    CHECK_ERR(rgdb_format_node_get_value(page, 512, max_keys, 1, &v), OS_OK);
    CHECK(v == 0);
    CHECK_ERR(rgdb_format_node_page_init(page, 512, 21,
                                         RGDB_NODE_TYPE_INTERNAL, 0),
              OS_OK);
    CHECK_ERR(rgdb_format_node_header_decode(page, 512, 21, max_keys, &hdr),
              OS_OK);
    CHECK_ERR(rgdb_format_node_set_child(page, 512, max_keys, 0, 7), OS_OK);
    CHECK_ERR(rgdb_format_node_set_child(page, 512, max_keys, 1, 8), OS_OK);
    hdr.nkeys = 0;
    CHECK_ERR(rgdb_format_node_header_encode(page, 512, 21, max_keys, &hdr),
              OS_OK);
    CHECK_ERR(rgdb_format_node_get_child(page, 512, max_keys, 1, &v), OS_OK);
    CHECK(v == 0);
    CHECK_ERR(rgdb_format_node_get_key(page, 512, max_keys, 0, &k), OS_OK);
    CHECK(k == 0);

    /* Object metadata page roundtrip and checksum validation. */
    obj.root_page = 3;
    obj.height = 2;
    obj.count = 42;
    obj.max_keys = 25;
    CHECK_ERR(rgdb_format_object_meta_page_encode(page, 512, 2, 7, &obj),
              OS_OK);
    CHECK_ERR(rgdb_format_object_meta_page_decode(page, 512, 2, &obj_out),
              OS_OK);
    CHECK(memcmp(&obj, &obj_out, sizeof(obj)) == 0);
    CHECK_ERR(rgdb_format_object_meta_page_decode(page, 512, 3, &obj_out),
              OS_IOERR);
    page[70] ^= 0x80u;
    CHECK_ERR(rgdb_format_object_meta_page_decode(page, 512, 2, &obj_out),
              OS_IOERR);
}

static void test_superblock_validation(void) {
    uint8_t p0[512];
    RgdbSuperblock sb;
    RgdbSuperblock out;

    memset(&sb, 0, sizeof(sb));
    sb.version = RGDB_SUPERBLOCK_VERSION;
    sb.page_size = 512;
    sb.generation = 1;
    sb.checkpoint_lsn = 0;
    sb.next_lsn = 1;
    sb.next_page_id = RGDB_FIRST_DATA_PAGE_ID;
    sb.free_head = 0;
    sb.object_meta_page = RGDB_OBJECT_META_PAGE_ID;
    CHECK_ERR(rgdb_format_superblock_encode(p0, 512, &sb), OS_OK);
    CHECK_ERR(rgdb_format_superblock_decode(p0, 512,
                                            RGDB_SUPERBLOCK_VERSION, 512,
                                            &out),
              OS_OK);
    CHECK(out.generation == 1 && out.next_lsn == 1 &&
          out.object_meta_page == 2);

    CHECK_ERR(rgdb_format_superblock_decode(p0, 512, 2, 512, &out),
              OS_IOERR);
    CHECK_ERR(rgdb_format_superblock_decode(p0, 512,
                                            RGDB_SUPERBLOCK_VERSION, 1024,
                                            &out),
              OS_INVAL);
    p0[30] ^= 0x01u;
    CHECK_ERR(rgdb_format_superblock_decode(p0, 512,
                                            RGDB_SUPERBLOCK_VERSION, 512,
                                            &out),
              OS_IOERR);
    CHECK_ERR(rgdb_format_superblock_encode(p0, 512, &sb), OS_OK);
    p0[128] = 1;
    CHECK_ERR(rgdb_format_superblock_decode(p0, 512,
                                            RGDB_SUPERBLOCK_VERSION, 512,
                                            &out),
              OS_IOERR);
    sb.generation = 0;
    CHECK_ERR(rgdb_format_superblock_encode(p0, 512, &sb), OS_INVAL);
    sb.generation = 1;
    sb.version = 2;
    CHECK_ERR(rgdb_format_superblock_encode(p0, 512, &sb), OS_INVAL);
}

static void test_dual_superblock_fallback(const os_vfs *vfs) {
    int mode;
    for (mode = 0; mode < 2; mode++) {
        const char *db = (mode == 0) ? "fmt_dual_corrupt.db"
                                     : "fmt_dual_torn.db";
        const char *wal = (mode == 0) ? "fmt_dual_corrupt.wal"
                                      : "fmt_dual_torn.wal";
        BTree *tree = NULL;
        BTree *reopened = NULL;
        uint8_t *dbdata = NULL;
        size_t dblen = 0;
        RgdbSuperblock s0, s1;
        int v0, v1;
        int newest_slot;
        int i;
        uint8_t zero_page[512];

        cleanup_db(vfs, db, wal);
        CHECK_ERR(btree_create(vfs, db, wal, 512, 4, &tree), OS_OK);
        for (i = 0; i < 20; i++) {
            CHECK_ERR(btree_put(tree, i, (uint64_t)(i + 50)), OS_OK);
        }
        CHECK_ERR(btree_checkpoint(tree), OS_OK);
        for (i = 20; i < 25; i++) {
            CHECK_ERR(btree_put(tree, i, (uint64_t)(i + 50)), OS_OK);
        }
        CHECK_ERR(btree_checkpoint(tree), OS_OK);
        CHECK_ERR(btree_close(tree), OS_OK);
        tree = NULL;

        CHECK_ERR(file_read_all(vfs, db, &dbdata, &dblen), OS_OK);
        CHECK(dblen >= 1024);
        v0 = (rgdb_format_superblock_decode(dbdata, 512,
                                            RGDB_SUPERBLOCK_VERSION, 512,
                                            &s0) == OS_OK);
        v1 = (rgdb_format_superblock_decode(dbdata + 512, 512,
                                            RGDB_SUPERBLOCK_VERSION, 512,
                                            &s1) == OS_OK);
        CHECK(v0 && v1);
        if (v0 && v1) {
            newest_slot = (s0.generation > s1.generation) ? 0 : 1;
            if (mode == 0) {
                /* Corrupt one byte in the newest slot's header. */
                uint8_t bad = dbdata[(size_t)newest_slot * 512u + 30u] ^ 0x5Au;
                CHECK_ERR(file_write_at(vfs, db,
                                        (int64_t)newest_slot * 512 + 30,
                                        &bad, 1),
                          OS_OK);
            } else {
                /* Torn/zeroed newest slot. */
                memset(zero_page, 0, sizeof(zero_page));
                CHECK_ERR(file_write_at(vfs, db,
                                        (int64_t)newest_slot * 512,
                                        zero_page, sizeof(zero_page)),
                          OS_OK);
            }
            free(dbdata);
            dbdata = NULL;
            /* The completed checkpoints truncated the WAL; the older slot
             * has stale next_lsn/checkpoint_lsn and cannot describe the
             * persisted newer object metadata page, so fallback must be
             * rejected as corruption rather than silently using stale meta. */
            reopened = NULL;
            CHECK(btree_open(vfs, db, wal, 512, 4, &reopened) == OS_IOERR);
            CHECK(reopened == NULL);
        } else {
            free(dbdata);
        }

        /* Both superblocks invalid must fail explicitly. */
        CHECK_ERR(file_read_all(vfs, db, &dbdata, &dblen), OS_OK);
        memset(zero_page, 0, sizeof(zero_page));
        CHECK_ERR(file_write_at(vfs, db, 0, zero_page, sizeof(zero_page)),
                  OS_OK);
        CHECK_ERR(file_write_at(vfs, db, 512, zero_page, sizeof(zero_page)),
                  OS_OK);
        free(dbdata);
        reopened = NULL;
        CHECK(btree_open(vfs, db, wal, 512, 4, &reopened) != OS_OK);
        CHECK(reopened == NULL);
        cleanup_db(vfs, db, wal);
    }
}

static void test_fallback_with_wal_recovery(const os_vfs *vfs) {
    const char *db = "fmt_fallback_wal.db";
    const char *wal = "fmt_fallback_wal.wal";
    BTree *tree = NULL;
    BTree *reopened = NULL;
    uint8_t *dbdata = NULL;
    size_t dblen = 0;
    RgdbSuperblock s0, s1;
    int v0, v1;
    int newest_slot;
    uint64_t value = 0;
    uint8_t bad;
    int i;

    cleanup_db(vfs, db, wal);
    CHECK_ERR(btree_create(vfs, db, wal, 512, 4, &tree), OS_OK);
    for (i = 0; i < 15; i++) {
        CHECK_ERR(btree_put(tree, i, (uint64_t)(i + 100)), OS_OK);
    }
    CHECK_ERR(btree_checkpoint(tree), OS_OK);
    /* Commits after the checkpoint stay replayable in the retained WAL. */
    for (i = 15; i < 25; i++) {
        CHECK_ERR(btree_put(tree, i, (uint64_t)(i + 100)), OS_OK);
    }
    CHECK_ERR(btree_close(tree), OS_OK);
    tree = NULL;

    CHECK_ERR(file_read_all(vfs, db, &dbdata, &dblen), OS_OK);
    CHECK(dblen >= 1024);
    v0 = (rgdb_format_superblock_decode(dbdata, 512,
                                        RGDB_SUPERBLOCK_VERSION, 512,
                                        &s0) == OS_OK);
    v1 = (rgdb_format_superblock_decode(dbdata + 512, 512,
                                        RGDB_SUPERBLOCK_VERSION, 512,
                                        &s1) == OS_OK);
    CHECK(v0 && v1);
    if (v0 && v1) {
        newest_slot = (s0.generation > s1.generation) ? 0 : 1;
        bad = dbdata[(size_t)newest_slot * 512u + 30u] ^ 0x5Au;
        CHECK_ERR(file_write_at(vfs, db, (int64_t)newest_slot * 512 + 30,
                                &bad, 1),
                  OS_OK);
    }
    free(dbdata);
    dbdata = NULL;

    /* Older superblock + retained WAL covering the newer object page is a
     * valid crash-recovery state. Recover, then commit/checkpoint again and
     * verify no stale LSN/page allocation was reused. */
    CHECK_ERR(btree_open(vfs, db, wal, 512, 4, &reopened), OS_OK);
    if (reopened != NULL) {
        CHECK(btree_count(reopened) == 25);
        CHECK(btree_check_invariants(reopened));
        for (i = 0; i < 25; i++) {
            value = 0;
            CHECK_ERR(btree_get(reopened, i, &value), OS_OK);
            CHECK(value == (uint64_t)(i + 100));
        }
        CHECK_ERR(btree_put(reopened, 100, 999), OS_OK);
        CHECK_ERR(btree_checkpoint(reopened), OS_OK);
        CHECK(btree_count(reopened) == 26);
        CHECK_ERR(btree_close(reopened), OS_OK);
        reopened = NULL;
    }
    CHECK_ERR(btree_open(vfs, db, wal, 512, 4, &reopened), OS_OK);
    if (reopened != NULL) {
        CHECK(btree_count(reopened) == 26);
        CHECK(btree_check_invariants(reopened));
        CHECK_ERR(btree_get(reopened, 100, &value), OS_OK);
        CHECK(value == 999);
        CHECK_ERR(btree_close(reopened), OS_OK);
    }
    cleanup_db(vfs, db, wal);
}

static void patch_superblock_field(uint8_t *page, size_t off, uint32_t value) {
    uint32_t crc;
    rgdb_put_u32_le(page + off, value);
    crc = rgdb_crc32c(page, RGDB_SUPERBLOCK_CHECKSUM_OFF);
    rgdb_put_u32_le(page + RGDB_SUPERBLOCK_CHECKSUM_OFF, crc);
}

static void test_incompatible_format_rejected(const os_vfs *vfs) {
    const char *db = "fmt_incompat.db";
    const char *wal = "fmt_incompat.wal";
    Pager *pager = NULL;
    Pager *reopened = NULL;
    uint8_t *dbdata = NULL;
    size_t dblen = 0;

    /* Version 2 in both slots, with valid checksums. */
    cleanup_db(vfs, db, wal);
    CHECK_ERR(pager_create(vfs, db, wal, 512, 2, &pager), OS_OK);
    CHECK_ERR(pager_close(pager), OS_OK);
    CHECK_ERR(file_read_all(vfs, db, &dbdata, &dblen), OS_OK);
    CHECK(dblen >= 1024);
    patch_superblock_field(dbdata, 8, 2);
    patch_superblock_field(dbdata + 512, 8, 2);
    CHECK_ERR(file_write_at(vfs, db, 0, dbdata, 1024), OS_OK);
    free(dbdata);
    CHECK(pager_open(vfs, db, wal, 512, 2, &reopened) != OS_OK);
    CHECK(reopened == NULL);

    /* Page-size incompatibility in both slots, with valid checksums. */
    cleanup_db(vfs, db, wal);
    CHECK_ERR(pager_create(vfs, db, wal, 512, 2, &pager), OS_OK);
    CHECK_ERR(pager_close(pager), OS_OK);
    CHECK_ERR(file_read_all(vfs, db, &dbdata, &dblen), OS_OK);
    patch_superblock_field(dbdata, 12, 1024);
    patch_superblock_field(dbdata + 512, 12, 1024);
    CHECK_ERR(file_write_at(vfs, db, 0, dbdata, 1024), OS_OK);
    free(dbdata);
    CHECK(pager_open(vfs, db, wal, 512, 2, &reopened) != OS_OK);
    CHECK(reopened == NULL);
    cleanup_db(vfs, db, wal);
}

static void test_non_multiple_file_size(const os_vfs *vfs) {
    const char *db = "fmt_size.db";
    const char *wal = "fmt_size.wal";
    Pager *pager = NULL;
    Pager *reopened = NULL;

    cleanup_db(vfs, db, wal);
    CHECK_ERR(pager_create(vfs, db, wal, 512, 2, &pager), OS_OK);
    CHECK_ERR(pager_close(pager), OS_OK);
    CHECK_ERR(file_append_byte(vfs, db, 0xAB), OS_OK);
    CHECK_ERR(pager_open(vfs, db, wal, 512, 2, &reopened), OS_IOERR);
    CHECK(reopened == NULL);
    cleanup_db(vfs, db, wal);
}

static void test_freelist_and_metadata_bounds(const os_vfs *vfs) {
    const char *db = "fmt_free.db";
    const char *wal = "fmt_free.wal";
    Pager *pager = NULL;
    PagerTxn *txn = NULL;
    uint8_t *data = NULL;
    uint8_t page[512];
    uint64_t pid = 0;
    uint64_t next = 0;
    RgdbPageEnvelope env;
    RgdbSuperblock sb;
    RgdbObjectMeta obj;

    cleanup_db(vfs, db, wal);
    CHECK_ERR(pager_create(vfs, db, wal, 512, 4, &pager), OS_OK);

    /* First allocatable page is RGDB_FIRST_DATA_PAGE_ID (3). */
    CHECK_ERR(pager_txn_begin(pager, &txn), OS_OK);
    CHECK_ERR(pager_txn_alloc_page(txn, &pid, &data), OS_OK);
    CHECK(pid == RGDB_FIRST_DATA_PAGE_ID);
    CHECK_ERR(pager_txn_commit(txn), OS_OK);
    CHECK_ERR(pager_read_page(pager, pid, page), OS_OK);
    CHECK_ERR(rgdb_format_page_validate(page, 512, pid, &env), OS_OK);
    CHECK(env.page_type == RGDB_PAGE_TYPE_FREE);
    CHECK(env.lsn == 1);

    /* Free, verify free-page payload decode, then reuse. */
    CHECK_ERR(pager_txn_begin(pager, &txn), OS_OK);
    CHECK_ERR(pager_txn_free_page(txn, pid), OS_OK);
    CHECK_ERR(pager_txn_commit(txn), OS_OK);
    CHECK_ERR(pager_read_page(pager, pid, page), OS_OK);
    CHECK_ERR(rgdb_format_free_page_get_next(page, 512, pid, &next), OS_OK);
    CHECK(next == 0);
    CHECK_ERR(rgdb_format_page_validate(page, 512, pid, &env), OS_OK);
    CHECK(env.lsn == 2);

    CHECK_ERR(pager_txn_begin(pager, &txn), OS_OK);
    CHECK_ERR(pager_txn_alloc_page(txn, &pid, &data), OS_OK);
    CHECK(pid == RGDB_FIRST_DATA_PAGE_ID);
    CHECK_ERR(pager_txn_commit(txn), OS_OK);

    /* Reserved pages 0/1/2 reject modify/free; page 0 is readable metadata. */
    CHECK_ERR(pager_txn_begin(pager, &txn), OS_OK);
    CHECK_ERR(pager_txn_modify_page(txn, 0, &data), OS_INVAL);
    CHECK_ERR(pager_txn_modify_page(txn, 1, &data), OS_INVAL);
    CHECK_ERR(pager_txn_modify_page(txn, 2, &data), OS_INVAL);
    CHECK_ERR(pager_txn_free_page(txn, 0), OS_ERROR);
    CHECK_ERR(pager_txn_free_page(txn, 2), OS_ERROR);
    {
        const uint8_t *p0 = NULL;
        CHECK_ERR(pager_txn_read_page(txn, 0, &p0), OS_OK);
        CHECK(p0 != NULL);
        CHECK_ERR(rgdb_format_superblock_decode(
                      p0, 512, RGDB_SUPERBLOCK_VERSION, 512, &sb),
                  OS_OK);
        CHECK(sb.object_meta_page == RGDB_OBJECT_META_PAGE_ID);
    }
    pager_txn_abort(txn);

    /* Metadata page decodes as object metadata, not a btree page. */
    CHECK_ERR(pager_read_page(pager, RGDB_OBJECT_META_PAGE_ID, page), OS_OK);
    CHECK_ERR(rgdb_format_object_meta_page_decode(page, 512, 2, &obj), OS_OK);
    CHECK_ERR(rgdb_format_node_validate(page, 512, 2, 25), OS_IOERR);
    CHECK_ERR(rgdb_format_object_meta_page_decode(page, 512, 3, &obj),
              OS_IOERR);

    CHECK_ERR(pager_close(pager), OS_OK);
    cleanup_db(vfs, db, wal);
}

static void test_data_page_checksum_corruption(const os_vfs *vfs) {
    const char *db = "fmt_checksum.db";
    const char *wal = "fmt_checksum.wal";
    Pager *pager = NULL;
    Pager *reopened = NULL;
    PagerTxn *txn = NULL;
    uint8_t page[512];
    uint8_t *data = NULL;
    uint64_t pid = 0;
    RgdbNodeHeader h;
    uint8_t bad;

    cleanup_db(vfs, db, wal);
    CHECK_ERR(pager_create(vfs, db, wal, 512, 4, &pager), OS_OK);
    CHECK_ERR(pager_txn_begin(pager, &txn), OS_OK);
    CHECK_ERR(pager_txn_alloc_page(txn, &pid, &data), OS_OK);
    CHECK(pid == RGDB_FIRST_DATA_PAGE_ID);
    CHECK_ERR(rgdb_format_node_page_init(data, 512, pid,
                                         RGDB_NODE_TYPE_LEAF, 0),
              OS_OK);
    CHECK_ERR(rgdb_format_node_header_decode(data, 512, pid, 25, &h), OS_OK);
    h.nkeys = 1;
    CHECK_ERR(rgdb_format_node_header_encode(data, 512, pid, 25, &h), OS_OK);
    CHECK_ERR(rgdb_format_node_set_key(data, 512, 25, 0, 123), OS_OK);
    CHECK_ERR(rgdb_format_node_set_value(data, 512, 25, 0, 456), OS_OK);
    CHECK_ERR(pager_txn_commit(txn), OS_OK);
    CHECK_ERR(pager_checkpoint(pager), OS_OK);
    CHECK_ERR(pager_close(pager), OS_OK);
    pager = NULL;

    /* Corrupt a byte in the stored data page (checksum must catch it). */
    {
        uint8_t *dbdata = NULL;
        size_t dblen = 0;
        int64_t off = (int64_t)pid * 512 + 100;
        CHECK_ERR(file_read_all(vfs, db, &dbdata, &dblen), OS_OK);
        CHECK(dblen >= (size_t)off + 1u);
        if (dbdata != NULL && dblen >= (size_t)off + 1u) {
            bad = dbdata[off] ^ 0x40u;
            CHECK_ERR(file_write_at(vfs, db, off, &bad, 1), OS_OK);
        }
        free(dbdata);
    }

    /* WAL is empty after checkpoint, so only the corrupted page is read. */
    CHECK_ERR(pager_open(vfs, db, wal, 512, 4, &reopened), OS_OK);
    CHECK_ERR(pager_read_page(reopened, pid, page), OS_IOERR);
    /* In-memory metadata page and superblock remain readable/valid. */
    CHECK_ERR(pager_read_page(reopened, 0, page), OS_OK);
    CHECK_ERR(pager_close(reopened), OS_OK);
    cleanup_db(vfs, db, wal);
}

static void test_reopen_persistence(const os_vfs *vfs) {
    const char *db = "fmt_reopen.db";
    const char *wal = "fmt_reopen.wal";
    BTree *tree = NULL;
    uint64_t value = 0;
    Pager *pager = NULL;
    PagerTxn *txn = NULL;
    uint8_t *data = NULL;
    uint64_t pid = 0;
    int i;

    cleanup_db(vfs, db, wal);
    CHECK_ERR(btree_create(vfs, db, wal, 512, 4, &tree), OS_OK);
    for (i = 0; i < 40; i++) {
        CHECK_ERR(btree_put(tree, i, (uint64_t)(i * 7 + 1)), OS_OK);
    }
    CHECK_ERR(btree_close(tree), OS_OK);
    tree = NULL;
    CHECK_ERR(btree_open(vfs, db, wal, 512, 4, &tree), OS_OK);
    CHECK(btree_count(tree) == 40);
    CHECK(btree_check_invariants(tree));
    for (i = 0; i < 40; i++) {
        CHECK_ERR(btree_get(tree, i, &value), OS_OK);
        CHECK(value == (uint64_t)(i * 7 + 1));
    }
    CHECK_ERR(btree_close(tree), OS_OK);
    cleanup_db(vfs, db, wal);

    /* Free-list continuation across transactions, with page metadata. */
    CHECK_ERR(pager_create(vfs, db, wal, 512, 2, &pager), OS_OK);
    CHECK_ERR(pager_txn_begin(pager, &txn), OS_OK);
    CHECK_ERR(pager_txn_alloc_page(txn, &pid, &data), OS_OK);
    CHECK(pid == RGDB_FIRST_DATA_PAGE_ID);
    CHECK_ERR(pager_txn_commit(txn), OS_OK);
    CHECK_ERR(pager_close(pager), OS_OK);
    cleanup_db(vfs, db, wal);
}

int main(void) {
    const os_vfs *vfs = os_default_vfs();
    CHECK(vfs != NULL);
    if (vfs == NULL) return 1;
    printf("format vfs: %s\n", vfs->name);

    test_le_and_crc();
    test_page_envelope_and_node();
    test_superblock_validation();
    test_dual_superblock_fallback(vfs);
    test_fallback_with_wal_recovery(vfs);
    test_incompatible_format_rejected(vfs);
    test_non_multiple_file_size(vfs);
    test_freelist_and_metadata_bounds(vfs);
    test_data_page_checksum_corruption(vfs);
    test_reopen_persistence(vfs);

    if (failures == 0) {
        printf("format: ALL TESTS PASSED\n");
        return 0;
    }
    printf("format: %d FAILURES\n", failures);
    return 1;
}
