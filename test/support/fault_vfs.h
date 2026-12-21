/*
 * fault_vfs.h - deterministic fault-injecting os_vfs mock with a persistent
 * in-memory backing store.
 *
 * The mock owns a named-file backing store (FaultStore). All file contents are
 * updated synchronously on write/truncate so a clone of the store is a byte
 * exact "power cut" image. Creating a fresh FaultVfs from that clone simulates
 * a process restart over the same persisted files without carrying any pager,
 * cache, or WAL objects across.
 *
 * Faults can be scheduled by exact 1-based operation call number, optionally
 * filtered to one path, or decided dynamically by a hook callback that sees
 * (op, path, offset, size, call_no). Supported failure shapes:
 *   - hard errors (OS_IOERR, OS_NOSPC, ...),
 *   - short reads / short writes (returns the shorter count),
 *   - zero-progress reads / writes (returns 0),
 *   - torn writes: silent prefix persistence or corrupted suffix,
 *   - crash points: return an error and set vfs->crashed.
 *
 * Every fault-injectable storage operation (FAULT_OP_OPEN, READ, WRITE,
 * TRUNCATE, SYNC, LOCK, UNLOCK, REMOVE, RENAME, DIRSYNC, SYNC_PARENT_DIR,
 * PREALLOCATE) is recorded in an ordered operation log with path, offset,
 * size, flags, fault mode and result for durability assertions. RENAME entries
 * also record the destination path in path2. Non-faultable metadata methods
 * (close, file_size, file_info, full_pathname, access, path_info, mkdir, rmdir,
 * randomness, sleep, current_time_ms) are intentionally not logged or counted.
 */
#ifndef RGDB_TEST_FAULT_VFS_H
#define RGDB_TEST_FAULT_VFS_H

#include <stddef.h>
#include <stdint.h>

#include "os/os.h"

#define FAULT_VFS_MAX_PATH 256
#define FAULT_VFS_MAX_RULES 128

typedef enum FaultOp {
    FAULT_OP_OPEN = 0,
    FAULT_OP_READ,
    FAULT_OP_WRITE,
    FAULT_OP_TRUNCATE,
    FAULT_OP_SYNC,
    FAULT_OP_LOCK,
    FAULT_OP_UNLOCK,
    FAULT_OP_REMOVE,
    FAULT_OP_DIRSYNC,
    FAULT_OP_RENAME,
    FAULT_OP_SYNC_PARENT_DIR,
    FAULT_OP_PREALLOCATE,
    FAULT_OP_COUNT
} FaultOp;

typedef enum FaultMode {
    FAULT_MODE_NONE = 0,
    FAULT_MODE_ERROR,
    FAULT_MODE_SHORT,
    FAULT_MODE_ZERO,
    FAULT_MODE_ENOSPC,
    FAULT_MODE_TORN_PREFIX,
    FAULT_MODE_TORN_SUFFIX
} FaultMode;

typedef struct FaultDecision {
    FaultMode mode;
    int err;
    int32_t param;
    int crash;
} FaultDecision;

typedef struct FaultStoreFile {
    char path[FAULT_VFS_MAX_PATH];
    uint8_t *data;
    size_t size;       /* Logical file size in bytes. */
    size_t cap;        /* Allocated backing capacity. */
    size_t reserved;   /* Preallocated block reservation (>= logical size when reported). */
    int is_dir;
} FaultStoreFile;

typedef struct FaultStore {
    FaultStoreFile *files;
    size_t count;
    size_t cap;
} FaultStore;

typedef struct FaultVfs FaultVfs;

typedef struct FaultFile {
    os_file base;
    FaultVfs *vfs;
    char path[FAULT_VFS_MAX_PATH];
    int flags;
    int lock_type;
    int closed;
} FaultFile;

typedef struct FaultRule {
    FaultOp op;
    char path[FAULT_VFS_MAX_PATH];   /* empty = any path */
    uint64_t call_no;                /* 1-based attempt number */
    int persistent;                  /* also applies to calls > call_no */
    int consumed;
    int use_success;                 /* match by successful-op threshold */
    uint64_t base_success;           /* op_success at arm time */
    uint64_t success_after;          /* failures start after this many */
    FaultDecision decision;
} FaultRule;

typedef struct FaultOpLogEntry {
    FaultOp op;
    uint64_t call_no;
    char path[FAULT_VFS_MAX_PATH];
    char path2[FAULT_VFS_MAX_PATH];  /* RENAME destination path (if any). */
    int64_t offset;
    int64_t size;
    int flags;
    FaultMode fault;
    int64_t result;
} FaultOpLogEntry;

/* hook fills *out (initialised to FAULT_MODE_NONE); set out->crash to mark a
 * simulated crash point. Setting out->crash alone is normalised to a hard
 * OS_IOERR error before the operation executes. The hook is called only if no
 * scheduled rule matched. */
typedef void (*FaultHookFn)(FaultVfs *vfs, FaultOp op, const char *path,
                            int64_t offset, int64_t size, uint64_t call_no,
                            void *ctx, FaultDecision *out);

