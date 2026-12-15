/*
 * os_win.c - native Win32 backend for the os/ VFS module.
 *
 */
#include "os/os_win.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <bcrypt.h>

#include <stdlib.h>   /* malloc, free */
#include <string.h>   /* memset, memcpy, strlen, strcmp */
#include <wchar.h>    /* wcslen */

/* BCryptGenRandom lives in bcrypt.lib. */
#pragma comment(lib, "bcrypt.lib")

#define S_ISDIR(m) (((m) & FILE_ATTRIBUTE_DIRECTORY) != 0)

/* ========================================================================== */
/*                          UTF-8 <-> UTF-16 helpers                          */
/* ========================================================================== */

static char* wide_to_utf8(const wchar_t* wide, int* out_len) {
    int wide_len, utf8_len, written;
    char* utf8;
    DWORD saved_err;

    if (wide == NULL) return NULL;

    wide_len = (int)wcslen(wide);
    if (wide_len == 0) {
        char* empty = (char*)malloc(1);
        if (empty == NULL) {
            SetLastError(ERROR_NOT_ENOUGH_MEMORY);
            return NULL;
        }
        empty[0] = '\0';
        if (out_len) *out_len = 0;
        return empty;
    }

    /* Query the required byte count (no null terminator). */
    utf8_len = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, wide, wide_len,
                                   NULL, 0, NULL, NULL);
    if (utf8_len <= 0) {
        saved_err = GetLastError();
        SetLastError(saved_err);
        return NULL;
    }

    utf8 = (char*)malloc((size_t)utf8_len + 1);
    if (utf8 == NULL) {
        SetLastError(ERROR_NOT_ENOUGH_MEMORY);
        return NULL;
    }

    written = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, wide, wide_len,
                                  utf8, utf8_len, NULL, NULL);
    if (written <= 0) {
        saved_err = GetLastError();
        free(utf8);
        SetLastError(saved_err);
        return NULL;
    }

    utf8[written] = '\0';
    if (out_len) *out_len = written;
    return utf8;
}

static wchar_t* utf8_to_wide(const char* utf8, int* out_len) {
    int utf8_len, wide_len, written;
    wchar_t* wide;
    DWORD saved_err;

    if (utf8 == NULL) return NULL;

    utf8_len = (int)strlen(utf8);
    if (utf8_len == 0) {
        wchar_t* empty = (wchar_t*)malloc(sizeof(wchar_t));
        if (empty == NULL) {
            SetLastError(ERROR_NOT_ENOUGH_MEMORY);
            return NULL;
        }
        empty[0] = L'\0';
        if (out_len) *out_len = 0;
        return empty;
    }

    /* Query the required wchar_t count. */
    wide_len = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8, utf8_len,
                                   NULL, 0);
    if (wide_len <= 0) {
        saved_err = GetLastError();
        SetLastError(saved_err);
        return NULL;
    }

    wide = (wchar_t*)malloc(((size_t)wide_len + 1) * sizeof(wchar_t));
    if (wide == NULL) {
        SetLastError(ERROR_NOT_ENOUGH_MEMORY);
        return NULL;
    }

    written = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8, utf8_len,
                                  wide, wide_len);
    if (written <= 0) {
        saved_err = GetLastError();
        free(wide);
        SetLastError(saved_err);
        return NULL;
    }

    wide[written] = L'\0';
    if (out_len) *out_len = written;
    return wide;
}

/* ========================================================================== */
/*                            Windows VFS ("win32")                           */
/* ========================================================================== */

/*
 * Concrete file struct. The caller of vfs->open preallocates a buffer of at
 * least rgdb_os_win_vfs.os_file_size (== sizeof(win_file)) bytes; close()
 * releases OS resources but never frees that buffer.
 *
 * Locking follows the SQLite-style byte-range protocol over LockFileEx, so
 * independent handles (in this process or any other) coordinate:
 *
 *   PENDING byte    blocks new SHARED acquisitions while an EXCLUSIVE upgrade
 *                   is waiting; guarantees the upgrade cannot starve.
 *   RESERVED byte   announces intent to write (one writer may hold it).
 *   SHARED region   many readers may hold this range simultaneously.
 *
 * Lock bytes live far past the end of any real file, so no data is disturbed.
 */
typedef struct win_file {
    os_file base;        /* Must be the first field (see struct os_file). */
    HANDLE h;            /* Native handle returned by CreateFileW. */
    int lock_type;       /* Highest OS_LOCK_* level currently held. */
    int writable;        /* Opened with OS_OPEN_READWRITE. */
} win_file;

