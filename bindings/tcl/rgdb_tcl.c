/*
 * rgdb_tcl.c - Tcl 9 extension exposing the os.h low-level API.
 *
 * Flat commands accept opaque handle tokens returned by os_default_vfs and
 * os_alloc_file. All OS_* constants are also exposed as variables in the ::os
 * namespace.
 */

#include <tcl.h>
#include "os/os.h"

#include <limits.h>
#include <stdio.h>
#include <string.h>

#ifdef _WIN32
#define RGDB_TCL_EXPORT __declspec(dllexport)
#else
#define RGDB_TCL_EXPORT
#endif

typedef struct {
    const os_vfs* vfs;
} VfsHandle;

typedef struct {
    os_file* file;
    int open;
} FileHandle;

typedef struct {
    Tcl_HashTable vfs_table;
    Tcl_HashTable file_table;
    unsigned long next_vfs;
    unsigned long next_file;
} OsState;

static const char* os_error_name(int rc) {
    switch (rc) {
        case OS_OK: return "OS_OK";
        case OS_ERROR: return "OS_ERROR";
        case OS_BUSY: return "OS_BUSY";
        case OS_CANTOPEN: return "OS_CANTOPEN";
        case OS_NOMEM: return "OS_NOMEM";
        case OS_NOTFOUND: return "OS_NOTFOUND";
        case OS_PERM: return "OS_PERM";
        case OS_READONLY: return "OS_READONLY";
        case OS_IOERR: return "OS_IOERR";
        case OS_EXISTS: return "OS_EXISTS";
        case OS_NOTDIR: return "OS_NOTDIR";
        case OS_ISDIR: return "OS_ISDIR";
        case OS_NOSPC: return "OS_NOSPC";
        case OS_INVAL: return "OS_INVAL";
        default: return "OS_UNKNOWN";
    }
}

static int fail_os(Tcl_Interp* interp, const char* op, int rc) {
    const char* name = os_error_name(rc);
    Tcl_SetObjResult(interp,
        Tcl_ObjPrintf("%s failed: %s (%d)", op, name, rc));
    Tcl_SetErrorCode(interp, "RGDB", name, NULL);
    return TCL_ERROR;
}

static int fail_code(Tcl_Interp* interp, const char* code, const char* message) {
    Tcl_SetObjResult(interp, Tcl_NewStringObj(message, -1));
    Tcl_SetErrorCode(interp, "RGDB", code, NULL);
    return TCL_ERROR;
}

static int ok_result(Tcl_Interp* interp) {
    Tcl_SetObjResult(interp, Tcl_NewIntObj(OS_OK));
    return TCL_OK;
}

static int finish_status(Tcl_Interp* interp, const char* op, int rc) {
    if (rc == OS_OK) {
        return ok_result(interp);
    }
    return fail_os(interp, op, rc);
}

static int get_int_arg(Tcl_Interp* interp, Tcl_Obj* obj, int* out) {
    if (Tcl_GetIntFromObj(interp, obj, out) != TCL_OK) {
        Tcl_SetErrorCode(interp, "RGDB", "OS_INVAL", NULL);
        return TCL_ERROR;
    }
    return TCL_OK;
}

static int get_wide_arg(Tcl_Interp* interp, Tcl_Obj* obj, int64_t* out) {
    Tcl_WideInt wide = 0;
    if (Tcl_GetWideIntFromObj(interp, obj, &wide) != TCL_OK) {
        Tcl_SetErrorCode(interp, "RGDB", "OS_INVAL", NULL);
        return TCL_ERROR;
    }
    *out = (int64_t)wide;
    return TCL_OK;
}

static void delete_state(ClientData clientData, Tcl_Interp* interp) {
    OsState* st = (OsState*)clientData;
    Tcl_HashSearch search;
    Tcl_HashEntry* entry;
    (void)interp;

    if (st == NULL) {
        return;
    }

    entry = Tcl_FirstHashEntry(&st->file_table, &search);
    while (entry != NULL) {
        FileHandle* fh = (FileHandle*)Tcl_GetHashValue(entry);
        if (fh != NULL) {
            if (fh->open && fh->file != NULL && fh->file->methods != NULL) {
                (void)fh->file->methods->close(fh->file);
            }
            if (fh->file != NULL) {
                os_free_file(fh->file);
            }
            Tcl_Free((char*)fh);
        }
        entry = Tcl_NextHashEntry(&search);
    }
    Tcl_DeleteHashTable(&st->file_table);

    entry = Tcl_FirstHashEntry(&st->vfs_table, &search);
    while (entry != NULL) {
        VfsHandle* vh = (VfsHandle*)Tcl_GetHashValue(entry);
        Tcl_Free((char*)vh);
        entry = Tcl_NextHashEntry(&search);
    }
    Tcl_DeleteHashTable(&st->vfs_table);
    Tcl_Free((char*)st);
}

