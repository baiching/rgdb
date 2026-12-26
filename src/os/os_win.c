/*
 * os_win.c - native Win32 backend for the os/ VFS module.
 *
 * Paths cross this boundary as UTF-8 and are converted to UTF-16 for Win32
 * calls. File objects are caller-owned storage; this backend keeps only the
 * native handle, lock state, and writable flag in them. A few assert() calls
 * below document low-level preconditions and key lock-state invariants; they
 * are compiled out in release builds (NDEBUG).
 */
#include "os/os_win.h"
#include "common/logger.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <bcrypt.h>

#include <assert.h>   /* assert (compiled out with NDEBUG) */
#include <stdlib.h>   /* malloc, free */
#include <string.h>   /* memset, memcpy, strlen, strcmp */
#include <wchar.h>    /* wcslen */

/* BCryptGenRandom lives in bcrypt.lib. */
#pragma comment(lib, "bcrypt.lib")

#define S_ISDIR(m) (((m) & FILE_ATTRIBUTE_DIRECTORY) != 0)
#define GET_NAME(x) #x


/* Allocates a NUL-terminated UTF-8 copy of wide. */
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

/* Allocates a NUL-terminated UTF-16 copy of utf8.  */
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

/* Lock byte layout is the shared OS_LOCK_* layout from os.h. */

/* Maximum time (ms) to wait out contention on the shared region. */
#define WIN_LOCK_TIMEOUT_MS 1000

/* Maps Win32 error codes (captured immediately after a failed call) to the
 * OS_* code family. Unmapped errors become OS_ERROR; 0 maps to OS_OK. */
