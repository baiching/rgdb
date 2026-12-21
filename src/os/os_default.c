/* Platform dispatch + small conveniences on top of the generic os.h contract.
 * Consumers only include "os/os.h" and call os_default_vfs(). */
#include "os/os.h"

#include <stdlib.h>   /* malloc, free */

#if defined(_WIN32)
#  include "os/os_win.h"
#elif defined(__APPLE__)
#  include "os/os_mac.h"
#elif defined(__unix__) || defined(__linux__)
#  include "os/os_linux.h"
#else
#  error "os_default.c: unsupported platform"
#endif

const os_vfs* os_default_vfs(void) {
#if defined(_WIN32)
    return os_win_vfs();
#elif defined(__APPLE__)
    return os_mac_vfs();
#else
    return os_linux_vfs();
#endif
}

os_file* os_alloc_file(const os_vfs* vfs) {
    os_file* file;
    if (vfs == NULL || vfs->os_file_size == 0) return NULL;
    file = (os_file*)calloc(1, (size_t)vfs->os_file_size);
    if (file == NULL) return NULL;
#if defined(_WIN32)
    os_win_init_file(file);
#elif defined(__APPLE__)
    os_posix_init_file(file);
#else
    os_posix_init_file(file);
#endif
    return file;
}

void os_free_file(os_file* file) {
    free(file);
}