static VfsHandle* lookup_vfs(Tcl_Interp* interp, Tcl_Obj* obj) {
    OsState* st = (OsState*)Tcl_GetAssocData(interp, "rgdb_tcl", NULL);
    const char* key = Tcl_GetString(obj);
    Tcl_HashEntry* entry;

    if (st == NULL) {
        fail_code(interp, "INVALID_HANDLE", "rgdb_tcl: bridge state missing");
        return NULL;
    }
    entry = Tcl_FindHashEntry(&st->vfs_table, key);
    if (entry == NULL) {
        Tcl_SetObjResult(interp, Tcl_ObjPrintf("invalid vfs handle: %s", key));
        Tcl_SetErrorCode(interp, "RGDB", "INVALID_HANDLE", NULL);
        return NULL;
    }
    return (VfsHandle*)Tcl_GetHashValue(entry);
}

static FileHandle* lookup_file(Tcl_Interp* interp, Tcl_Obj* obj) {
    OsState* st = (OsState*)Tcl_GetAssocData(interp, "rgdb_tcl", NULL);
    const char* key = Tcl_GetString(obj);
    Tcl_HashEntry* entry;

    if (st == NULL) {
        fail_code(interp, "INVALID_HANDLE", "rgdb_tcl: bridge state missing");
        return NULL;
    }
    entry = Tcl_FindHashEntry(&st->file_table, key);
    if (entry == NULL) {
        Tcl_SetObjResult(interp, Tcl_ObjPrintf("invalid file handle: %s", key));
        Tcl_SetErrorCode(interp, "RGDB", "INVALID_HANDLE", NULL);
        return NULL;
    }
    return (FileHandle*)Tcl_GetHashValue(entry);
}

static int set_handle_result(Tcl_Interp* interp, Tcl_HashTable* table,
                             const char* prefix, unsigned long* counter,
                             void* value) {
    char token[64];
    Tcl_HashEntry* entry;
    int is_new = 0;

    snprintf(token, sizeof(token), "%s%lu", prefix, (*counter)++);
    entry = Tcl_CreateHashEntry(table, token, &is_new);
    Tcl_SetHashValue(entry, value);
    Tcl_SetObjResult(interp, Tcl_NewStringObj(token, -1));
    return TCL_OK;
}

static int cmd_os_default_vfs(ClientData clientData, Tcl_Interp* interp,
                              int objc, Tcl_Obj* const objv[]) {
    OsState* st = (OsState*)Tcl_GetAssocData(interp, "rgdb_tcl", NULL);
    VfsHandle* vh;
    (void)clientData;
    if (objc != 1) {
        Tcl_WrongNumArgs(interp, 1, objv, NULL);
        return TCL_ERROR;
    }
    vh = (VfsHandle*)Tcl_Alloc(sizeof(*vh));
    vh->vfs = os_default_vfs();
    return set_handle_result(interp, &st->vfs_table, "vfs", &st->next_vfs, vh);
}

static int cmd_os_alloc_file(ClientData clientData, Tcl_Interp* interp,
                             int objc, Tcl_Obj* const objv[]) {
    OsState* st = (OsState*)Tcl_GetAssocData(interp, "rgdb_tcl", NULL);
    VfsHandle* vh;
    FileHandle* fh;
    os_file* file;
    (void)clientData;

    if (objc != 2) {
        Tcl_WrongNumArgs(interp, 1, objv, "vfs");
        return TCL_ERROR;
    }
    vh = lookup_vfs(interp, objv[1]);
    if (vh == NULL) {
        return TCL_ERROR;
    }
    file = os_alloc_file(vh->vfs);
    if (file == NULL) {
        return fail_os(interp, "os_alloc_file", OS_NOMEM);
    }
    fh = (FileHandle*)Tcl_Alloc(sizeof(*fh));
    fh->file = file;
    fh->open = 0;
    return set_handle_result(interp, &st->file_table, "file", &st->next_file, fh);
}

static int cmd_os_free_file(ClientData clientData, Tcl_Interp* interp,
                            int objc, Tcl_Obj* const objv[]) {
    OsState* st = (OsState*)Tcl_GetAssocData(interp, "rgdb_tcl", NULL);
    FileHandle* fh;
    Tcl_HashEntry* entry;
    const char* key;
    int rc = OS_OK;
    (void)clientData;

    if (objc != 2) {
        Tcl_WrongNumArgs(interp, 1, objv, "file");
        return TCL_ERROR;
    }
    key = Tcl_GetString(objv[1]);
    fh = lookup_file(interp, objv[1]);
    if (fh == NULL) {
        return TCL_ERROR;
    }
    if (fh->open) {
        rc = fh->file->methods->close(fh->file);
        if (rc != OS_OK) {
            return fail_os(interp, "os_free_file", rc);
        }
        fh->open = 0;
    }
    os_free_file(fh->file);
    entry = Tcl_FindHashEntry(&st->file_table, key);
    if (entry != NULL) {
        Tcl_DeleteHashEntry(entry);
    }
    Tcl_Free((char*)fh);
    return ok_result(interp);
}

