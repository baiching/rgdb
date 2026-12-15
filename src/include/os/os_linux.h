#ifndef RGDB_OS_LINUX_H
#define RGDB_OS_LINUX_H

#include "os/os.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Default Linux VFS. Name: "unix-linux". */
const os_vfs* os_linux_vfs(void);

#ifdef __cplusplus
}
#endif

#endif
