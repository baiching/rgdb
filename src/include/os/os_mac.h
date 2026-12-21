#ifndef RGDB_OS_MAC_H
#define RGDB_OS_MAC_H

#include "os/os.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Default macOS VFS. Name: "unix-mac". */
const os_vfs* os_mac_vfs(void);

/* Internal: initialise a freshly allocated file buffer (used by os_alloc_file). */
void os_posix_init_file(os_file* file);

#ifdef __cplusplus
}
#endif

#endif
