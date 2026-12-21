cmake_minimum_required(VERSION 3.28)

set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
project(rgdb LANGUAGES C)

option(RGDB_BUILD_TESTS "Build the rgdb test executables" ON)

include(CTest)

# ---------------------------------------------------------------------------
# Shared C11 / warning configuration. Applied to every compiled target (os,
# storage, rgdb, and tests) so the whole codebase is checked consistently.
# ---------------------------------------------------------------------------
function(rgdb_apply_c11_warnings target)
  set_target_properties(${target} PROPERTIES
    C_STANDARD 11
    C_STANDARD_REQUIRED ON
    C_EXTENSIONS OFF
  )
  if(MSVC)
    target_compile_options(${target} PRIVATE
      /W4
      /std:c11
      /experimental:c11atomics
    )
    target_compile_definitions(${target} PRIVATE _CRT_SECURE_NO_WARNINGS)
  elseif(CMAKE_C_COMPILER_ID MATCHES "Clang" AND CMAKE_C_SIMULATE_ID STREQUAL "MSVC")
    # Specific flags for clang-cl
    target_compile_options(${target} PRIVATE
      -ffreestanding
      -fno-ms-compatibility
      -std=c11
    )
  else()
    target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic)
  endif()
endfunction()

# ---------------------------------------------------------------------------
# pg_query (precompiled PostgreSQL parser). The checked-in library is a
# Windows .lib; on other platforms look for a native pg_query library and skip
# the rgdb executable if none is available so tests still build.
# ---------------------------------------------------------------------------
set(PG_QUERY_DIR "${CMAKE_CURRENT_SOURCE_DIR}/lib/parser")
set(PG_QUERY_INCLUDE_DIR "${PG_QUERY_DIR}")
set(PG_QUERY_LIBRARY "" CACHE FILEPATH "Path to the pg_query library")

if(NOT PG_QUERY_LIBRARY)
  if(MSVC)
    if(EXISTS "${PG_QUERY_DIR}/pg_query.lib")
      set(PG_QUERY_LIBRARY "${PG_QUERY_DIR}/pg_query.lib")
    endif()
  else()
    find_library(RGDB_PG_QUERY_FOUND_LIBRARY
      NAMES pg_query
      PATHS "${PG_QUERY_DIR}"
      NO_DEFAULT_PATH
    )
    if(RGDB_PG_QUERY_FOUND_LIBRARY)
      set(PG_QUERY_LIBRARY "${RGDB_PG_QUERY_FOUND_LIBRARY}")
    endif()
  endif()
endif()

if(PG_QUERY_LIBRARY AND EXISTS "${PG_QUERY_LIBRARY}")
  set(RGDB_HAVE_PG_QUERY TRUE)
else()
  set(RGDB_HAVE_PG_QUERY FALSE)
  message(STATUS "pg_query library not found; skipping the rgdb executable")
endif()

add_subdirectory(src)

# ---------------------------------------------------------------------------
# Tests. Each test gets its own working directory under the build tree,
# created at configure time, so CTest can run them in parallel without file
# name collisions.
# ---------------------------------------------------------------------------
if(RGDB_BUILD_TESTS AND BUILD_TESTING)
  add_executable(test_vfs test/os/test_vfs.c)
  target_link_libraries(test_vfs PRIVATE os rgdb_headers)

  add_executable(test_clock_lru test/storage/test_clock_lru.c)
  target_link_libraries(test_clock_lru PRIVATE storage os rgdb_headers)

  add_executable(test_pager_btree test/storage/test_pager_btree.c)
  target_link_libraries(test_pager_btree PRIVATE storage os rgdb_headers)

  add_executable(test_mwal test/storage/test_mwal.c)
  target_link_libraries(test_mwal PRIVATE storage os rgdb_headers)

  add_executable(test_format test/storage/test_format.c)
  target_link_libraries(test_format PRIVATE storage os rgdb_headers)

  set(RGDB_TESTS test_vfs test_clock_lru test_pager_btree test_mwal test_format)
  foreach(rgdb_test IN LISTS RGDB_TESTS)
    rgdb_apply_c11_warnings(${rgdb_test})
    set(rgdb_test_dir "${CMAKE_BINARY_DIR}/test-work/${rgdb_test}")
    file(MAKE_DIRECTORY "${rgdb_test_dir}")
    add_test(NAME ${rgdb_test}
             COMMAND $<TARGET_FILE:${rgdb_test}>
             WORKING_DIRECTORY "${rgdb_test_dir}")
  endforeach()
endif()
