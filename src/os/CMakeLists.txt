# ---------------------------------------------------------------------------
# os : the platform VFS Backend.
#
# os_default.c is always built; it dispatches os_default_vfs() to the
# platform entry point selected by the preprocessor. The backend sources are
# per-platform: os_win.c on Windows, os_mac.c on Apple, os_linux.c on other
# Unix. os_posix.c is NOT listed anywhere - it is #included by os_linux.c /
# os_mac.c after they define their platform hooks.
# ---------------------------------------------------------------------------
add_library(os STATIC "os_default.c")

if(WIN32)
  target_sources(os PRIVATE "os_win.c")
elseif(APPLE)
  target_sources(os PRIVATE "os_mac.c")
else()
  target_sources(os PRIVATE "os_linux.c")
endif()

# Sources include the headers qualified by module folder ("os/..."), so the
# include root is src/include, not this directory.
target_include_directories(os PUBLIC "${CMAKE_SOURCE_DIR}/src/include")

rgdb_apply_c11_warnings(os)