static int cmd_os_open(ClientData clientData, Tcl_Interp* interp,
                       int objc, Tcl_Obj* const objv[]) {
    VfsHandle* vh;
    FileHandle* fh;
    int flags = 0;
    int out_flags = 0;
    int rc;
    (void)clientData;

    if (objc != 5) {
        Tcl_WrongNumArgs(interp, 1, objv, "vfs path file flags");
        return TCL_ERROR;
    }
    vh = lookup_vfs(interp, objv[1]);
    if (vh == NULL) {
        return TCL_ERROR;
    }
    fh = lookup_file(interp, objv[3]);
    if (fh == NULL) {
        return TCL_ERROR;
    }
    if (get_int_arg(interp, objv[4], &flags) != TCL_OK) {
        return TCL_ERROR;
    }
    if (fh->open) {
        return fail_code(interp, "INVALID_STATE", "os_open: file handle is already open");
    }
    rc = vh->vfs->open(vh->vfs, Tcl_GetString(objv[2]), fh->file, flags,
                       &out_flags);
    if (rc != OS_OK) {
        fh->open = 0;
        return fail_os(interp, "os_open", rc);
    }
    fh->open = 1;
    Tcl_SetObjResult(interp, Tcl_NewIntObj(out_flags));
    return TCL_OK;
}

static int cmd_remove(ClientData clientData, Tcl_Interp* interp,
                      int objc, Tcl_Obj* const objv[]) {
    VfsHandle* vh;
    int sync_dir = 0;
    int rc;
    (void)clientData;

    if (objc != 4) {
        Tcl_WrongNumArgs(interp, 1, objv, "vfs path sync_dir");
        return TCL_ERROR;
    }
    vh = lookup_vfs(interp, objv[1]);
    if (vh == NULL) {
        return TCL_ERROR;
    }
    if (get_int_arg(interp, objv[3], &sync_dir) != TCL_OK) {
        return TCL_ERROR;
    }
    rc = vh->vfs->remove(vh->vfs, Tcl_GetString(objv[2]), sync_dir);
    return finish_status(interp, "remove", rc);
}

static int cmd_os_rename(ClientData clientData, Tcl_Interp* interp,
                         int objc, Tcl_Obj* const objv[]) {
    VfsHandle* vh;
    int flags = 0;
    int rc;
    (void)clientData;

    if (objc != 5) {
        Tcl_WrongNumArgs(interp, 1, objv, "vfs old_path new_path flags");
        return TCL_ERROR;
    }
    vh = lookup_vfs(interp, objv[1]);
    if (vh == NULL) {
        return TCL_ERROR;
    }
    if (get_int_arg(interp, objv[4], &flags) != TCL_OK) {
        return TCL_ERROR;
    }
    rc = vh->vfs->rename(vh->vfs, Tcl_GetString(objv[2]),
                         Tcl_GetString(objv[3]), flags);
    return finish_status(interp, "os_rename", rc);
}

static int cmd_access(ClientData clientData, Tcl_Interp* interp,
                      int objc, Tcl_Obj* const objv[]) {
    VfsHandle* vh;
    int flags = 0;
    int res = 0;
    int rc;
    (void)clientData;

    if (objc != 4) {
        Tcl_WrongNumArgs(interp, 1, objv, "vfs path flags");
        return TCL_ERROR;
    }
    vh = lookup_vfs(interp, objv[1]);
    if (vh == NULL) {
        return TCL_ERROR;
    }
    if (get_int_arg(interp, objv[3], &flags) != TCL_OK) {
        return TCL_ERROR;
    }
    rc = vh->vfs->access(vh->vfs, Tcl_GetString(objv[2]), flags, &res);
    if (rc != OS_OK) {
        return fail_os(interp, "access", rc);
    }
    Tcl_SetObjResult(interp, Tcl_NewIntObj(res));
    return TCL_OK;
}

static int cmd_full_pathname(ClientData clientData, Tcl_Interp* interp,
                             int objc, Tcl_Obj* const objv[]) {
    VfsHandle* vh;
    int n_out = 4096;
    char* buf;
    int rc;
    (void)clientData;

    if (objc != 3 && objc != 4) {
        Tcl_WrongNumArgs(interp, 1, objv, "vfs path ?n_out?");
        return TCL_ERROR;
    }
    vh = lookup_vfs(interp, objv[1]);
    if (vh == NULL) {
        return TCL_ERROR;
    }
    if (objc == 4) {
        if (get_int_arg(interp, objv[3], &n_out) != TCL_OK) {
            return TCL_ERROR;
        }
    }
    if (n_out <= 0) {
        return fail_os(interp, "full_pathname", OS_INVAL);
    }
    buf = (char*)Tcl_Alloc((size_t)n_out);
    rc = vh->vfs->full_pathname(vh->vfs, Tcl_GetString(objv[2]), n_out, buf);
    if (rc != OS_OK) {
        Tcl_Free(buf);
        return fail_os(interp, "full_pathname", rc);
    }
    Tcl_SetObjResult(interp, Tcl_NewStringObj(buf, -1));
    Tcl_Free(buf);
    return TCL_OK;
}

