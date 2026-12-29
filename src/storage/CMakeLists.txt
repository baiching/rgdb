add_library(storage STATIC "format.c" "clock_lru.c" "mwal.c" "wal.c" "pager.c" "bptree_disk.c")

# Sources include the headers qualified by module folder ("storage/..."), so
# the include root is src/include, not this directory.
target_include_directories(storage PUBLIC "${CMAKE_SOURCE_DIR}/src/include")

rgdb_apply_c11_warnings(storage)

# mwal.c compares max_file_size against (size_t)INT64_MAX; on 32-bit MSVC that
# cast truncates the constant (C4310), which /WX would promote to an error.
# Keep the check in source; silence this single diagnostic for 32-bit builds.
if(MSVC AND CMAKE_SIZEOF_VOID_P EQUAL 4)
  set_source_files_properties("mwal.c" PROPERTIES COMPILE_OPTIONS /wd4310)
endif()
