add_library(storage STATIC "format.c" "clock_lru.c" "mwal.c" "wal.c" "pager.c" "bptree_disk.c")

# Sources include the headers qualified by module folder ("storage/..."), so
# the include root is src/include, not this directory.
target_include_directories(storage PUBLIC "${CMAKE_SOURCE_DIR}/src/include")

rgdb_apply_c11_warnings(storage)
