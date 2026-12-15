
set(headers "${CMAKE_CURRENT_SOURCE_DIR}/include")

add_subdirectory(storage)

# ---------------------------------------------------------------------------
# os : the platform VFS backend.
#
# os_default.c is always built; it dispatches os_default_vfs() to the
# platform entry point selected by the preprocessor. The backend sources are
# per-platform: os_win.c on Windows, os_mac.c on Apple, os_linux.c on other
# Unix. os_posix.c is NOT listed anywhere - it is #included by os_linux.c /
# os_mac.c after they define their platform hooks.
# ---------------------------------------------------------------------------
add_library(os STATIC "os/os_default.c")

if(WIN32)
  target_sources(os PRIVATE "os/os_win.c")
elseif(APPLE)
  target_sources(os PRIVATE "os/os_mac.c")
else()
  target_sources(os PRIVATE "os/os_linux.c")
endif()

target_include_directories(os PUBLIC "$<BUILD_INTERFACE:${headers}>" "$<INSTALL_INTERFACE:${INSTALL_INCLUDE_DIR}>")

add_executable(rgdb "rgdb.c" "common/logger.c" "common/tinycthread.c")

target_link_libraries(rgdb PRIVATE storage os)

target_sources(rgdb
  PUBLIC
  FILE_SET rgdb_conf
  TYPE HEADERS
  BASE_DIRS "${CMAKE_CURRENT_SOURCE_DIR}"

  FILES "${CMAKE_CURRENT_SOURCE_DIR}/rgdb_sysconf.h")


# pg_query.h sits in lib/parser; PG_QUERY_INCLUDE_DIR comes from the top-level
# CMakeLists.txt.
target_include_directories(rgdb PRIVATE "${PG_QUERY_INCLUDE_DIR}")

# ---------------------------------------------------------------------------
# rgdb_headers : the target that publishes src/include to everyone else.
#
# An INTERFACE library is how an include directory is handed to others: link
# rgdb_headers (as rgdb does below) and the headers resolve out of the source
# tree during a build, while the INSTALL_INTERFACE expression makes them
# resolve from ${INSTALL_INCLUDE_DIR} once the project is installed.
# ---------------------------------------------------------------------------
add_library(rgdb_headers INTERFACE)

target_include_directories(rgdb_headers INTERFACE
  "$<BUILD_INTERFACE:${headers}>"
  "$<INSTALL_INTERFACE:${INSTALL_INCLUDE_DIR}>"
)

# Naming the headers keeps them visible to IDEs and ties them to the target.
target_sources(rgdb_headers INTERFACE
  "${headers}/common/windows.h"
  "${headers}/common/c89atomic.h"
  "${headers}/common/c89thread.h"
  "${headers}/common/tinycthread.h"
  "${headers}/os/os.h"
  "${headers}/os/os_win.h"
  "${headers}/os/os_linux.h"
  "${headers}/os/os_mac.h"
  "${headers}/data_structures/safe_map.h"
  "${headers}/storage/page_allocator.h"
  "${headers}/storage/mwal.h"
  "${headers}/storage/clock_lru.h"
  "${headers}/storage/pageCache.h"
  "${headers}/storage/pageCacheHelper.h"
  "${headers}/storage/bplustree/bplustree.h"
)

target_link_libraries(rgdb PRIVATE rgdb_headers)

# The trailing slash installs the *contents* of src/include, so a consumer's
# "storage/page_allocator.h" lands at
# ${INSTALL_INCLUDE_DIR}/storage/page_allocator.h.
install(
  DIRECTORY "${headers}/"
  DESTINATION "${INSTALL_INCLUDE_DIR}"
  FILES_MATCHING
  PATTERN "*.h")
