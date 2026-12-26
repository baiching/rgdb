set(headers "${CMAKE_CURRENT_SOURCE_DIR}/include")

add_subdirectory(common)
add_subdirectory(storage)
add_subdirectory(os)
target_link_libraries(storage PUBLIC os)
target_link_libraries(os PUBLIC common)

# ---------------------------------------------------------------------------
# rgdb_headers : the target that publishes src/include to everyone else.
#
# An INTERFACE library is how an include directory is handed to others: link
# rgdb_headers and the headers resolve out of the source tree during a build,
# while the INSTALL_INTERFACE expression makes them resolve from
# ${INSTALL_INCLUDE_DIR} once the project is installed.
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
  "${headers}/common/logger.h"
  "${headers}/os/os.h"
  "${headers}/os/os_win.h"
  "${headers}/os/os_linux.h"
  "${headers}/os/os_mac.h"
  "${headers}/data_structures/safe_map.h"
  "${headers}/storage/mwal.h"
  "${headers}/storage/clock_lru.h"
  "${headers}/storage/wal.h"
  "${headers}/storage/pager.h"
  "${headers}/storage/bptree_disk.h"
  "${headers}/storage/format.h"
)

if(RGDB_HAVE_PG_QUERY)
  add_executable(rgdb "rgdb.c")
  target_link_libraries(rgdb PRIVATE storage os common rgdb_headers "${PG_QUERY_LIBRARY}")
  target_include_directories(rgdb PRIVATE "${PG_QUERY_INCLUDE_DIR}")
  rgdb_apply_c11_warnings(rgdb)

  target_sources(rgdb
    PUBLIC
    FILE_SET rgdb_conf
    TYPE HEADERS
    BASE_DIRS "${CMAKE_CURRENT_SOURCE_DIR}"

    FILES "${CMAKE_CURRENT_SOURCE_DIR}/rgdb_sysconf.h")
endif()

# The trailing slash installs the *contents* of src/include, so a header such
# as storage/pager.h lands at ${INSTALL_INCLUDE_DIR}/storage/pager.h.
install(
  DIRECTORY "${headers}/"
  DESTINATION "${INSTALL_INCLUDE_DIR}"
  FILES_MATCHING
  PATTERN "*.h")
