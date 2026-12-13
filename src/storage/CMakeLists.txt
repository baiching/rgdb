add_library(storage STATIC page_allocator.c "pageCache.c" "clock_lru.c" "pageCache.c" "mwal.c")

# Sources include the headers qualified by module folder ("storage/..."), so
# the include root is src/include, not this directory.
target_include_directories(storage PUBLIC "${CMAKE_SOURCE_DIR}/src/include")
