/* To work with windows machine */
#ifndef RGDB_OS_WIN_H
#define RGDB_OS_WIN_H

#if !defined(_WIN32)
#error "os_win.h is for windows builds only"
#endif // !defined(_WIN32)

#include "os/os.h"

/* Returns the Windows VFS instance (name "win32").
 * Files opened through it are preallocated by the caller: allocate a buffer of
 * at least vfs->os_file_size bytes and pass it as out_file to vfs->open.
 * close() releases OS resources but never frees that buffer. */
const os_vfs* os_win_vfs(void);

/* Internal: initialise a freshly allocated file buffer (used by os_alloc_file). */
void os_win_init_file(os_file* file);

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif // !WIN32_LEAN_AND_MEAN




#endif // !OS_WIN_H