static Tcl_Obj* file_info_to_obj(Tcl_Interp* interp,
                                 const os_file_info* info) {
    Tcl_Obj* dict = Tcl_NewDictObj();
    (void)Tcl_DictObjPut(interp, dict, Tcl_NewStringObj("size", -1),
                         Tcl_NewWideIntObj((Tcl_WideInt)info->size));
    (void)Tcl_DictObjPut(interp, dict, Tcl_NewStringObj("mtime_ms", -1),
                         Tcl_NewWideIntObj((Tcl_WideInt)info->mtime_ms));
    (void)Tcl_DictObjPut(interp, dict, Tcl_NewStringObj("is_dir", -1),
                         Tcl_NewIntObj(info->is_dir));
    (void)Tcl_DictObjPut(interp, dict, Tcl_NewStringObj("is_readonly", -1),
                         Tcl_NewIntObj(info->is_readonly));
    return dict;
}

static int cmd_path_info(ClientData clientData, Tcl_Interp* interp,
                         int objc, Tcl_Obj* const objv[]) {
    VfsHandle* vh;
    os_file_info info;
    int rc;
    (void)clientData;

    if (objc != 3) {
        Tcl_WrongNumArgs(interp, 1, objv, "vfs path");
        return TCL_ERROR;
    }
    vh = lookup_vfs(interp, objv[1]);
    if (vh == NULL) {
        return TCL_ERROR;
    }
    rc = vh->vfs->path_info(vh->vfs, Tcl_GetString(objv[2]), &info);
    if (rc != OS_OK) {
        return fail_os(interp, "path_info", rc);
    }
    Tcl_SetObjResult(interp, file_info_to_obj(interp, &info));
    return TCL_OK;
}

static int cmd_mkdir(ClientData clientData, Tcl_Interp* interp,
                     int objc, Tcl_Obj* const objv[]) {
    VfsHandle* vh;
    int rc;
    (void)clientData;

    if (objc != 3) {
        Tcl_WrongNumArgs(interp, 1, objv, "vfs path");
        return TCL_ERROR;
    }
    vh = lookup_vfs(interp, objv[1]);
    if (vh == NULL) {
        return TCL_ERROR;
    }
    rc = vh->vfs->mkdir(vh->vfs, Tcl_GetString(objv[2]));
    return finish_status(interp, "mkdir", rc);
}

static int cmd_rmdir(ClientData clientData, Tcl_Interp* interp,
                     int objc, Tcl_Obj* const objv[]) {
    VfsHandle* vh;
    int rc;
    (void)clientData;

    if (objc != 3) {
        Tcl_WrongNumArgs(interp, 1, objv, "vfs path");
        return TCL_ERROR;
    }
    vh = lookup_vfs(interp, objv[1]);
    if (vh == NULL) {
        return TCL_ERROR;
    }
    rc = vh->vfs->rmdir(vh->vfs, Tcl_GetString(objv[2]));
    return finish_status(interp, "rmdir", rc);
}

static int cmd_sync_dir(ClientData clientData, Tcl_Interp* interp,
                        int objc, Tcl_Obj* const objv[]) {
    VfsHandle* vh;
    int rc;
    (void)clientData;

    if (objc != 3) {
        Tcl_WrongNumArgs(interp, 1, objv, "vfs path");
        return TCL_ERROR;
    }
    vh = lookup_vfs(interp, objv[1]);
    if (vh == NULL) {
        return TCL_ERROR;
    }
    rc = vh->vfs->sync_dir(vh->vfs, Tcl_GetString(objv[2]));
    return finish_status(interp, "sync_dir", rc);
}

static int cmd_sync_parent_dir(ClientData clientData, Tcl_Interp* interp,
                               int objc, Tcl_Obj* const objv[]) {
    VfsHandle* vh;
    int rc;
    (void)clientData;

    if (objc != 3) {
        Tcl_WrongNumArgs(interp, 1, objv, "vfs path");
        return TCL_ERROR;
    }
    vh = lookup_vfs(interp, objv[1]);
    if (vh == NULL) {
        return TCL_ERROR;
    }
    rc = vh->vfs->sync_parent_dir(vh->vfs, Tcl_GetString(objv[2]));
    return finish_status(interp, "sync_parent_dir", rc);
}

static Tcl_Obj* bytes_to_obj(const unsigned char* buf, int len, int as_hex) {
    static const char digits[] = "0123456789abcdef";
    Tcl_Obj* obj;
    char* out;
    int i;

    if (!as_hex) {
        return Tcl_NewByteArrayObj(buf, (Tcl_Size)len);
    }
    out = (char*)Tcl_Alloc((size_t)len * 2u + 1u);
    for (i = 0; i < len; ++i) {
        out[i * 2] = digits[(buf[i] >> 4) & 0x0F];
        out[i * 2 + 1] = digits[buf[i] & 0x0F];
    }
    out[len * 2] = '\0';
    obj = Tcl_NewStringObj(out, (Tcl_Size)len * 2);
    Tcl_Free(out);
    return obj;
}