struct FaultVfs {
    os_vfs os;
    FaultStore store;
    uint64_t op_calls[FAULT_OP_COUNT];
    uint64_t op_success[FAULT_OP_COUNT];
    FaultRule rules[FAULT_VFS_MAX_RULES];
    size_t rule_count;
    FaultHookFn hook;
    void *hook_ctx;
    FaultOpLogEntry *log;
    size_t log_count;
    size_t log_cap;
    int crashed;
    int open_files;                  /* successfully opened, not yet closed */
    uint64_t rng_state;
    int64_t clock_ms;
};

/* ---- Path helpers ------------------------------------------------------ */
/* Normalise separators to '/' for store/path matching. Returns OS_OK. */
int fault_vfs_norm_path(const char *path, char *out, size_t out_size);

/* ---- Backing store (persisted bytes) ----------------------------------- */
void fault_store_init(FaultStore *store);
void fault_store_destroy(FaultStore *store);
int fault_store_clone(const FaultStore *src, FaultStore *dst);
void fault_store_replace(FaultStore *dst, const FaultStore *src);

int fault_store_exists(const FaultStore *store, const char *path);
int fault_store_file_size(const FaultStore *store, const char *path,
                          size_t *out_size);
/* Reports max(explicit reservation, logical size) bytes reserved for path. */
int fault_store_reserved_size(const FaultStore *store, const char *path,
                              size_t *out_size);
/* Reserve at least size total bytes without changing logical size/size bytes. */
int fault_store_reserve_file(FaultStore *store, const char *path, size_t size);
int fault_store_read_file(const FaultStore *store, const char *path,
                          uint8_t **out_data, size_t *out_size);
int fault_store_write_file(FaultStore *store, const char *path,
                           const void *data, size_t size);
int fault_store_read_at(const FaultStore *store, const char *path,
                        size_t offset, void *out, size_t len,
                        size_t *out_got);
int fault_store_patch(FaultStore *store, const char *path, size_t offset,
                      const void *data, size_t len);
int fault_store_truncate_file(FaultStore *store, const char *path,
                              size_t new_size);
int fault_store_remove_file(FaultStore *store, const char *path);
int fault_store_list(const FaultStore *store, char *buf, size_t buf_size);

/* ---- Fault VFS lifecycle ----------------------------------------------- */
void fault_vfs_init(FaultVfs *vfs);
int fault_vfs_init_from_store(FaultVfs *vfs, const FaultStore *store);
void fault_vfs_destroy(FaultVfs *vfs);
int fault_vfs_snapshot(const FaultVfs *vfs, FaultStore *out_store);

/* ---- Fault configuration ----------------------------------------------- */
int fault_vfs_add_rule(FaultVfs *vfs, FaultOp op, const char *path,
                       uint64_t call_no, int persistent, FaultMode mode,
                       int err, int32_t param, int crash);
/* Fail every call after n successful operations of op (from now on). This
 * counts op_success increments, so failed attempts before or after arming do
 * not consume the success allowance. */
int fault_vfs_fail_after(FaultVfs *vfs, FaultOp op, uint64_t n_success,
                         int err);
int fault_vfs_fail_once(FaultVfs *vfs, FaultOp op, uint64_t call_no,
                        int err);
int fault_vfs_fail_once_path(FaultVfs *vfs, FaultOp op, const char *path,
                             uint64_t call_no, int err);
int fault_vfs_torn_write_once(FaultVfs *vfs, const char *path,
                              uint64_t call_no, int32_t prefix_bytes);
int fault_vfs_crash_at(FaultVfs *vfs, FaultOp op, const char *path,
                       uint64_t call_no);
int fault_vfs_crash_at_path(FaultVfs *vfs, FaultOp op, const char *path,
                            uint64_t call_no);
void fault_vfs_set_hook(FaultVfs *vfs, FaultHookFn hook, void *ctx);
void fault_vfs_clear_faults(FaultVfs *vfs);
int fault_vfs_crashed(const FaultVfs *vfs);
/* Number of currently open file handles (for resource-leak assertions). */
int fault_vfs_open_files(const FaultVfs *vfs);

/* ---- Counters / operation log ------------------------------------------ */
uint64_t fault_vfs_op_calls(const FaultVfs *vfs, FaultOp op);
uint64_t fault_vfs_op_success(const FaultVfs *vfs, FaultOp op);
void fault_vfs_clear_log(FaultVfs *vfs);
size_t fault_vfs_log_count(const FaultVfs *vfs);
const FaultOpLogEntry *fault_vfs_log_at(const FaultVfs *vfs, size_t index);
/* Returns 1 if any logged op matches all non-negative filters; -1 wildcard. */
int fault_vfs_log_has(const FaultVfs *vfs, int op, const char *path,
                      int64_t offset, int64_t size, int64_t result);
void fault_vfs_dump_log(const FaultVfs *vfs);

#endif
