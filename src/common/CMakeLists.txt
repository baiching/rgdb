add_library(common STATIC "logger.c" "tinycthread.c")

target_include_directories(common PUBLIC "${CMAKE_SOURCE_DIR}/src/include")

rgdb_apply_c11_warnings(common)
