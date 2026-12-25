cmake_minimum_required(VERSION 3.28)

set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
project(rgdb LANGUAGES C)

option(RGDB_BUILD_TESTS "Build the rgdb test executables" ON)
option(RGDB_ENABLE_SANITIZERS "Build with AddressSanitizer (and UBSan where supported)" ON)

include(CTest)

if(RGDB_ENABLE_SANITIZERS)
  if(CMAKE_C_COMPILER_ID STREQUAL "MSVC")
    if(CMAKE_SIZEOF_VOID_P EQUAL 8)
      add_compile_options(/fsanitize=address)
      string(REGEX REPLACE "/RTC[0-9]?" "" CMAKE_C_FLAGS_DEBUG "${CMAKE_C_FLAGS_DEBUG}")
    endif()
  elseif(CMAKE_C_COMPILER_ID MATCHES "Clang" AND CMAKE_C_SIMULATE_ID STREQUAL "MSVC")
    # clang-cl ASan rejects the debug CRT (/MDd) and /RTC; use the release CRT.
    if(CMAKE_SIZEOF_VOID_P EQUAL 8 AND CMAKE_SYSTEM_PROCESSOR MATCHES "AMD64|x86_64")
      set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreadedDLL")
      add_compile_options(-fsanitize=address)
      string(REGEX REPLACE "[-/]RTC[0-9]?" "" CMAKE_C_FLAGS_DEBUG "${CMAKE_C_FLAGS_DEBUG}")
      # CMake links clang-cl targets with lld-link directly, so add the ASan
      # runtime libraries that clang-cl would normally link automatically.
      execute_process(COMMAND "${CMAKE_C_COMPILER}" -print-resource-dir
                      OUTPUT_VARIABLE RGDB_CLANG_RESOURCE_DIR
                      OUTPUT_STRIP_TRAILING_WHITESPACE)
      set(RGDB_ASAN_LIB_DIR "${RGDB_CLANG_RESOURCE_DIR}/lib/windows")
      add_link_options(
        "${RGDB_ASAN_LIB_DIR}/clang_rt.asan_dynamic-x86_64.lib"
        "/include:__asan_seh_interceptor"
        "/wholearchive:${RGDB_ASAN_LIB_DIR}/clang_rt.asan_dynamic_runtime_thunk-x86_64.lib"
      )
    endif()
  else()
    add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer)
    add_link_options(-fsanitize=address,undefined)
  endif()
endif()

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
  if(CMAKE_C_COMPILER_ID STREQUAL "MSVC")
    target_compile_options(${target} PRIVATE
      /W4
      /WX
      /permissive-
      /std:c11
      /experimental:c11atomics
    )
    target_compile_definitions(${target} PRIVATE _CRT_SECURE_NO_WARNINGS)
  elseif(CMAKE_C_COMPILER_ID MATCHES "Clang" AND CMAKE_C_SIMULATE_ID STREQUAL "MSVC")
    # clang-cl accepts MSVC warning flags; GCC-style -Wall maps to clang's
    # everything warning set under the clang-cl driver.
    target_compile_options(${target} PRIVATE
      /W4
      /WX
    )
    target_compile_definitions(${target} PRIVATE _CRT_SECURE_NO_WARNINGS)
  else()
    target_compile_options(${target} PRIVATE
      -Wall -Wextra -Wpedantic -Werror -Wshadow -Wformat=2)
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
    if(RGDB_ASAN_LIB_DIR)
      add_custom_command(TARGET ${rgdb_test} POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${RGDB_ASAN_LIB_DIR}/clang_rt.asan_dynamic-x86_64.dll"
                "$<TARGET_FILE_DIR:${rgdb_test}>")
    endif()
    set(rgdb_test_dir "${CMAKE_BINARY_DIR}/test-work/${rgdb_test}")
    file(MAKE_DIRECTORY "${rgdb_test_dir}")
    add_test(NAME ${rgdb_test}
             COMMAND $<TARGET_FILE:${rgdb_test}>
             WORKING_DIRECTORY "${rgdb_test_dir}")
  endforeach()
endif()