static int cmd_randomness(ClientData clientData, Tcl_Interp* interp,
                          int objc, Tcl_Obj* const objv[]) {
    VfsHandle* vh;
    int n_byte = 0;
    int as_hex = 0;
    unsigned char* buf = NULL;
    int rc;
    (void)clientData;

    if (objc != 3 && objc != 4) {
        Tcl_WrongNumArgs(interp, 1, objv, "vfs n_byte ?-hex?");
        return TCL_ERROR;
    }
    vh = lookup_vfs(interp, objv[1]);
    if (vh == NULL) {
        return TCL_ERROR;
    }
    if (get_int_arg(interp, objv[2], &n_byte) != TCL_OK) {
        return TCL_ERROR;
    }
    if (objc == 4) {
        if (strcmp(Tcl_GetString(objv[3]), "-hex") != 0) {
            Tcl_WrongNumArgs(interp, 1, objv, "vfs n_byte ?-hex?");
            return TCL_ERROR;
        }
        as_hex = 1;
    }
    if (n_byte < 0) {
        return fail_os(interp, "randomness", OS_INVAL);
    }
    if (n_byte > 0) {
        buf = (unsigned char*)Tcl_Alloc((size_t)n_byte);
    }
    rc = vh->vfs->randomness(vh->vfs, n_byte, (char*)buf);
    if (rc != OS_OK) {
        if (buf != NULL) Tcl_Free((char*)buf);
        return fail_os(interp, "randomness", rc);
    }
    Tcl_SetObjResult(interp, bytes_to_obj(buf, n_byte, as_hex));
    if (buf != NULL) Tcl_Free((char*)buf);
    return TCL_OK;
}

static int cmd_sleep(ClientData clientData, Tcl_Interp* interp,
                     int objc, Tcl_Obj* const objv[]) {
    VfsHandle* vh;
    int microseconds = 0;
    int rc;
    (void)clientData;

    if (objc != 3) {
        Tcl_WrongNumArgs(interp, 1, objv, "vfs microseconds");
        return TCL_ERROR;
    }
    vh = lookup_vfs(interp, objv[1]);
    if (vh == NULL) {
        return TCL_ERROR;
    }
    if (get_int_arg(interp, objv[2], &microseconds) != TCL_OK) {
        return TCL_ERROR;
    }
    rc = vh->vfs->sleep(vh->vfs, microseconds);
    return finish_status(interp, "sleep", rc);
}

static int cmd_current_time_ms(ClientData clientData, Tcl_Interp* interp,
                               int objc, Tcl_Obj* const objv[]) {
    VfsHandle* vh;
    int64_t ms = 0;
    int rc;
    (void)clientData;

    if (objc != 2) {
        Tcl_WrongNumArgs(interp, 1, objv, "vfs");
        return TCL_ERROR;
    }
    vh = lookup_vfs(interp, objv[1]);
    if (vh == NULL) {
        return TCL_ERROR;
    }
    rc = vh->vfs->current_time_ms(vh->vfs, &ms);
    if (rc != OS_OK) {
        return fail_os(interp, "current_time_ms", rc);
    }
    Tcl_SetObjResult(interp, Tcl_NewWideIntObj((Tcl_WideInt)ms));
    return TCL_OK;
}

static int cmd_os_close(ClientData clientData, Tcl_Interp* interp,
                        int objc, Tcl_Obj* const objv[]) {
    FileHandle* fh;
    int rc;
    (void)clientData;

    if (objc != 2) {
        Tcl_WrongNumArgs(interp, 1, objv, "file");
        return TCL_ERROR;
    }
    fh = lookup_file(interp, objv[1]);
    if (fh == NULL) {
        return TCL_ERROR;
    }
    rc = fh->file->methods->close(fh->file);
    if (rc != OS_OK) {
        return fail_os(interp, "os_close", rc);
    }
    fh->open = 0;
    return ok_result(interp);
}

static int cmd_os_read(ClientData clientData, Tcl_Interp* interp,
                       int objc, Tcl_Obj* const objv[]) {
    FileHandle* fh;
    int amount = 0;
    int64_t offset = 0;
    int as_hex = 0;
    unsigned char* buf = NULL;
    unsigned char dummy = 0;
    int rc;
    (void)clientData;

    if (objc != 4 && objc != 5) {
        Tcl_WrongNumArgs(interp, 1, objv, "file amount offset ?-hex?");
        return TCL_ERROR;
    }
    fh = lookup_file(interp, objv[1]);
    if (fh == NULL) {
        return TCL_ERROR;
    }
    if (get_int_arg(interp, objv[2], &amount) != TCL_OK ||
        get_wide_arg(interp, objv[3], &offset) != TCL_OK) {
        return TCL_ERROR;
    }
    if (objc == 5) {
        if (strcmp(Tcl_GetString(objv[4]), "-hex") != 0) {
            Tcl_WrongNumArgs(interp, 1, objv, "file amount offset ?-hex?");
            return TCL_ERROR;
        }
        as_hex = 1;
    }
    if (amount < 0) {
        return fail_os(interp, "os_read", OS_INVAL);
    }
    if (amount > 0) {
        buf = (unsigned char*)Tcl_Alloc((size_t)amount);
    } else {
        buf = &dummy;
    }
    rc = fh->file->methods->read(fh->file, buf, amount, offset);
    if (rc < 0) {
        if (amount > 0) Tcl_Free((char*)buf);
        return fail_os(interp, "os_read", rc);
    }
    if (rc > amount) {
        if (amount > 0) Tcl_Free((char*)buf);
        return fail_os(interp, "os_read", OS_ERROR);
    }
    Tcl_SetObjResult(interp, bytes_to_obj(buf, rc, as_hex));
    if (amount > 0) Tcl_Free((char*)buf);
    return TCL_OK;
}