/* Lock byte layout (offsets from the start of the file). */
#define WIN_PENDING_BYTE    0x40000000LL                    /* 1 GiB */
#define WIN_RESERVED_BYTE   (WIN_PENDING_BYTE + 1)
#define WIN_SHARED_FIRST    (WIN_PENDING_BYTE + 2)
#define WIN_SHARED_SIZE     0x3FFFFFFFLL                    /* ~1 GiB region */

/* Maximum time (ms) to wait out contention on the shared region. */
#define WIN_LOCK_TIMEOUT_MS 1000

/* Maps Win32 error codes (captured immediately after a failed call) to the
 * OS_* code family. */
static int win32_err_to_os(DWORD err) {
    switch (err) {
        case 0:                       return OS_OK;
        case ERROR_FILE_NOT_FOUND:
        case ERROR_PATH_NOT_FOUND:    return OS_NOTFOUND;
        case ERROR_ACCESS_DENIED:     return OS_PERM;
        case ERROR_WRITE_PROTECT:     return OS_READONLY;
        case ERROR_FILE_EXISTS:
        case ERROR_ALREADY_EXISTS:    return OS_EXISTS;
        case 179 /* ERROR_NOT_A_DIRECTORY, missing from some SDK headers */:
                                      return OS_NOTDIR;
        case ERROR_DIRECTORY:
        case ERROR_INVALID_NAME:
        case ERROR_INVALID_PARAMETER: return OS_INVAL;
        case ERROR_DISK_FULL:         return OS_NOSPC;
        case ERROR_NOT_ENOUGH_MEMORY:
        case ERROR_OUTOFMEMORY:       return OS_NOMEM;
        case ERROR_LOCK_VIOLATION:    return OS_BUSY;
        case ERROR_SHARING_VIOLATION: return OS_CANTOPEN;
        case ERROR_IO_DEVICE:
        case ERROR_READ_FAULT:
        case ERROR_WRITE_FAULT:
        case ERROR_HANDLE_EOF:        return OS_IOERR;
        default:                      return OS_ERROR;
    }
}

/* FILETIME (100ns ticks since 1601) -> unix epoch milliseconds. */
static int64_t win_filetime_to_unix_ms(const FILETIME* ft) {
    ULARGE_INTEGER u;
    u.LowPart = ft->dwLowDateTime;
    u.HighPart = ft->dwHighDateTime;
    return (int64_t)((u.QuadPart - 116444736000000000ULL) / 10000);
}

/* Fills os_file_info from GetFileAttributesExW data. NOTE: is_readonly uses
 * the FILE_ATTRIBUTE_READONLY bit; NTFS ACLs are not consulted (checking
 * them would require the security APIs, outside this module's scope). */