static int win32_err_to_os(DWORD err) {
    switch (err) {
        case 0:                       return OS_OK;
        case ERROR_FILE_NOT_FOUND:
        case ERROR_PATH_NOT_FOUND:    return OS_NOTFOUND;
        case ERROR_ACCESS_DENIED:     return OS_PERM;
        case ERROR_WRITE_PROTECT:     return OS_READONLY;
        case ERROR_FILE_EXISTS:
        case ERROR_ALREADY_EXISTS:    return OS_EXISTS;
        case ERROR_DIRECTORY:
        case ERROR_INVALID_NAME:
        case ERROR_INVALID_PARAMETER:
        case ERROR_NO_UNICODE_TRANSLATION:
                                      return OS_INVAL;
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

/* Returns 1 if wpath itself or one of its components is an existing
 * non-directory entry. Used to distinguish a missing path from a path blocked
 * by a regular file on Windows, which reports ERROR_PATH_NOT_FOUND (or, for
 * RemoveDirectoryW on a file, ERROR_DIRECTORY) rather than ENOTDIR. */
static int win_path_hits_nondir(const wchar_t* wpath) {
    size_t len, i;
    wchar_t* prefix;
    int hit = 0;

    len = wcslen(wpath);
    prefix = (wchar_t*)malloc((len + 1) * sizeof(wchar_t));
    if (prefix == NULL) return 0;
    memcpy(prefix, wpath, (len + 1) * sizeof(wchar_t));

    for (i = 0; i <= len; i++) {
        if (i == len || prefix[i] == L'\\' || prefix[i] == L'/') {
            wchar_t sep = prefix[i];
            if (i > 0) {
                DWORD attrs;
                prefix[i] = L'\0';
                attrs = GetFileAttributesW(prefix);
                prefix[i] = sep;
                if (attrs != INVALID_FILE_ATTRIBUTES &&
                    !(attrs & FILE_ATTRIBUTE_DIRECTORY)) {
                    hit = 1;
                    break;
                }
            }
            if (i == len) break;
        }
    }
    free(prefix);
    return hit;
}

/* Maps a failed path operation's Win32 error to OS_*, refining ambiguous
 * path-not-found/non-directory errors when an existing file blocks the path. */
static int win_path_err_to_os(const wchar_t* wpath, DWORD err) {
    if ((err == ERROR_PATH_NOT_FOUND || err == ERROR_DIRECTORY) &&
        win_path_hits_nondir(wpath)) {
        return OS_NOTDIR;
    }
    return win32_err_to_os(err);
}

/* Defined later; used by parent-directory resolution. */
static int win_canonical_path_w(const wchar_t* wpath, wchar_t** out_path);

/* FILETIME (100ns ticks since 1601) -> Unix epoch milliseconds. */
static int64_t win_filetime_to_unix_ms(const FILETIME* ft) {
    ULARGE_INTEGER u;
    u.LowPart = ft->dwLowDateTime;
    u.HighPart = ft->dwHighDateTime;
    return (int64_t)((u.QuadPart - 116444736000000000ULL) / 10000);
}

/* Fills os_file_info from open-handle metadata. NOTE: is_readonly uses the
 * FILE_ATTRIBUTE_READONLY bit; NTFS ACLs are not consulted (checking them
 * would require the security APIs, outside this module's scope). */
static void win_bh_to_file_info(const BY_HANDLE_FILE_INFORMATION* bh,
                                os_file_info* out_info) {
    int is_dir = (bh->dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ? 1 : 0;
    out_info->size = is_dir ? 0
                            : (((int64_t)bh->nFileSizeHigh << 32) |
                               (int64_t)bh->nFileSizeLow);
    out_info->mtime_ms = win_filetime_to_unix_ms(&bh->ftLastWriteTime);
    out_info->is_dir = is_dir;
    out_info->is_readonly = (bh->dwFileAttributes & FILE_ATTRIBUTE_READONLY) ? 1 : 0;
}

/* Initialises an OVERLAPPED for synchronous positional I/O at off. Win32
 * requires a zeroed OVERLAPPED (apart from the offset) for each operation. */
static void ov_setup(OVERLAPPED* ov, int64_t off) {
    assert(ov != NULL);
    assert(off >= 0);
    memset(ov, 0, sizeof(*ov));
    ov->Offset = (DWORD)((uint64_t)off & 0xFFFFFFFF);
    ov->OffsetHigh = (DWORD)((uint64_t)off >> 32);
}

/* Locks [off, off+len). exclusive=0 -> shared lock, else exclusive.
 * Fails immediately (LOCKFILE_FAIL_IMMEDIATELY); on lock-violation it retries
 * with Sleep(1) until wait_ms milliseconds have elapsed. Returns OS_OK on
 * success, or an OS_* code on failure (OS_BUSY for contention, mapped error
 * otherwise). Note: the 64-bit length is split into Win32's low/high DWORD
 * arguments. */
static int win_lock_region(HANDLE h, int64_t off, int64_t len, int exclusive, int wait_ms) {
    OVERLAPPED ov;
    DWORD flags = LOCKFILE_FAIL_IMMEDIATELY | (exclusive ? LOCKFILE_EXCLUSIVE_LOCK : 0);
    ULONGLONG start_ms = GetTickCount64();
    assert(h != NULL && h != INVALID_HANDLE_VALUE);
    assert(off >= 0);
    assert(len > 0);
    assert(exclusive == 0 || exclusive == 1);
    assert(wait_ms >= 0);
    ov_setup(&ov, off);

    for (;;) {
        if (LockFileEx(h, flags, 0,
                       (DWORD)((uint64_t)len & 0xFFFFFFFF),
                       (DWORD)((uint64_t)len >> 32), &ov)) {
            return OS_OK;
        }
        DWORD err = GetLastError();
        if (err == ERROR_LOCK_VIOLATION) {
            /* Contention: wait and retry until the deadline. */
            if (wait_ms <= 0 ||
                (GetTickCount64() - start_ms) >= (ULONGLONG)wait_ms) {
                return OS_BUSY;
            }
            Sleep(1);
            continue;
        }
        /* Real failure (not contention). */
        return win32_err_to_os(err);
    }
}

/* Releases [off, off+len). Returns OS_OK or an OS_* error code. Treats an
 * already-unlocked range as success so cleanup paths are idempotent. */
static int win_unlock_region(HANDLE h, int64_t off, int64_t len) {
    OVERLAPPED ov;
    DWORD err;
    assert(h != NULL && h != INVALID_HANDLE_VALUE);
    assert(off >= 0);
    assert(len > 0);
    ov_setup(&ov, off);
    if (UnlockFileEx(h, 0,
                     (DWORD)((uint64_t)len & 0xFFFFFFFF),
                     (DWORD)((uint64_t)len >> 32), &ov)) {
        return OS_OK;
    }
    err = GetLastError();
    if (err == ERROR_NOT_LOCKED) return OS_OK;
    return win32_err_to_os(err);
}

/* ---------------------------------------------------------------- io methods */

static int win_file_unlock(os_file* file, int lock_type);

/* Closes the native handle and releases all held locks. Idempotent: closing
 * an already-closed file returns OS_OK. The caller-owned os_file buffer is
 * reset to the closed state but not freed. */
static int win_file_close(os_file* file) {
    win_file* p = (win_file*)file;
    int rc;

    if (p == NULL) return OS_INVAL;
    if (p->h == NULL) {
        return OS_OK;   /* Already closed. */
    }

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

    if (p == NULL) return OS_INVAL;
    if (p->h == NULL) return OS_ERROR;
    if (buf == NULL || amount < 0 || offset < 0) return OS_INVAL;
    if (offset > INT64_MAX - (int64_t)amount) return OS_INVAL;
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

    if (p == NULL) return OS_INVAL;
    if (p->h == NULL) return OS_ERROR;
    if (buf == NULL || amount < 0 || offset < 0) return OS_INVAL;
    if (offset > INT64_MAX - (int64_t)amount) return OS_INVAL;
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

/* Resizes the file to size bytes. Requires a writable handle. Uses
 * FileEndOfFileInfo so the shared file pointer is not moved. */
static int win_file_truncate(os_file* file, int64_t size) {
    win_file* p = (win_file*)file;
    FILE_END_OF_FILE_INFO eof;

    if (p == NULL) return OS_INVAL;
    if (p->h == NULL) return OS_ERROR;
    if (size < 0) return OS_INVAL;
    if (!p->writable) return OS_READONLY;

    eof.EndOfFile.QuadPart = size;
    if (!SetFileInformationByHandle(p->h, FileEndOfFileInfo,
                                     &eof, sizeof(eof))) {
        return win32_err_to_os(GetLastError());
    }
    return OS_OK;
}

/* Reserves FileAllocationInfo space without changing the logical EOF (the
 * documented cross-platform preallocate contract in os.h). If size is not
 * larger than the current logical size it succeeds as a no-op. */
static int win_file_preallocate(os_file* file, int64_t size) {
    win_file* p = (win_file*)file;
    LARGE_INTEGER current;
    FILE_ALLOCATION_INFO alloc;

    if (p == NULL) return OS_INVAL;
    if (p->h == NULL) return OS_ERROR;
    if (size < 0) return OS_INVAL;
    if (!p->writable) return OS_READONLY;
    if (!GetFileSizeEx(p->h, &current)) {
        return win32_err_to_os(GetLastError());
    }
    if (size <= current.QuadPart) return OS_OK;
    alloc.AllocationSize.QuadPart = size;
    if (!SetFileInformationByHandle(p->h, FileAllocationInfo,
                                     &alloc, sizeof(alloc))) {
        return win32_err_to_os(GetLastError());
    }
    return OS_OK;
}

/* Sync flag contract lives in os.h. OS_SYNC_DATAONLY is not distinguishable
 * on Windows: FlushFileBuffers flushes data and metadata together, so
 * DATAONLY is upgraded to a full sync. Unknown flag bits are OS_INVAL. */
static int win_file_sync(os_file* file, int flags) {
    win_file* p = (win_file*)file;
    if (p == NULL) return OS_INVAL;
    if (p->h == NULL) return OS_ERROR;
    if (flags & ~(OS_SYNC_DATAONLY | OS_SYNC_FULL)) return OS_INVAL;
    if (!p->writable) return OS_READONLY;
    if (!FlushFileBuffers(p->h)) {
        return win32_err_to_os(GetLastError());
    }
    return OS_OK;
}

/* Queries the current file size through the open handle. */
static int win_file_file_size(os_file* file, int64_t* out_size) {
    win_file* p = (win_file*)file;
    LARGE_INTEGER li;
    if (p == NULL) return OS_INVAL;
    if (p->h == NULL) return OS_ERROR;
    if (out_size == NULL) return OS_INVAL;
    if (!GetFileSizeEx(p->h, &li)) {
        return win32_err_to_os(GetLastError());
    }
    *out_size = li.QuadPart;
    return OS_OK;
}

/* Fills metadata for the open handle (size, mtime, directory/readonly bits). */
static int win_file_file_info(os_file* file, os_file_info* out_info) {
    win_file* p = (win_file*)file;
    BY_HANDLE_FILE_INFORMATION bh;
    if (p == NULL) return OS_INVAL;
    if (p->h == NULL) return OS_ERROR;
    if (out_info == NULL) return OS_INVAL;
    if (!GetFileInformationByHandle(p->h, &bh)) {
        return win32_err_to_os(GetLastError());
    }

    win_bh_to_file_info(&bh, out_info);
    return OS_OK;
}

/* Releases all three lock ranges used by this backend. Idempotent. Returns
 * OS_OK only if every release succeeded. */
static int win_unlock_all_locks(win_file* p) {
    int rc_pending, rc_reserved, rc_shared;
    rc_pending = win_unlock_region(p->h, OS_LOCK_PENDING_BYTE, 1);
    rc_reserved = win_unlock_region(p->h, OS_LOCK_RESERVED_BYTE, 1);
    rc_shared = win_unlock_region(p->h, OS_LOCK_SHARED_FIRST, OS_LOCK_SHARED_SIZE);
    if (rc_pending != OS_OK) return rc_pending;
    if (rc_reserved != OS_OK) return rc_reserved;
    return rc_shared;
}

/* Acquires lock_type on top of the currently held level (SQLite-style ladder:
 * SHARED -> RESERVED -> PENDING -> EXCLUSIVE, each step requires the one below).
 * Returns OS_OK, OS_BUSY on contention, a mapped OS_* error on OS failure,
 * OS_ERROR on ladder misuse, or OS_INVAL for an invalid level. */
static int win_file_lock(os_file* file, int lock_type) {
    win_file* p = (win_file*)file;
    int rc;

    if (p == NULL) return OS_INVAL;
    if (p->h == NULL) return OS_ERROR;
    assert(p->lock_type >= OS_LOCK_NONE && p->lock_type <= OS_LOCK_EXCLUSIVE);
    if (lock_type <= OS_LOCK_NONE || lock_type > OS_LOCK_EXCLUSIVE) return OS_INVAL;
    if (p->lock_type >= lock_type) {
        return OS_OK;        /* Already held. */
    }

    switch (lock_type) {
        case OS_LOCK_SHARED: {
            /* Probe the pending byte first: PENDING and EXCLUSIVE holders
             * keep a write lock on it, so this fails fast instead of
             * blocking, preventing readers from starving a writer that is
             * waiting to upgrade. */
            rc = win_lock_region(p->h, OS_LOCK_PENDING_BYTE, 1, 0, 0);
            if (rc != OS_OK) return rc;
            /* Wait out any EXCLUSIVE holder of the region. */
            rc = win_lock_region(p->h, OS_LOCK_SHARED_FIRST, OS_LOCK_SHARED_SIZE, 0,
                                 WIN_LOCK_TIMEOUT_MS);
            if (rc != OS_OK) {
                int cleanup_rc = win_unlock_region(p->h, OS_LOCK_PENDING_BYTE, 1);
                if (cleanup_rc != OS_OK) return OS_ERROR;
                return rc;
            }
            /* Probe released; the region read lock now protects us. */
            rc = win_unlock_region(p->h, OS_LOCK_PENDING_BYTE, 1);
            if (rc != OS_OK) {
                /* Drop the region lock so we do not report success while a
                 * stray probe/region lock remains held. */
                (void)win_unlock_region(p->h, OS_LOCK_SHARED_FIRST, OS_LOCK_SHARED_SIZE);
                return OS_ERROR;
            }
            p->lock_type = OS_LOCK_SHARED;
            return OS_OK;
        }

        case OS_LOCK_RESERVED:
            if (p->lock_type != OS_LOCK_SHARED) return OS_ERROR;
            rc = win_lock_region(p->h, OS_LOCK_RESERVED_BYTE, 1, 1, 0);
            if (rc != OS_OK) return rc;
            p->lock_type = OS_LOCK_RESERVED;
            return OS_OK;

        case OS_LOCK_PENDING:
            if (p->lock_type < OS_LOCK_RESERVED) return OS_ERROR;
            rc = win_lock_region(p->h, OS_LOCK_PENDING_BYTE, 1, 1, 0);
            if (rc != OS_OK) return rc;
            p->lock_type = OS_LOCK_PENDING;
            return OS_OK;

        case OS_LOCK_EXCLUSIVE: {
            if (p->lock_type != OS_LOCK_PENDING) return OS_ERROR;
            /* Drop our own shared lock (same-handle range locks cannot nest),
             * then take the whole region exclusively. We hold PENDING, so no
             * new SHARED locks can appear while we try. */
            rc = win_unlock_region(p->h, OS_LOCK_SHARED_FIRST, OS_LOCK_SHARED_SIZE);
            if (rc != OS_OK) {
                return rc;   /* Can't drop shared: state unchanged. */
            }
            rc = win_lock_region(p->h, OS_LOCK_SHARED_FIRST, OS_LOCK_SHARED_SIZE, 1, 0);
            if (rc != OS_OK) {
                /* Exclusive failed: re-acquire shared lock. If this also
                 * fails, we're left with no lock on the region. */
                int reacquire_rc = win_lock_region(p->h, OS_LOCK_SHARED_FIRST,
                                                    OS_LOCK_SHARED_SIZE, 0,
                                                    WIN_LOCK_TIMEOUT_MS);
                if (reacquire_rc != OS_OK) {
                    /* We lost the shared lock entirely. Release PENDING and
                     * RESERVED before recording NONE; only record NONE when
                     * the OS locks actually match it. */
                    int cleanup_rc = win_unlock_all_locks(p);
                    if (cleanup_rc == OS_OK) {
                        p->lock_type = OS_LOCK_NONE;
                    }
                    return OS_ERROR;
                }
                /* Shared lock restored, but we're not exclusive. */
                assert(p->lock_type == OS_LOCK_PENDING);
                return rc;
            }
            p->lock_type = OS_LOCK_EXCLUSIVE;
            return OS_OK;
        }
    }
    return OS_ERROR;   /* Unreachable. */
}

/* Downgrades to lock_type, releasing every lock level above it.
 * unlock(NONE) releases all lock ranges regardless of recorded state, so a
 * handle with a previously leaked lock can still be cleaned up, and only
 * records NONE when every release succeeds. Returns OS_OK, or a mapped OS_*;
 * a failed EXCLUSIVE->SHARED re-acquire releases all ranges and returns
 * OS_ERROR (state NONE only if cleanup succeeded). */
static int win_file_unlock(os_file* file, int lock_type) {
    win_file* p = (win_file*)file;
    int rc;

    if (p == NULL) return OS_INVAL;
    if (p->h == NULL) return OS_ERROR;
    assert(p->lock_type >= OS_LOCK_NONE && p->lock_type <= OS_LOCK_EXCLUSIVE);
    if (lock_type < OS_LOCK_NONE || lock_type > OS_LOCK_EXCLUSIVE) return OS_INVAL;

    if (lock_type == OS_LOCK_NONE) {
        rc = win_unlock_all_locks(p);
        if (rc != OS_OK) return rc;
        p->lock_type = OS_LOCK_NONE;
        return OS_OK;
    }
    if (p->lock_type == OS_LOCK_NONE || p->lock_type <= lock_type) {
        return OS_OK;
    }


    /* EXCLUSIVE: drop the region lock; every lower level still holds SHARED,
     * so re-acquire our shared lock on the way down. The result is the
     * PENDING state (region shared lock plus PENDING/RESERVED bytes). */
    if (p->lock_type == OS_LOCK_EXCLUSIVE) {
        rc = win_unlock_region(p->h, OS_LOCK_SHARED_FIRST, OS_LOCK_SHARED_SIZE);
        if (rc != OS_OK) {
            /* Can't drop exclusive lock: state unchanged. */
            return rc;
        }
        /* Re-acquire shared lock. */
        rc = win_lock_region(p->h, OS_LOCK_SHARED_FIRST, OS_LOCK_SHARED_SIZE, 0,
                             WIN_LOCK_TIMEOUT_MS);
        if (rc != OS_OK) {
            /* We lost the region lock entirely. Release PENDING/RESERVED (and
             * any shared lock) before recording NONE. */
            int cleanup_rc = win_unlock_all_locks(p);
            if (cleanup_rc == OS_OK) {
                p->lock_type = OS_LOCK_NONE;
            }
            return OS_ERROR;
        }
        p->lock_type = OS_LOCK_PENDING;
        if (lock_type >= OS_LOCK_PENDING) return OS_OK;
    }

    /* Release bytes above the requested level, updating the recorded state as
     * each individual OS unlock succeeds. */
    if (p->lock_type == OS_LOCK_PENDING && lock_type < OS_LOCK_PENDING) {
        rc = win_unlock_region(p->h, OS_LOCK_PENDING_BYTE, 1);
        if (rc != OS_OK) return rc;
        p->lock_type = OS_LOCK_RESERVED;
    }
    if (p->lock_type == OS_LOCK_RESERVED && lock_type < OS_LOCK_RESERVED) {
        rc = win_unlock_region(p->h, OS_LOCK_RESERVED_BYTE, 1);
        if (rc != OS_OK) return rc;
        p->lock_type = OS_LOCK_SHARED;
    }
    return OS_OK;
}

/* Vtable bound to every os_file created by this backend. */
static const os_io_methods win_io_methods = {
    win_file_close,
    win_file_read,
    win_file_write,
    win_file_truncate,
    win_file_sync,
    win_file_file_size,
    win_file_file_info,
    win_file_lock,
    win_file_unlock,
    win_file_preallocate
};

/* ---------------------------------------------------------------- vfs methods */

/* Initialises caller-provided storage as a closed, unlocked win_file handle.
 * Safe to call on a buffer before open so failed opens leave close() valid. */
void os_win_init_file(os_file* file) {
    win_file* p;
    if (file == NULL) return;
    p = (win_file*)file;
    memset(p, 0, sizeof(*p));
    p->base.methods = &win_io_methods;
    p->h = NULL;
    p->lock_type = OS_LOCK_NONE;
}

/* Opens or creates path and initialises out_file (caller provides a buffer of
 * at least vfs->os_file_size bytes). out_file is reset before validation so a
 * failed open still leaves a valid closed handle. out_flags, if non-NULL,
 * receives the effective OS_OPEN_* flags. */
static int win_vfs_open(const os_vfs* vfs, const char* path, os_file* out_file, int flags, int* out_flags) {
    win_file* p;
    wchar_t* wpath;
    DWORD access, disposition, attrs;
    HANDLE h;

    (void)vfs;
    if (out_file != NULL) os_win_init_file(out_file);
    if (path == NULL || out_file == NULL) return OS_INVAL;
    if ((flags & (OS_OPEN_READONLY | OS_OPEN_READWRITE)) == 0 ||
        (flags & (OS_OPEN_READONLY | OS_OPEN_READWRITE)) ==
            (OS_OPEN_READONLY | OS_OPEN_READWRITE)) return OS_INVAL;
    if ((flags & OS_OPEN_EXCLUSIVE) && !(flags & OS_OPEN_CREATE)) return OS_INVAL;
    if (flags & ~(OS_OPEN_READONLY | OS_OPEN_READWRITE | OS_OPEN_CREATE | OS_OPEN_EXCLUSIVE))
        return OS_INVAL;

    wpath = utf8_to_wide(path, NULL);
    if (wpath == NULL) return win32_err_to_os(GetLastError());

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
        int rc;
        /* Opening a directory without FILE_FLAG_BACKUP_SEMANTICS fails with
         * ACCESS_DENIED; report it as OS_ISDIR rather than OS_PERM. */
        if (err == ERROR_ACCESS_DENIED) {
            DWORD a = GetFileAttributesW(wpath);
            if (a != INVALID_FILE_ATTRIBUTES &&
                (a & FILE_ATTRIBUTE_DIRECTORY)) {
                free(wpath);
                return OS_ISDIR;
            }
        }
        rc = win_path_err_to_os(wpath, err);
        free(wpath);
        return rc;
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
    p->h = h;
    p->writable = (flags & OS_OPEN_READWRITE) != 0;

    if (out_flags) {
        *out_flags = (flags & OS_OPEN_READWRITE) ? OS_OPEN_READWRITE : OS_OPEN_READONLY;
        if (flags & OS_OPEN_CREATE)    *out_flags |= OS_OPEN_CREATE;
        if (flags & OS_OPEN_EXCLUSIVE) *out_flags |= OS_OPEN_EXCLUSIVE;
    }
    return OS_OK;
}

/* Resolves a wide path to an absolute, drive-qualified path. Returns an
 * allocated string in *out_abs. */
static int win_abs_path_w(const wchar_t* wpath, wchar_t** out_abs) {
    DWORD need, copied;
    DWORD saved_err;
    wchar_t* abs;

    *out_abs = NULL;

    need = GetFullPathNameW(wpath, 0, NULL, NULL);
    if (need == 0) {
        saved_err = GetLastError();
        return win32_err_to_os(saved_err);
    }

    abs = (wchar_t*)malloc((size_t)need * sizeof(wchar_t));
    if (abs == NULL) return OS_NOMEM;

    copied = GetFullPathNameW(wpath, need, abs, NULL);
    if (copied == 0) {
        saved_err = GetLastError();
        free(abs);
        return win32_err_to_os(saved_err);
    }
    if (copied >= need) {
        free(abs);
        return OS_INVAL;
    }
    *out_abs = abs;
    return OS_OK;
}

/* Extracts the parent directory of an absolute wide path into an allocated
 * string. Keeps the trailing separator for drive roots ("C:\"). */
static int win_parent_dir_w(const wchar_t* wabs, wchar_t** out_parent) {
    const wchar_t* p;
    const wchar_t* last_sep = NULL;
    size_t parent_len;
    wchar_t* parent;

    *out_parent = NULL;

    for (p = wabs; *p != L'\0'; p++) {
        if (*p == L'\\' || *p == L'/') last_sep = p;
    }
    if (last_sep == NULL) return OS_ERROR;

    parent_len = (size_t)(last_sep - wabs);
    /* "C:\file" must yield "C:\", not drive-relative "C:"; likewise preserve
     * a leading root separator. */
    if (parent_len == 0 || wabs[parent_len - 1] == L':') {
        parent_len++;
    }

    parent = (wchar_t*)malloc((parent_len + 1) * sizeof(wchar_t));
    if (parent == NULL) return OS_NOMEM;
    memcpy(parent, wabs, parent_len * sizeof(wchar_t));
    parent[parent_len] = L'\0';
    *out_parent = parent;
    return OS_OK;
}

/* Derives and canonicalizes the parent directory of wpath. Trailing
 * separators are ignored; a root path has no parent -> OS_INVAL. The parent
 * must exist and be a directory (OS_NOTFOUND/OS_NOTDIR otherwise). Symlinks
 * and junctions in the parent are followed via GetFinalPathNameByHandleW. */
static int win_resolve_parent_w(const wchar_t* wpath, wchar_t** out_parent) {
    wchar_t* wabs = NULL;
    wchar_t* wparent = NULL;
    wchar_t* wcanon = NULL;
    size_t len;
    DWORD attrs, saved_err;
    int rc;

    *out_parent = NULL;
    rc = win_abs_path_w(wpath, &wabs);
    if (rc != OS_OK) return rc;

    len = wcslen(wabs);
    while (len > 1 && (wabs[len - 1] == L'\\' || wabs[len - 1] == L'/')) {
        if (len == 3 && wabs[1] == L':') break;   /* Preserve "C:\". */
        wabs[--len] = L'\0';
    }
    if ((len == 1 && (wabs[0] == L'\\' || wabs[0] == L'/')) ||
        (len == 3 && wabs[1] == L':' &&
         (wabs[2] == L'\\' || wabs[2] == L'/'))) {
        free(wabs);
        return OS_INVAL;   /* Root has no parent. */
    }

    rc = win_parent_dir_w(wabs, &wparent);
    free(wabs);
    if (rc != OS_OK) return rc;

    rc = win_canonical_path_w(wparent, &wcanon);
    free(wparent);
    if (rc != OS_OK) return rc;

    attrs = GetFileAttributesW(wcanon);
    if (attrs == INVALID_FILE_ATTRIBUTES) {
        saved_err = GetLastError();
        rc = win_path_err_to_os(wcanon, saved_err);
        free(wcanon);
        return rc;
    }
    if (!(attrs & FILE_ATTRIBUTE_DIRECTORY)) {
        free(wcanon);
        return OS_NOTDIR;
    }
    *out_parent = wcanon;
    return OS_OK;
}

/* Opens directory wdir with FILE_FLAG_BACKUP_SEMANTICS and flushes it.
 * Reports open, non-directory and flush failures rather than claiming
 * durability. */
static int win_sync_dir_wide(const wchar_t* wdir) {
    HANDLE hdir;
    BY_HANDLE_FILE_INFORMATION info;
    DWORD saved_err;

    // opens a handle to wdir with write access
    hdir = CreateFileW(wdir, GENERIC_WRITE,
                       FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                       NULL, OPEN_EXISTING,
                       FILE_FLAG_BACKUP_SEMANTICS, NULL);

    if (hdir == INVALID_HANDLE_VALUE) {
        saved_err = GetLastError();
        return win_path_err_to_os(wdir, saved_err);
    }

    if (!GetFileInformationByHandle(hdir, &info)) {
        saved_err = GetLastError();
        CloseHandle(hdir);
        return win32_err_to_os(saved_err);
    }

    // if FILE_ATTRIBUTE_DIRECTORY is missing, returns error
    if (!(info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
        CloseHandle(hdir);
        return OS_NOTDIR;
    }

    if (!FlushFileBuffers(hdir)) { //if flush was a failure clean and return error
        saved_err = GetLastError();
        CloseHandle(hdir);
        return win32_err_to_os(saved_err);
    }

    CloseHandle(hdir);
    return OS_OK;
}

/* Deletes a file, clearing FILE_ATTRIBUTE_READONLY and retrying if the first
 * DeleteFileW is denied because of that attribute. Restores the attribute if
 * the retry fails so a failed removal does not silently change metadata. */
static BOOL win_delete_file_w(const wchar_t* wpath, DWORD* out_err) {
    DWORD err;
    if (DeleteFileW(wpath)) return TRUE;
    err = GetLastError();
    if (err == ERROR_ACCESS_DENIED) {
        DWORD attrs = GetFileAttributesW(wpath);
        if (attrs != INVALID_FILE_ATTRIBUTES &&
            !(attrs & FILE_ATTRIBUTE_DIRECTORY) &&
            (attrs & FILE_ATTRIBUTE_READONLY)) {
            if (SetFileAttributesW(wpath, attrs & ~FILE_ATTRIBUTE_READONLY)) {
                if (DeleteFileW(wpath)) return TRUE;
                err = GetLastError();
                (void)SetFileAttributesW(wpath, attrs);
                *out_err = err;
                return FALSE;
            }
        }
    }
    *out_err = err;
    return FALSE;
}

/* Removes a directory, clearing FILE_ATTRIBUTE_READONLY and retrying if the
 * first RemoveDirectoryW is denied because of that attribute. Restores the
 * attribute if the retry fails. */
static BOOL win_remove_dir_w(const wchar_t* wpath, DWORD* out_err) {
    DWORD err;
    if (RemoveDirectoryW(wpath)) return TRUE;
    err = GetLastError();
    if (err == ERROR_ACCESS_DENIED) {
        DWORD attrs = GetFileAttributesW(wpath);
        if (attrs != INVALID_FILE_ATTRIBUTES &&
            (attrs & FILE_ATTRIBUTE_DIRECTORY) &&
            (attrs & FILE_ATTRIBUTE_READONLY)) {
            if (SetFileAttributesW(wpath, attrs & ~FILE_ATTRIBUTE_READONLY)) {
                if (RemoveDirectoryW(wpath)) return TRUE;
                err = GetLastError();
                (void)SetFileAttributesW(wpath, attrs);
                *out_err = err;
                return FALSE;
            }
        }
    }
    *out_err = err;
    return FALSE;
}

/* Removes a file. If sync_dir=1, also flushes the parent directory to ensure
 * the removal is durable.  */
static int win_vfs_remove_file(const os_vfs* vfs, const char* path, int sync_dir) {
    wchar_t* wpath = NULL;
    wchar_t* wparent = NULL;
    DWORD saved_err;
    int rc = OS_OK;

    (void)vfs;
    if (path == NULL) return OS_INVAL;

    wpath = utf8_to_wide(path, NULL);
    if (wpath == NULL) return win32_err_to_os(GetLastError());

    if (sync_dir) {

        rc = win_resolve_parent_w(wpath, &wparent);

        if (rc != OS_OK) {
            free(wpath);
            return rc;
        }
    }

    // trying delete directly
    if (DeleteFileW(wpath)) {
        goto Sync;
    }

    saved_err = GetLastError();
    // if aceess denied
        if (saved_err == ERROR_ACCESS_DENIED) {

            DWORD attrs = GetFileAttributesW(wpath);

        if (attrs != INVALID_FILE_ATTRIBUTES) {

            if (attrs & FILE_ATTRIBUTE_DIRECTORY) {
                rc = OS_ISDIR;
                goto cleanup;
            }

            if (attrs & FILE_ATTRIBUTE_READONLY) {
                if (SetFileAttributesW(wpath, attrs & ~FILE_ATTRIBUTE_READONLY)) {

                    if (DeleteFileW(wpath)) {
                        goto Sync;
                    }

                    saved_err = GetLastError();
                    (void)SetFileAttributesW(wpath, attrs);
                }

            }
        }
        free(wparent);
        free(wpath);
        return rc;
    }

    rc = win_path_err_to_os(wpath, saved_err);
    goto cleanup;

    Sync:
    if (sync_dir) {
        rc = win_sync_dir_wide(wparent);
    }

cleanup:
        free(wparent);
        if (rc != OS_OK) {
            free(wpath);
            return rc;
        }
    }

    free(wpath);
    return OS_OK;
}

/* Atomic rename (os.h flags). */
static int win_vfs_rename(const os_vfs* vfs, const char* old_path,
                          const char* new_path, int flags) {
    wchar_t* wold = NULL;
    wchar_t* wnew = NULL;
    wchar_t* wold_dir = NULL;
    wchar_t* wnew_dir = NULL;
    DWORD move_flags = MOVEFILE_WRITE_THROUGH;
    int rc;

    (void)vfs;
    if (old_path == NULL    || 
        new_path == NULL    || 
        old_path[0] == '\0' ||
        new_path[0] == '\0'
        ) {

        return OS_INVAL;

    }

    // rejecting unsupported flags
    if (flags & ~(OS_RENAME_REPLACE | OS_RENAME_SYNC_DIR)) {

        return OS_INVAL;

    }
    if (flags & ~(OS_RENAME_REPLACE | OS_RENAME_SYNC_DIR)) return OS_INVAL;

    wold = utf8_to_wide(old_path, NULL);
    if (wold == NULL) {

        return win32_err_to_os(GetLastError());

    }

    wnew = utf8_to_wide(new_path, NULL);
    if (wnew == NULL) {

        rc = win32_err_to_os(GetLastError());
        free(wold);

        return rc;
    }

    // flags state to OS_RENAME_SYNC_DIR
    if (flags & OS_RENAME_SYNC_DIR) {
        rc = win_resolve_parent_w(wold, &wold_dir);
        if (rc != OS_OK) {

            free(wold);
            free(wnew);

            return rc;
        }

        // resolve for new name
        rc = win_resolve_parent_w(wnew, &wnew_dir);
        if (rc != OS_OK) {
            free(wold_dir);
            free(wold);
            free(wnew);
            return rc;
        }
    }

    // if replace permission is allowed add it to local flag
    if (flags & OS_RENAME_REPLACE) {
        move_flags |= MOVEFILE_REPLACE_EXISTING;
    }

    if (!MoveFileExW(wold, wnew, move_flags)) {
        DWORD err = GetLastError();
        if ((err == ERROR_PATH_NOT_FOUND || err == ERROR_DIRECTORY) &&
            (win_path_hits_nondir(wold) || win_path_hits_nondir(wnew))
            ) {

            LOG("Path not found.");
            rc = OS_NOTDIR;

        } 

        else {
            rc = win32_err_to_os(err);
        }

        free(wold_dir);
        free(wnew_dir);
        free(wold);
        free(wnew);
        return rc;
    }

    // we sync the change 
    if (flags & OS_RENAME_SYNC_DIR) {

        rc = win_sync_dir_wide(wold_dir);

        if (rc == OS_OK && wcscmp(wold_dir, wnew_dir) != 0) {

            rc = win_sync_dir_wide(wnew_dir);

        }

        free(wold_dir);
        free(wnew_dir);
        free(wold);
        free(wnew);

        return rc;
    }

    free(wold);
    free(wnew);
    return OS_OK;
}

/* It checks if the given path exists and whether you have read or read/write permission to it, 
 * putting 1 (yes) or 0 (no) into *out_res */
static int win_vfs_access(const os_vfs* vfs, const char* path, int flags, int* out_res) {
    wchar_t* wpath;
    DWORD attrs;
    (void)vfs;

    if (path == NULL || out_res == NULL) {
            return OS_INVAL;
    }

    // checking the flag
    if (flags != OS_ACCESS_EXISTS &&
        flags != OS_ACCESS_READ &&
        flags != OS_ACCESS_READWRITE) {
        return OS_INVAL;
    }

    *out_res = 0;
    wpath = utf8_to_wide(path, NULL);
    if (wpath == NULL) return win32_err_to_os(GetLastError());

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

    /* if it has only read permission */
    DWORD want;
    if (flags == OS_ACCESS_READ) {
        want = GENERIC_READ;
    }
    else {
        want = (GENERIC_READ | GENERIC_WRITE);
    }

    // creating handle with either read or read+write permission
        HANDLE h = CreateFileW(wpath, want,
                               FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                               NULL, OPEN_EXISTING,
                               FILE_FLAG_BACKUP_SEMANTICS, NULL);
        free(wpath);

    // if handle is valid closes the handle and sets out_res to 1
        if (h != INVALID_HANDLE_VALUE) {
            CloseHandle(h);
            *out_res = 1;
            return OS_OK;
        }

    // if handle is invalid, this is error handle block
        DWORD err = GetLastError();
        /* ACCESS_DENIED or SHARING_VIOLATION mean "no access"; other errors
         * are real failures. */
        if (err == ERROR_ACCESS_DENIED || err == ERROR_SHARING_VIOLATION) {
            return OS_OK;
        }
        return win32_err_to_os(err);
    }
}

/* Queries path metadata through an open handle so symlinks are followed and
 * the result matches file_info (and POSIX stat). */
static int win_vfs_path_info(const os_vfs* vfs, const char* path, os_file_info* out_info) {
    wchar_t* wpath;
    HANDLE h;
    BY_HANDLE_FILE_INFORMATION bh;
    int rc;
    (void)vfs;
    if (path == NULL || out_info == NULL) return OS_INVAL;

    wpath = utf8_to_wide(path, NULL);
    if (wpath == NULL) return win32_err_to_os(GetLastError());

    h = CreateFileW(wpath, 0,
                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                    NULL, OPEN_EXISTING,
                    FILE_FLAG_BACKUP_SEMANTICS, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        DWORD err = GetLastError();
        rc = win_path_err_to_os(wpath, err);
        free(wpath);
        return rc;
    }
    free(wpath);

    if (!GetFileInformationByHandle(h, &bh)) {
        DWORD err = GetLastError();
        CloseHandle(h);
        return win32_err_to_os(err);
    }
    CloseHandle(h);
    win_bh_to_file_info(&bh, out_info);
    return OS_OK;
}

/* Creates a single directory; existing paths and missing parents map through
 * win32_err_to_os (typically OS_EXISTS / OS_NOTFOUND). */
static int win_vfs_mkdir(const os_vfs* vfs, const char* path) {
    wchar_t* wpath;
    int rc;
    (void)vfs;
    if (path == NULL) return OS_INVAL;

    wpath = utf8_to_wide(path, NULL);
    if (wpath == NULL) return win32_err_to_os(GetLastError());
    if (!CreateDirectoryW(wpath, NULL)) {
        DWORD err = GetLastError();
        rc = win_path_err_to_os(wpath, err);
        free(wpath);
        return rc;
    }
    free(wpath);
    return OS_OK;
}

/* Removes an empty directory. Non-empty or missing paths return mapped OS_*;
 * read-only directories have FILE_ATTRIBUTE_READONLY cleared and retried
 */
static int win_vfs_rmdir(const os_vfs* vfs, const char* path) {
    wchar_t* wpath;
    DWORD saved_err;
    int rc;
    (void)vfs;
    if (path == NULL) {
        return OS_INVAL;
    }

    wpath = utf8_to_wide(path, NULL);
    if (wpath == NULL) {
        return win32_err_to_os(GetLastError());
    }

    if (!win_remove_dir_w(wpath, &saved_err)) {
        rc = win_path_err_to_os(wpath, saved_err);
        LOG("removing the folder failed. Error code: %d", rc);
        free(wpath);
        return rc;
    }
    free(wpath);
    return OS_OK;
}

/* Flushes a directory after resolving path to an absolute canonical directory
 * path. Reports failure instead of claiming durability on a best-effort basis. */
static int win_vfs_sync_dir(const os_vfs* vfs, const char* path) {
    wchar_t* wpath;
    wchar_t* wcanon = NULL;
    int rc;
    (void)vfs;

    if (path == NULL) return OS_INVAL;

    wpath = utf8_to_wide(path, NULL);
    if (wpath == NULL) return win32_err_to_os(GetLastError());

    rc = win_canonical_path_w(wpath, &wcanon);
    free(wpath);
    if (rc != OS_OK) return rc;

    rc = win_sync_dir_wide(wcanon);
    free(wcanon);
    return rc;
}

/* Flushes the canonicalized parent directory of path (after create/mkdir/remove/rename).
 * Missing or non-directory parent -> OS_NOTFOUND/OS_NOTDIR. */
static int win_vfs_sync_parent_dir(const os_vfs* vfs, const char* path) {
    wchar_t* wpath;
    wchar_t* wparent = NULL;
    int rc;
    (void)vfs;

    if (path == NULL || path[0] == '\0') return OS_INVAL;

    wpath = utf8_to_wide(path, NULL);
    if (wpath == NULL) return win32_err_to_os(GetLastError());
    rc = win_resolve_parent_w(wpath, &wparent);
    free(wpath);
    if (rc != OS_OK) return rc;
    rc = win_sync_dir_wide(wparent);
    free(wparent);
    return rc;
}

/* Resolves wpath to a fully canonical wide path in *out_path.
 * 
 * Opens a handle to the target and asks Windows for its final path
 * (symlinks, 8.3 names, etc. resolved). 
 * 
 * If the target doesn't exist yet, 
 * falls back to plain string normalization via win_abs_path_w.
 * Returns an allocated string; caller frees. */
static int win_canonical_path_w(const wchar_t* wpath, wchar_t** out_path) {
    HANDLE h;
    DWORD err, cap, len;
    wchar_t* buf;

    *out_path = NULL;

    // to open a file
    h = CreateFileW(wpath, 0, // it's zero because we only use it to handle filepaths, not files
                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                    NULL, OPEN_EXISTING,
                    FILE_FLAG_BACKUP_SEMANTICS, NULL);

    if (h == INVALID_HANDLE_VALUE) {
        err = GetLastError();
        if (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND ||
            err == ERROR_DIRECTORY) {
            return win_abs_path_w(wpath, out_path); // if handle failed, this just returns abosolute path
        }
        return win_path_err_to_os(wpath, err); // if only error is not file or path related, we return error
    }

    // if handle is valid
    cap = 512;      // arbitary number 
    buf = NULL;

    // repeat untill the the conditions are met
    while (1) {
        buf = (wchar_t*)malloc((size_t)cap * sizeof(wchar_t));

        // return when malloc fails
        if (buf == NULL) {
            CloseHandle(h);
            return OS_NOMEM;
        }

        // retrives the file and gives it to buf
        len = GetFinalPathNameByHandleW(h, buf, cap,
                                        FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
        
        if (len == 0) { // if its zero means, some error happened
            err = GetLastError();
            free(buf);
            CloseHandle(h);
            return win32_err_to_os(err);
        }

        // if len is smaller than cap than we already have our data in buffer
        // so, we break
        if (len < cap) break;

        free(buf); // free the buff as its too small for the data
        buf = NULL;
        cap = len;  // replace the original cap with actual length
    }
    CloseHandle(h);

    assert(buf != NULL); // to check if empty buffer is being fed

    /* Strip the Win32 extended prefix so callers see a normal drive-qualified
     * or UNC path. */
    if (len >= 8 && wcsncmp(buf, L"\\\\?\\UNC\\", 8) == 0) { //lengths of prefixes are 8 or 7
        
        memmove(buf + 2, buf + 8, (len - 8 + 1) * sizeof(wchar_t)); // buf+2 leaves room for leading \\ and buf+8 skips prefixes, finally final remaining count
        len -= 6; // removed 8 charater and added \\ as 2 char extra
    } 
    
    else if (len >= 7 && wcsncmp(buf, L"\\\\?\\", 4) == 0 &&
               buf[5] == L':' && buf[6] == L'\\' // validation check to ensure its not part of the offset
        ) {
        memmove(buf, buf + 4, (len - 4 + 1) * sizeof(wchar_t)); // beacause \\?\ 4 characters
        len -= 4;
    }

    assert(buf[len] == L'\0');
    *out_path = buf;
    return OS_OK;
}

/* Because sometimes paths are relative or messy, this Resolves path to an absolute, 
 * drive-qualified UTF-8 path and copies it to z_out.
 * Requires the full result plus NUL to fit in n_out bytes; 
 * otherwise returns OS_INVAL without truncating. */
static int win_vfs_full_pathname(const os_vfs* vfs, const char* path, int n_out, char* z_out) {
    wchar_t* wpath;
    wchar_t* wfull; /* here the result will be stored */
    char* utf8;
    int len, rc;
    (void)vfs;

    if (path == NULL || z_out == NULL || n_out <= 0) return OS_INVAL;

    wpath = utf8_to_wide(path, NULL);
    if (wpath == NULL) return win32_err_to_os(GetLastError()); /* checks if the conversion failed */

    /*this returns OS_* code */
    rc = win_canonical_path_w(wpath, &wfull);   // resolves wpath
    free(wpath);
    if (rc != OS_OK) return rc;

    utf8 = wide_to_utf8(wfull, &len);       // translate back to write in output buffer
    free(wfull);
    if (utf8 == NULL) return win32_err_to_os(GetLastError());

    if (len >= n_out) { // avoids overflow issues
        free(utf8);
        return OS_INVAL;
    }

    memcpy(z_out, utf8, (size_t)len + 1);
    free(utf8);
    return OS_OK;
}

/* Fills z_out with n_byte bytes from the system-preferred CSPRNG.
 * if n_byte == 0, NO operations and function will return; 
 * BCrypt NTSTATUS values are mapped to OS_*. */
static int win_vfs_randomness(const os_vfs* vfs, int n_byte, char* z_out) {
    NTSTATUS status;
    (void)vfs;
    if (n_byte < 0 || (n_byte > 0 && z_out == NULL)) return OS_INVAL;
    if (n_byte == 0) return OS_OK;

    status = BCryptGenRandom(NULL, (PUCHAR)z_out, (ULONG)n_byte,
                             BCRYPT_USE_SYSTEM_PREFERRED_RNG);
    if (!BCRYPT_SUCCESS(status)) {
        /* BCryptGenRandom returns NTSTATUS, not Win32 error. Map common codes. */
        switch (status) {
            case STATUS_INVALID_HANDLE:   /* This one probably won't be reached as we passed hAlgorithm param as null */
            case STATUS_INVALID_PARAMETER:   /* STATUS_INVALID_PARAMETER */
                return OS_INVAL;
            default:
                return OS_ERROR;
        }
    }
    return OS_OK;
}

/* Sleeps for at least microseconds,
 * rounded up to Win32's millisecond as Sleep() functions requirements
 * granularity.
 * Negative durations are rejected. */
static int win_vfs_sleep(const os_vfs* vfs, int microseconds) {
    // even though we don't use it, we want vfs pointer to be valid
    assert(vfs != NULL);
    (void)vfs;

    if (microseconds < 0) return OS_INVAL;
    if (microseconds > 0) {
        Sleep((DWORD)(((int64_t)microseconds + 999) / 1000));
    }
    return OS_OK;
}

/* Returns the current UTC time as Unix epoch milliseconds. 
*  out_ms : receives the time if successful
*/
static int win_vfs_current_time_ms(const os_vfs* vfs, int64_t* out_ms) {
    FILETIME ft;
    (void)vfs;

    //assert(out_ms != NULL);
    if (out_ms == NULL) {
        LOG("out_ms variable can't be NULL.\n");
        return OS_INVAL;
    }

    /* High-resolution variant of GetSystemTimeAsFileTime (Win8+). */
    GetSystemTimePreciseAsFileTime(&ft);
    assert(ft.dwLowDateTime != 0 || ft.dwHighDateTime != 0); /* check if clock produced a value */

    *out_ms = win_filetime_to_unix_ms(&ft);
    assert(*out_ms > 0);

    return OS_OK;
}

/* ---------------------------------------------------------------- vfs export */

/* Exported VFS descriptor; member order matches the os_vfs function-pointer
 * layout in os.h. */
static const os_vfs rgdb_os_win_vfs = {
    "win32",
    sizeof(win_file),
    1024,                    /* max_pathname: roomy for \\?\-prefixed paths */
    NULL,                    /* app_data */
    win_vfs_open,
    win_vfs_remove,
    win_vfs_rename,
    win_vfs_access,
    win_vfs_full_pathname,
    win_vfs_path_info,
    win_vfs_mkdir,
    win_vfs_rmdir,
    win_vfs_sync_dir,
    win_vfs_sync_parent_dir,
    win_vfs_randomness,
    win_vfs_sleep,
    win_vfs_current_time_ms
};

const os_vfs* os_win_vfs(void) {
    return &rgdb_os_win_vfs;
}