static int hex_digit(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static int parse_hex_arg(Tcl_Interp* interp, Tcl_Obj* obj,
                         unsigned char** out_buf, int* out_len) {
    const char* s = Tcl_GetString(obj);
    size_t n = strlen(s);
    unsigned char* buf;
    size_t i;

    if ((n % 2u) != 0u) {
        return fail_code(interp, "OS_INVAL", "write: invalid hex data length");
    }
    if (n / 2u > (size_t)INT_MAX) {
        return fail_code(interp, "OS_INVAL", "write: hex data too large");
    }
    buf = (unsigned char*)Tcl_Alloc((n / 2u) + 1u);
    for (i = 0; i < n; i += 2u) {
        int hi = hex_digit(s[i]);
        int lo = hex_digit(s[i + 1u]);
        if (hi < 0 || lo < 0) {
            Tcl_Free((char*)buf);
            return fail_code(interp, "OS_INVAL", "write: invalid hex data");
        }
        buf[i / 2u] = (unsigned char)((hi << 4) | lo);
    }
    *out_buf = buf;
    *out_len = (int)(n / 2u);
    return TCL_OK;
}

static int cmd_write(ClientData clientData, Tcl_Interp* interp,
                     int objc, Tcl_Obj* const objv[]) {
    FileHandle* fh;
    int64_t offset = 0;
    int as_hex = 0;
    const unsigned char* data = NULL;
    unsigned char* hex_buf = NULL;
    Tcl_Size len = 0;
    int rc;
    (void)clientData;

    if (objc != 4 && objc != 5) {
        Tcl_WrongNumArgs(interp, 1, objv, "file data offset ?-hex?");
        return TCL_ERROR;
    }
    fh = lookup_file(interp, objv[1]);
    if (fh == NULL) {
        return TCL_ERROR;
    }
    if (get_wide_arg(interp, objv[3], &offset) != TCL_OK) {
        return TCL_ERROR;
    }
    if (objc == 5) {
        if (strcmp(Tcl_GetString(objv[4]), "-hex") != 0) {
            Tcl_WrongNumArgs(interp, 1, objv, "file data offset ?-hex?");
            return TCL_ERROR;
        }
        as_hex = 1;
    }
    if (as_hex) {
        int hex_len = 0;
        if (parse_hex_arg(interp, objv[2], &hex_buf, &hex_len) != TCL_OK) {
            return TCL_ERROR;
        }
        data = hex_buf;
        len = (Tcl_Size)hex_len;
    } else {
        data = Tcl_GetByteArrayFromObj(objv[2], &len);
    }
    if (len > (Tcl_Size)INT_MAX) {
        if (hex_buf != NULL) Tcl_Free((char*)hex_buf);
        return fail_os(interp, "write", OS_INVAL);
    }
    rc = fh->file->methods->write(fh->file, data, (int)len, offset);
    if (hex_buf != NULL) {
        Tcl_Free((char*)hex_buf);
    }
    if (rc < 0) {
        return fail_os(interp, "write", rc);
    }
    Tcl_SetObjResult(interp, Tcl_NewIntObj(rc));
    return TCL_OK;
}

static int cmd_truncate(ClientData clientData, Tcl_Interp* interp,
                        int objc, Tcl_Obj* const objv[]) {
    FileHandle* fh;
    int64_t size = 0;
    int rc;
    (void)clientData;

    if (objc != 3) {
        Tcl_WrongNumArgs(interp, 1, objv, "file size");
        return TCL_ERROR;
    }
    fh = lookup_file(interp, objv[1]);
    if (fh == NULL) {
        return TCL_ERROR;
    }
    if (get_wide_arg(interp, objv[2], &size) != TCL_OK) {
        return TCL_ERROR;
    }
    rc = fh->file->methods->truncate(fh->file, size);
    return finish_status(interp, "truncate", rc);
}

static int cmd_sync(ClientData clientData, Tcl_Interp* interp,
                    int objc, Tcl_Obj* const objv[]) {
    FileHandle* fh;
    int flags = 0;
    int rc;
    (void)clientData;

    if (objc != 3) {
        Tcl_WrongNumArgs(interp, 1, objv, "file flags");
        return TCL_ERROR;
    }
    fh = lookup_file(interp, objv[1]);
    if (fh == NULL) {
        return TCL_ERROR;
    }
    if (get_int_arg(interp, objv[2], &flags) != TCL_OK) {
        return TCL_ERROR;
    }
    rc = fh->file->methods->sync(fh->file, flags);
    return finish_status(interp, "sync", rc);
}

static int cmd_file_size(ClientData clientData, Tcl_Interp* interp,
                         int objc, Tcl_Obj* const objv[]) {
    FileHandle* fh;
    int64_t size = 0;
    int rc;
    (void)clientData;

    if (objc != 2) {
        Tcl_WrongNumArgs(interp, 1, objv, "file");
        return TCL_ERROR;
    }
    fh = lookup_file(interp, objv[1]);
    if (fh == NULL) {
        return TCL_ERROR;
    }
    rc = fh->file->methods->file_size(fh->file, &size);
    if (rc != OS_OK) {
        return fail_os(interp, "file_size", rc);
    }
    Tcl_SetObjResult(interp, Tcl_NewWideIntObj((Tcl_WideInt)size));
    return TCL_OK;
}

static int cmd_file_info(ClientData clientData, Tcl_Interp* interp,
                         int objc, Tcl_Obj* const objv[]) {
    FileHandle* fh;
    os_file_info info;
    int rc;
    (void)clientData;

    if (objc != 2) {
        Tcl_WrongNumArgs(interp, 1, objv, "file");
        return TCL_ERROR;
    }
    fh = lookup_file(interp, objv[1]);
    if (fh == NULL) {
        return TCL_ERROR;
    }
    rc = fh->file->methods->file_info(fh->file, &info);
    if (rc != OS_OK) {
        return fail_os(interp, "file_info", rc);
    }
    Tcl_SetObjResult(interp, file_info_to_obj(interp, &info));
    return TCL_OK;
}

static int cmd_lock(ClientData clientData, Tcl_Interp* interp,
                    int objc, Tcl_Obj* const objv[]) {
    FileHandle* fh;
    int lock_type = 0;
    int rc;
    (void)clientData;

    if (objc != 3) {
        Tcl_WrongNumArgs(interp, 1, objv, "file lock_type");
        return TCL_ERROR;
    }
    fh = lookup_file(interp, objv[1]);
    if (fh == NULL) {
        return TCL_ERROR;
    }
    if (get_int_arg(interp, objv[2], &lock_type) != TCL_OK) {
        return TCL_ERROR;
    }
    rc = fh->file->methods->lock(fh->file, lock_type);
    return finish_status(interp, "lock", rc);
}

static int cmd_unlock(ClientData clientData, Tcl_Interp* interp,
                      int objc, Tcl_Obj* const objv[]) {
    FileHandle* fh;
    int lock_type = 0;
    int rc;
    (void)clientData;

    if (objc != 3) {
        Tcl_WrongNumArgs(interp, 1, objv, "file lock_type");
        return TCL_ERROR;
    }
    fh = lookup_file(interp, objv[1]);
    if (fh == NULL) {
        return TCL_ERROR;
    }
    if (get_int_arg(interp, objv[2], &lock_type) != TCL_OK) {
        return TCL_ERROR;
    }
    rc = fh->file->methods->unlock(fh->file, lock_type);
    return finish_status(interp, "unlock", rc);
}

static int cmd_preallocate(ClientData clientData, Tcl_Interp* interp,
                           int objc, Tcl_Obj* const objv[]) {
    FileHandle* fh;
    int64_t size = 0;
    int rc;
    (void)clientData;

    if (objc != 3) {
        Tcl_WrongNumArgs(interp, 1, objv, "file size");
        return TCL_ERROR;
    }
    fh = lookup_file(interp, objv[1]);
    if (fh == NULL) {
        return TCL_ERROR;
    }
    if (get_wide_arg(interp, objv[2], &size) != TCL_OK) {
        return TCL_ERROR;
    }
    rc = fh->file->methods->preallocate(fh->file, size);
    return finish_status(interp, "preallocate", rc);
}

static int set_ns_const(Tcl_Interp* interp, const char* name, Tcl_WideInt value) {
    Tcl_Obj* name_obj = Tcl_ObjPrintf("::os::%s", name);
    Tcl_Obj* value_obj = Tcl_NewWideIntObj(value);
    Tcl_IncrRefCount(name_obj);
    Tcl_IncrRefCount(value_obj);
    if (Tcl_ObjSetVar2(interp, name_obj, NULL, value_obj, 0) == NULL) {
        Tcl_DecrRefCount(name_obj);
        Tcl_DecrRefCount(value_obj);
        return TCL_ERROR;
    }
    Tcl_DecrRefCount(name_obj);
    Tcl_DecrRefCount(value_obj);
    return TCL_OK;
}

static int set_os_constants(Tcl_Interp* interp) {
#define SET_CONST(name) \
    do { if (set_ns_const(interp, #name, (Tcl_WideInt)(name)) != TCL_OK) return TCL_ERROR; } while (0)
    if (Tcl_Eval(interp, "namespace eval ::os {}") != TCL_OK) {
        return TCL_ERROR;
    }
    SET_CONST(OS_OK);
    SET_CONST(OS_ERROR);
    SET_CONST(OS_BUSY);
    SET_CONST(OS_CANTOPEN);
    SET_CONST(OS_NOMEM);
    SET_CONST(OS_NOTFOUND);
    SET_CONST(OS_PERM);
    SET_CONST(OS_READONLY);
    SET_CONST(OS_IOERR);
    SET_CONST(OS_EXISTS);
    SET_CONST(OS_NOTDIR);
    SET_CONST(OS_ISDIR);
    SET_CONST(OS_NOSPC);
    SET_CONST(OS_INVAL);

    SET_CONST(OS_OPEN_READONLY);
    SET_CONST(OS_OPEN_READWRITE);
    SET_CONST(OS_OPEN_CREATE);
    SET_CONST(OS_OPEN_EXCLUSIVE);

    SET_CONST(OS_SYNC_DATAONLY);
    SET_CONST(OS_SYNC_FULL);

    SET_CONST(OS_RENAME_REPLACE);
    SET_CONST(OS_RENAME_SYNC_DIR);

    SET_CONST(OS_ACCESS_EXISTS);
    SET_CONST(OS_ACCESS_READWRITE);
    SET_CONST(OS_ACCESS_READ);

    SET_CONST(OS_LOCK_NONE);
    SET_CONST(OS_LOCK_SHARED);
    SET_CONST(OS_LOCK_RESERVED);
    SET_CONST(OS_LOCK_PENDING);
    SET_CONST(OS_LOCK_EXCLUSIVE);

    SET_CONST(OS_LOCK_PENDING_BYTE);
    SET_CONST(OS_LOCK_RESERVED_BYTE);
    SET_CONST(OS_LOCK_SHARED_FIRST);
    SET_CONST(OS_LOCK_SHARED_SIZE);
#undef SET_CONST
    return TCL_OK;
}

RGDB_TCL_EXPORT int Rgdb_tcl_Init(Tcl_Interp* interp) {
    OsState* st;

    if (set_os_constants(interp) != TCL_OK) {
        return TCL_ERROR;
    }

    st = (OsState*)Tcl_Alloc(sizeof(*st));
    memset(st, 0, sizeof(*st));
    Tcl_InitHashTable(&st->vfs_table, TCL_STRING_KEYS);
    Tcl_InitHashTable(&st->file_table, TCL_STRING_KEYS);
    Tcl_SetAssocData(interp, "rgdb_tcl", delete_state, st);

    Tcl_CreateObjCommand(interp, "os_default_vfs", cmd_os_default_vfs, NULL, NULL);
    Tcl_CreateObjCommand(interp, "os_alloc_file", cmd_os_alloc_file, NULL, NULL);
    Tcl_CreateObjCommand(interp, "os_free_file", cmd_os_free_file, NULL, NULL);
    Tcl_CreateObjCommand(interp, "os_open", cmd_os_open, NULL, NULL);
    Tcl_CreateObjCommand(interp, "remove", cmd_remove, NULL, NULL);
    Tcl_CreateObjCommand(interp, "os_rename", cmd_os_rename, NULL, NULL);
    Tcl_CreateObjCommand(interp, "access", cmd_access, NULL, NULL);
    Tcl_CreateObjCommand(interp, "full_pathname", cmd_full_pathname, NULL, NULL);
    Tcl_CreateObjCommand(interp, "path_info", cmd_path_info, NULL, NULL);
    Tcl_CreateObjCommand(interp, "mkdir", cmd_mkdir, NULL, NULL);
    Tcl_CreateObjCommand(interp, "rmdir", cmd_rmdir, NULL, NULL);
    Tcl_CreateObjCommand(interp, "sync_dir", cmd_sync_dir, NULL, NULL);
    Tcl_CreateObjCommand(interp, "sync_parent_dir", cmd_sync_parent_dir, NULL, NULL);
    Tcl_CreateObjCommand(interp, "randomness", cmd_randomness, NULL, NULL);
    Tcl_CreateObjCommand(interp, "sleep", cmd_sleep, NULL, NULL);
    Tcl_CreateObjCommand(interp, "current_time_ms", cmd_current_time_ms, NULL, NULL);
    Tcl_CreateObjCommand(interp, "os_close", cmd_os_close, NULL, NULL);
    Tcl_CreateObjCommand(interp, "os_read", cmd_os_read, NULL, NULL);
    Tcl_CreateObjCommand(interp, "write", cmd_write, NULL, NULL);
    Tcl_CreateObjCommand(interp, "truncate", cmd_truncate, NULL, NULL);
    Tcl_CreateObjCommand(interp, "sync", cmd_sync, NULL, NULL);
    Tcl_CreateObjCommand(interp, "file_size", cmd_file_size, NULL, NULL);
    Tcl_CreateObjCommand(interp, "file_info", cmd_file_info, NULL, NULL);
    Tcl_CreateObjCommand(interp, "lock", cmd_lock, NULL, NULL);
    Tcl_CreateObjCommand(interp, "unlock", cmd_unlock, NULL, NULL);
    Tcl_CreateObjCommand(interp, "preallocate", cmd_preallocate, NULL, NULL);

    Tcl_PkgProvide(interp, "rgdb_tcl", "1.0");
    return TCL_OK;
}