static void win_attrs_to_file_info(const WIN32_FILE_ATTRIBUTE_DATA* fad,
                                   os_file_info* out_info) {
    out_info->size = ((int64_t)fad->nFileSizeHigh << 32) | (int64_t)fad->nFileSizeLow;
    out_info->mtime_ms = win_filetime_to_unix_ms(&fad->ftLastWriteTime);
    out_info->is_dir = (fad->dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ? 1 : 0;
    out_info->is_readonly = (fad->dwFileAttributes & FILE_ATTRIBUTE_READONLY) ? 1 : 0;
}

static void ov_setup(OVERLAPPED* ov, int64_t off) {
    memset(ov, 0, sizeof(*ov));
    ov->Offset = (DWORD)((uint64_t)off & 0xFFFFFFFF);
    ov->OffsetHigh = (DWORD)((uint64_t)off >> 32);
}

/* Locks [off, off+len). exclusive=0 -> shared lock, else exclusive.
 * Fails immediately (LOCKFILE_FAIL_IMMEDIATELY); on lock-violation it retries
 * every 1ms for up to wait_ms ms. Returns 0 on success, or an OS_* error
 * code on failure (OS_BUSY for contention, OS_ERROR for real failures). */
static int win_lock_region(HANDLE h, int64_t off, int64_t len, int exclusive, int wait_ms) {
    OVERLAPPED ov;
    DWORD flags = LOCKFILE_FAIL_IMMEDIATELY | (exclusive ? LOCKFILE_EXCLUSIVE_LOCK : 0);
    ov_setup(&ov, off);

    for (int i = 0;; i++) {
        if (LockFileEx(h, flags, 0,
                       (DWORD)((uint64_t)len & 0xFFFFFFFF),
                       (DWORD)((uint64_t)len >> 32), &ov)) {
            return OS_OK;
        }
        DWORD err = GetLastError();
        if (err == ERROR_LOCK_VIOLATION) {
            /* Contention: wait and retry. */
            if (wait_ms <= 0 || i >= wait_ms) {
                return OS_BUSY;
            }
            Sleep(1);
            continue;
        }
        /* Real failure (not contention). */
        return win32_err_to_os(err);
    }
}

/* Releases [off, off+len). Returns OS_OK or an OS_* error code. */
static int win_unlock_region(HANDLE h, int64_t off, int64_t len) {
    OVERLAPPED ov;
    ov_setup(&ov, off);
    if (UnlockFileEx(h, 0,
                     (DWORD)((uint64_t)len & 0xFFFFFFFF),
                     (DWORD)((uint64_t)len >> 32), &ov)) {
        return OS_OK;
    }
    return win32_err_to_os(GetLastError());
}

/* ---------------------------------------------------------------- io methods */

static int win_file_unlock(os_file* file, int lock_type);

static int win_file_close(os_file* file) {
    win_file* p = (win_file*)file;
    int rc;

    if (p == NULL) return OS_ERROR;
    if (p->h == NULL) return OS_OK;   /* Already closed. */

    /* Drop any held locks. CloseHandle also releases all locks, so failure
     * here is non-fatal for the close itself. */
    win_file_unlock(file, OS_LOCK_NONE);

    rc = CloseHandle(p->h) ? OS_OK : win32_err_to_os(GetLastError());
    p->h = NULL;
    p->lock_type = OS_LOCK_NONE;
    /* Note: the caller owns the win_file buffer; it is not freed here. */
    return rc;
}

/* Reads at the given absolute offset. Returns bytes read (0 at EOF) or a
 * negative OS_* code. Short reads only happen at end of file. */
static int win_file_read(os_file* file, void* buf, int amount, int64_t offset) {
    win_file* p = (win_file*)file;
    OVERLAPPED ov;
    DWORD got = 0;

    if (p == NULL || p->h == NULL) return OS_ERROR;
    if (buf == NULL || amount < 0 || offset < 0) return OS_ERROR;
    if (amount == 0) return 0;

    ov_setup(&ov, offset);
    if (!ReadFile(p->h, buf, (DWORD)amount, &got, &ov)) {
        DWORD err = GetLastError();
        if (err == ERROR_HANDLE_EOF) return 0;   /* Read past the end. */
        return win32_err_to_os(err);
    }
    return (int)got;
}

/* Writes at the given absolute offset; loops until all bytes are out.
 * Returns bytes written or a negative OS_* code. */
static int win_file_write(os_file* file, const void* buf, int amount, int64_t offset) {
    win_file* p = (win_file*)file;
    const char* z = (const char*)buf;
    int written = 0;

    if (p == NULL || p->h == NULL) return OS_ERROR;
    if (buf == NULL || amount < 0 || offset < 0) return OS_ERROR;
    if (!p->writable) return OS_READONLY;
    if (amount == 0) return 0;

    while (written < amount) {
        OVERLAPPED ov;
        DWORD put = 0;
        ov_setup(&ov, offset + written);
        if (!WriteFile(p->h, z + written, (DWORD)(amount - written), &put, &ov)) {
            return win32_err_to_os(GetLastError());
        }
        if (put == 0) return OS_IOERR;   /* Progress stopped: avoid a spin. */
        written += (int)put;
    }
    return written;
}

static int win_file_truncate(os_file* file, int64_t size) {
    win_file* p = (win_file*)file;
    LARGE_INTEGER li, saved_pos;
    DWORD saved_err;

    if (p == NULL || p->h == NULL) return OS_ERROR;
    if (size < 0) return OS_ERROR;
    if (!p->writable) return OS_READONLY;

    /* Save current file pointer to restore after truncate. */
    li.QuadPart = 0;
    if (!SetFilePointerEx(p->h, li, &saved_pos, FILE_CURRENT)) {
        return win32_err_to_os(GetLastError());
    }

    li.QuadPart = size;
    if (!SetFilePointerEx(p->h, li, NULL, FILE_BEGIN)) {
        saved_err = GetLastError();
        SetFilePointerEx(p->h, saved_pos, NULL, FILE_BEGIN);   /* Best-effort restore. */
        return win32_err_to_os(saved_err);
    }
    if (!SetEndOfFile(p->h)) {
        saved_err = GetLastError();
        SetFilePointerEx(p->h, saved_pos, NULL, FILE_BEGIN);   /* Best-effort restore. */
        return win32_err_to_os(saved_err);
    }

    /* Restore original file pointer. */
    SetFilePointerEx(p->h, saved_pos, NULL, FILE_BEGIN);
    return OS_OK;
}

/* OS_SYNC_DATAONLY is not distinguishable on Windows: FlushFileBuffers
 * flushes data and metadata together. */
static int win_file_sync(os_file* file, int flags) {
    win_file* p = (win_file*)file;
    (void)flags;
    if (p == NULL || p->h == NULL) return OS_ERROR;
    if (!FlushFileBuffers(p->h)) {
        return win32_err_to_os(GetLastError());
    }
    return OS_OK;
}

static int win_file_file_size(os_file* file, int64_t* out_size) {
    win_file* p = (win_file*)file;
    LARGE_INTEGER li;
    if (p == NULL || p->h == NULL || out_size == NULL) return OS_ERROR;
    if (!GetFileSizeEx(p->h, &li)) {
        return win32_err_to_os(GetLastError());
    }
    *out_size = li.QuadPart;
    return OS_OK;
}

static int win_file_file_info(os_file* file, os_file_info* out_info) {
    win_file* p = (win_file*)file;
    BY_HANDLE_FILE_INFORMATION bh;
    if (p == NULL || p->h == NULL || out_info == NULL) return OS_ERROR;
    if (!GetFileInformationByHandle(p->h, &bh)) {
        return win32_err_to_os(GetLastError());
    }

    out_info->size = ((int64_t)bh.nFileSizeHigh << 32) | (int64_t)bh.nFileSizeLow;
    out_info->mtime_ms = win_filetime_to_unix_ms(&bh.ftLastWriteTime);
    out_info->is_dir = (bh.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ? 1 : 0;
    out_info->is_readonly = (bh.dwFileAttributes & FILE_ATTRIBUTE_READONLY) ? 1 : 0;
    return OS_OK;
}

/* Acquires lock_type on top of the currently held level (SQLite-style ladder:
 * SHARED -> RESERVED -> PENDING -> EXCLUSIVE, each step requires the one below).
 * OS_OK, OS_BUSY if another holder blocks us, or OS_ERROR on misuse. */
static int win_file_lock(os_file* file, int lock_type) {
    win_file* p = (win_file*)file;
    int rc;

    if (p == NULL || p->h == NULL) return OS_ERROR;
    if (lock_type <= OS_LOCK_NONE || lock_type > OS_LOCK_EXCLUSIVE) return OS_ERROR;
    if (p->lock_type >= lock_type) return OS_OK;        /* Already held. */

    switch (lock_type) {
        case OS_LOCK_SHARED: {
            /* Probe the pending byte first: PENDING and EXCLUSIVE holders
             * keep a write lock on it, so this fails fast instead of
             * blocking, preventing readers from starving a writer that is
             * waiting to upgrade. */
            rc = win_lock_region(p->h, WIN_PENDING_BYTE, 1, 0, 0);
            if (rc != OS_OK) {
                return (rc == OS_BUSY) ? OS_BUSY : OS_ERROR;
            }
            /* Wait out any EXCLUSIVE holder of the region. */
            rc = win_lock_region(p->h, WIN_SHARED_FIRST, WIN_SHARED_SIZE, 0,
                                 WIN_LOCK_TIMEOUT_MS);
            if (rc != OS_OK) {
                win_unlock_region(p->h, WIN_PENDING_BYTE, 1);
                return (rc == OS_BUSY) ? OS_BUSY : OS_ERROR;
            }
            /* Probe released; the region read lock now protects us. */
            win_unlock_region(p->h, WIN_PENDING_BYTE, 1);
            p->lock_type = OS_LOCK_SHARED;
            return OS_OK;
        }

        case OS_LOCK_RESERVED:
            if (p->lock_type != OS_LOCK_SHARED) return OS_ERROR;
            rc = win_lock_region(p->h, WIN_RESERVED_BYTE, 1, 1, 0);
            if (rc != OS_OK) {
                return (rc == OS_BUSY) ? OS_BUSY : OS_ERROR;
            }
            p->lock_type = OS_LOCK_RESERVED;
            return OS_OK;

        case OS_LOCK_PENDING:
            if (p->lock_type < OS_LOCK_RESERVED) return OS_ERROR;
            rc = win_lock_region(p->h, WIN_PENDING_BYTE, 1, 1, 0);
            if (rc != OS_OK) {
                return (rc == OS_BUSY) ? OS_BUSY : OS_ERROR;
            }
            p->lock_type = OS_LOCK_PENDING;
            return OS_OK;

        case OS_LOCK_EXCLUSIVE: {
            if (p->lock_type != OS_LOCK_PENDING) return OS_ERROR;
            /* Drop our own shared lock (same-handle range locks cannot nest),
             * then take the whole region exclusively. We hold PENDING, so no
             * new SHARED locks can appear while we try. */
            rc = win_unlock_region(p->h, WIN_SHARED_FIRST, WIN_SHARED_SIZE);
            if (rc != OS_OK) {
                return OS_ERROR;   /* Can't drop shared: state unchanged. */
            }
            rc = win_lock_region(p->h, WIN_SHARED_FIRST, WIN_SHARED_SIZE, 1, 0);
            if (rc != OS_OK) {
                /* Exclusive failed: re-acquire shared lock. If this also
                 * fails, we're left with no lock on the region. */
                int reacquire_rc = win_lock_region(p->h, WIN_SHARED_FIRST,
                                                    WIN_SHARED_SIZE, 0,
                                                    WIN_LOCK_TIMEOUT_MS);
                if (reacquire_rc != OS_OK) {
                    /* Catastrophic: we lost the shared lock entirely. */
                    p->lock_type = OS_LOCK_NONE;
                    return OS_ERROR;
                }
                /* Shared lock restored, but we're not exclusive. */
                return (rc == OS_BUSY) ? OS_BUSY : OS_ERROR;
            }
            p->lock_type = OS_LOCK_EXCLUSIVE;
            return OS_OK;
        }
    }
    return OS_ERROR;   /* Unreachable. */
}

/* Downgrades to lock_type, releasing every lock level above it
 * (unlock(NONE) = release everything). OS_OK, OS_BUSY or OS_ERROR. */
static int win_file_unlock(os_file* file, int lock_type) {
    win_file* p = (win_file*)file;
    int rc, had;

    if (p == NULL || p->h == NULL) return OS_ERROR;
    if (lock_type < OS_LOCK_NONE || lock_type > OS_LOCK_EXCLUSIVE) return OS_ERROR;
    if (p->lock_type == OS_LOCK_NONE || p->lock_type <= lock_type) return OS_OK;

    had = p->lock_type;

    /* EXCLUSIVE: drop the region lock; every lower level still holds SHARED,
     * so re-acquire our shared lock on the way down. */
    if (had == OS_LOCK_EXCLUSIVE) {
        rc = win_unlock_region(p->h, WIN_SHARED_FIRST, WIN_SHARED_SIZE);
        if (rc != OS_OK) {
            /* Can't drop exclusive lock: state unchanged. */
            return OS_ERROR;
        }
        /* Re-acquire shared lock. */
        rc = win_lock_region(p->h, WIN_SHARED_FIRST, WIN_SHARED_SIZE, 0,
                             WIN_LOCK_TIMEOUT_MS);
        if (rc != OS_OK) {
            /* Catastrophic: we can't restore the shared lock. Drop to NONE. */
            p->lock_type = OS_LOCK_NONE;
            return OS_ERROR;
        }
    }

    /* Release bytes above the requested level. */
    if (had >= OS_LOCK_PENDING && lock_type < OS_LOCK_PENDING) {
        rc = win_unlock_region(p->h, WIN_PENDING_BYTE, 1);
        if (rc != OS_OK) return OS_ERROR;
    }
    if (had >= OS_LOCK_RESERVED && lock_type < OS_LOCK_RESERVED) {
        rc = win_unlock_region(p->h, WIN_RESERVED_BYTE, 1);
        if (rc != OS_OK) return OS_ERROR;
    }

    p->lock_type = lock_type;
    if (lock_type == OS_LOCK_NONE) {
        rc = win_unlock_region(p->h, WIN_SHARED_FIRST, WIN_SHARED_SIZE);
        if (rc != OS_OK) return OS_ERROR;
    }
    return OS_OK;
}

static const os_io_methods win_io_methods = {
    win_file_close,
    win_file_read,
    win_file_write,
    win_file_truncate,
    win_file_sync,
    win_file_file_size,
    win_file_file_info,
    win_file_lock,
    win_file_unlock
};

/* ---------------------------------------------------------------- vfs methods */

/* Caller must provide a buffer of at least vfs->os_file_size bytes as out_file. */
static int win_vfs_open(const os_vfs* vfs, const char* path, os_file* out_file, int flags, int* out_flags) {
    win_file* p;
    wchar_t* wpath;
    DWORD access, disposition, attrs;
    HANDLE h;

    (void)vfs;
    if (path == NULL || out_file == NULL) return OS_ERROR;
    if ((flags & (OS_OPEN_READONLY | OS_OPEN_READWRITE)) == 0 ||
        (flags & (OS_OPEN_READONLY | OS_OPEN_READWRITE)) ==
            (OS_OPEN_READONLY | OS_OPEN_READWRITE)) return OS_INVAL;
    if ((flags & OS_OPEN_EXCLUSIVE) && !(flags & OS_OPEN_CREATE)) return OS_INVAL;
    if (flags & ~(OS_OPEN_READONLY | OS_OPEN_READWRITE | OS_OPEN_CREATE | OS_OPEN_EXCLUSIVE))
        return OS_INVAL;

    wpath = utf8_to_wide(path, NULL);
    if (wpath == NULL) return OS_NOMEM;

    access = (flags & OS_OPEN_READWRITE)
                 ? (GENERIC_READ | GENERIC_WRITE)
                 : GENERIC_READ;

    if (flags & OS_OPEN_EXCLUSIVE) {
        disposition = CREATE_NEW;         /* Must not exist. */
    } else if (flags & OS_OPEN_CREATE) {
        disposition = OPEN_ALWAYS;        /* Create or open existing. */
    } else {
        disposition = OPEN_EXISTING;
    }

    /* Share everything: our own LockFileEx protocol coordinates writers and
     * readers, so the sharing mode must not pre-empt it. */
    attrs = FILE_ATTRIBUTE_NORMAL;
    h = CreateFileW(wpath, access,
                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                    NULL, disposition, attrs, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        DWORD err = GetLastError();
        free(wpath);
        /* Opening a directory without FILE_FLAG_BACKUP_SEMANTICS fails with
         * ACCESS_DENIED; report it as OS_ISDIR rather than OS_PERM. */
        if (err == ERROR_ACCESS_DENIED) {
            wpath = utf8_to_wide(path, NULL);
            if (wpath != NULL) {
                DWORD a = GetFileAttributesW(wpath);
                free(wpath);
                if (a != INVALID_FILE_ATTRIBUTES &&
                    (a & FILE_ATTRIBUTE_DIRECTORY)) {
                    return OS_ISDIR;
                }
            }
        }
        return win32_err_to_os(err);
    }
    free(wpath);

    /* Verify the handle is not a directory (CREATE_NEW on a directory would
     * have failed, but OPEN_ALWAYS/OPEN_EXISTING could succeed if called
     * with FILE_FLAG_BACKUP_SEMANTICS, which we don't use here). */
    {
        BY_HANDLE_FILE_INFORMATION info;
        if (GetFileInformationByHandle(h, &info)) {
            if (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
                CloseHandle(h);
                return OS_ISDIR;
            }
        }
    }

    p = (win_file*)out_file;
    memset(p, 0, sizeof(*p));
    p->base.methods = &win_io_methods;
    p->h = h;
    p->lock_type = OS_LOCK_NONE;
    p->writable = (flags & OS_OPEN_READWRITE) != 0;

    if (out_flags) {
        *out_flags = (flags & OS_OPEN_READWRITE) ? OS_OPEN_READWRITE : OS_OPEN_READONLY;
        if (flags & OS_OPEN_CREATE)    *out_flags |= OS_OPEN_CREATE;
        if (flags & OS_OPEN_EXCLUSIVE) *out_flags |= OS_OPEN_EXCLUSIVE;
    }
    return OS_OK;
}

/* Removes a file. If sync_dir=1, also flushes the parent directory to ensure
 * the removal is durable. */
static int win_vfs_remove(const os_vfs* vfs, const char* path, int sync_dir) {
    wchar_t* wpath = NULL;
    wchar_t* wparent = NULL;
    DWORD saved_err;
    int rc;

    (void)vfs;
    if (path == NULL) return OS_ERROR;

    wpath = utf8_to_wide(path, NULL);
    if (wpath == NULL) return OS_NOMEM;

    if (!DeleteFileW(wpath)) {
        saved_err = GetLastError();
        free(wpath);
        return win32_err_to_os(saved_err);
    }

    if (sync_dir) {
        /* Extract parent directory path. */
        wchar_t* last_sep = wcsrchr(wpath, L'\\');
        if (last_sep == NULL) {
            last_sep = wcsrchr(wpath, L'/');
        }
        if (last_sep != NULL) {
            size_t parent_len = (size_t)(last_sep - wpath);
            if (parent_len > 0) {
                wparent = (wchar_t*)malloc((parent_len + 1) * sizeof(wchar_t));
                if (wparent == NULL) {
                    free(wpath);
                    return OS_NOMEM;
                }
                memcpy(wparent, wpath, parent_len * sizeof(wchar_t));
                wparent[parent_len] = L'\0';

                /* Open parent directory with FILE_FLAG_BACKUP_SEMANTICS
                 * and flush it. */
                HANDLE hdir = CreateFileW(wparent, GENERIC_WRITE,
                                          FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                          NULL, OPEN_EXISTING,
                                          FILE_FLAG_BACKUP_SEMANTICS, NULL);
                if (hdir != INVALID_HANDLE_VALUE) {
                    if (!FlushFileBuffers(hdir)) {
                        saved_err = GetLastError();
                        CloseHandle(hdir);
                        free(wparent);
                        free(wpath);
                        return win32_err_to_os(saved_err);
                    }
                    CloseHandle(hdir);
                }
                free(wparent);
            }
        }
    }

    free(wpath);
    return OS_OK;
}

/* OS_ACCESS_EXISTS -> *out_res 1 if the path exists. READ / READWRITE are
 * answered with a probe CreateFileW for the corresponding access rights
 * (attributes alone cannot reflect ACLs). For directories GENERIC_WRITE
 * cannot be granted on Windows, so READWRITE on a directory reports 0. */
static int win_vfs_access(const os_vfs* vfs, const char* path, int flags, int* out_res) {
    wchar_t* wpath;
    DWORD attrs;
    (void)vfs;

    if (path == NULL || out_res == NULL) return OS_ERROR;
    switch (flags) {
        case OS_ACCESS_EXISTS:
        case OS_ACCESS_READ:
        case OS_ACCESS_READWRITE:
            break;
        default:
            return OS_ERROR;
    }

    *out_res = 0;
    wpath = utf8_to_wide(path, NULL);
    if (wpath == NULL) return OS_NOMEM;

    attrs = GetFileAttributesW(wpath);
    if (attrs == INVALID_FILE_ATTRIBUTES) {
        DWORD err = GetLastError();
        free(wpath);
        if (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND) {
            return OS_OK;   /* Plainly absent. */
        }
        return win32_err_to_os(err);
    }

    if (flags == OS_ACCESS_EXISTS) {
        free(wpath);
        *out_res = 1;
        return OS_OK;
    }

    /* Probe with a real open: READ succeeds on any readable object
     * (FILE_FLAG_BACKUP_SEMANTICS lets directories open), READWRITE is the
     * only faithful check for files. */
    {
        DWORD want = (flags == OS_ACCESS_READ) ? GENERIC_READ
                                               : (GENERIC_READ | GENERIC_WRITE);
        HANDLE h = CreateFileW(wpath, want,
                               FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                               NULL, OPEN_EXISTING,
                               FILE_FLAG_BACKUP_SEMANTICS, NULL);
        free(wpath);
        if (h != INVALID_HANDLE_VALUE) {
            CloseHandle(h);
            *out_res = 1;
            return OS_OK;
        }
        DWORD err = GetLastError();
        /* ACCESS_DENIED or SHARING_VIOLATION mean "no access"; other errors
         * are real failures. */
        if (err == ERROR_ACCESS_DENIED || err == ERROR_SHARING_VIOLATION) {
            return OS_OK;
        }
        return win32_err_to_os(err);
    }
}

static int win_vfs_path_info(const os_vfs* vfs, const char* path, os_file_info* out_info) {
    WIN32_FILE_ATTRIBUTE_DATA fad;
    wchar_t* wpath;
    (void)vfs;
    if (path == NULL || out_info == NULL) return OS_ERROR;

    wpath = utf8_to_wide(path, NULL);
    if (wpath == NULL) return OS_NOMEM;
    if (!GetFileAttributesExW(wpath, GetFileExInfoStandard, &fad)) {
        DWORD err = GetLastError();
        free(wpath);
        return win32_err_to_os(err);
    }
    free(wpath);
    win_attrs_to_file_info(&fad, out_info);
    return OS_OK;
}

static int win_vfs_mkdir(const os_vfs* vfs, const char* path) {
    wchar_t* wpath;
    (void)vfs;
    if (path == NULL) return OS_ERROR;

    wpath = utf8_to_wide(path, NULL);
    if (wpath == NULL) return OS_NOMEM;
    if (!CreateDirectoryW(wpath, NULL)) {
        DWORD err = GetLastError();
        free(wpath);
        return win32_err_to_os(err);
    }
    free(wpath);
    return OS_OK;
}

static int win_vfs_rmdir(const os_vfs* vfs, const char* path) {
    wchar_t* wpath;
    (void)vfs;
    if (path == NULL) return OS_ERROR;

    wpath = utf8_to_wide(path, NULL);
    if (wpath == NULL) return OS_NOMEM;
    if (!RemoveDirectoryW(wpath)) {
        DWORD err = GetLastError();
        free(wpath);
        return win32_err_to_os(err);
    }
    free(wpath);
    return OS_OK;
}

/* Windows has no directory-fsync primitive accessible without opening the
 * directory. Opening a directory requires FILE_FLAG_BACKUP_SEMANTICS, which
 * may not be available in all security contexts. We attempt it; if it fails,
 * we report success (best-effort). */
static int win_vfs_sync_dir(const os_vfs* vfs, const char* path) {
    wchar_t* wpath;
    HANDLE hdir;
    (void)vfs;

    if (path == NULL) return OS_ERROR;

    wpath = utf8_to_wide(path, NULL);
    if (wpath == NULL) return OS_NOMEM;

    hdir = CreateFileW(wpath, GENERIC_WRITE,
                       FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                       NULL, OPEN_EXISTING,
                       FILE_FLAG_BACKUP_SEMANTICS, NULL);
    free(wpath);

    if (hdir == INVALID_HANDLE_VALUE) {
        /* Best-effort: if we can't open the directory, report success. */
        return OS_OK;
    }

    if (!FlushFileBuffers(hdir)) {
        DWORD err = GetLastError();
        CloseHandle(hdir);
        return win32_err_to_os(err);
    }

    CloseHandle(hdir);
    return OS_OK;
}

/* Resolves path to an absolute, drive-qualified UTF-8 path. Truncates to
 * n_out bytes (always NUL-terminated) and reports OS_ERROR if too small. */
static int win_vfs_full_pathname(const os_vfs* vfs, const char* path, int n_out, char* z_out) {
    wchar_t* wpath;
    DWORD need, copied;
    wchar_t* wfull;
    char* utf8;
    int len;
    (void)vfs;
    if (path == NULL || z_out == NULL || n_out <= 0) return OS_ERROR;

    wpath = utf8_to_wide(path, NULL);
    if (wpath == NULL) return OS_NOMEM;

    need = GetFullPathNameW(wpath, 0, NULL, NULL);   /* Required size incl. NUL. */
    if (need == 0) {
        DWORD err = GetLastError();
        free(wpath);
        return win32_err_to_os(err);
    }

    wfull = (wchar_t*)malloc((size_t)need * sizeof(wchar_t));
    if (wfull == NULL) {
        free(wpath);
        SetLastError(ERROR_NOT_ENOUGH_MEMORY);
        return OS_NOMEM;
    }
    copied = GetFullPathNameW(wpath, need, wfull, NULL);
    free(wpath);
    if (copied == 0 || copied >= need) {
        free(wfull);
        return OS_INVAL;
    }

    utf8 = wide_to_utf8(wfull, &len);
    free(wfull);
    if (utf8 == NULL) return OS_NOMEM;

    if (len + 1 > n_out) {
        free(utf8);
        return OS_INVAL;
    }
    memcpy(z_out, utf8, (size_t)len + 1);
    free(utf8);
    return OS_OK;
}

static int win_vfs_randomness(const os_vfs* vfs, int n_byte, char* z_out) {
    NTSTATUS status;
    (void)vfs;
    if (n_byte < 0 || (n_byte > 0 && z_out == NULL)) return OS_ERROR;
    if (n_byte == 0) return OS_OK;

    status = BCryptGenRandom(NULL, (PUCHAR)z_out, (ULONG)n_byte,
                             BCRYPT_USE_SYSTEM_PREFERRED_RNG);
    if (!BCRYPT_SUCCESS(status)) {
        /* BCryptGenRandom returns NTSTATUS, not Win32 error. Map common codes. */
        switch (status) {
            case 0xC0000017:   /* STATUS_NO_MEMORY */
                return OS_NOMEM;
            case 0xC0000008:   /* STATUS_INVALID_HANDLE */
            case 0xC000000D:   /* STATUS_INVALID_PARAMETER */
                return OS_INVAL;
            default:
                return OS_ERROR;
        }
    }
    return OS_OK;
}

static int win_vfs_sleep(const os_vfs* vfs, int microseconds) {
    (void)vfs;
    if (microseconds < 0) return OS_ERROR;
    if (microseconds > 0) Sleep((DWORD)((microseconds + 999) / 1000));
    return OS_OK;
}

static int win_vfs_current_time_ms(const os_vfs* vfs, int64_t* out_ms) {
    FILETIME ft;
    (void)vfs;
    if (out_ms == NULL) return OS_ERROR;

    /* High-resolution variant of GetSystemTimeAsFileTime (Win8+). */
    GetSystemTimePreciseAsFileTime(&ft);
    *out_ms = win_filetime_to_unix_ms(&ft);
    return OS_OK;
}

/* ---------------------------------------------------------------- vfs export */

static const os_vfs rgdb_os_win_vfs = {
    "win32",
    sizeof(win_file),
    1024,                    /* max_pathname: roomy for \\?\-prefixed paths */
    NULL,                    /* app_data */
    win_vfs_open,
    win_vfs_remove,
    win_vfs_access,
    win_vfs_full_pathname,
    win_vfs_path_info,
    win_vfs_mkdir,
    win_vfs_rmdir,
    win_vfs_sync_dir,
    win_vfs_randomness,
    win_vfs_sleep,
    win_vfs_current_time_ms
};

const os_vfs* os_win_vfs(void) {
    return &rgdb_os_win_vfs;
}
