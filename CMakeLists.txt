cmake_minimum_required(VERSION 3.28)

set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
project(rgdb LANGUAGES C)

option(RGDB_BUILD_TESTS "Build the rgdb test executables" ON)
option(RGDB_ENABLE_SANITIZERS "Build with AddressSanitizer (and UBSan where supported)" ON)
option(RGDB_BUILD_TCL "Build the rgdb Tcl 9 bridge module" OFF)

include(CTest)

# Copies a dynamically linked AddressSanitizer runtime next to each executable
# so binaries also launch outside a Visual Studio / MSVC developer environment.
set(RGDB_ASAN_RUNTIME_DLL "")
function(rgdb_copy_asan_runtime target)
  if(RGDB_ASAN_RUNTIME_DLL)
    add_custom_command(TARGET ${target} POST_BUILD
      COMMAND ${CMAKE_COMMAND} -E copy_if_different
              "${RGDB_ASAN_RUNTIME_DLL}"
              "$<TARGET_FILE_DIR:${target}>")
  endif()
endfunction()

if(RGDB_ENABLE_SANITIZERS)
  if(CMAKE_C_COMPILER_ID STREQUAL "MSVC")
    if(CMAKE_SIZEOF_VOID_P EQUAL 8)
      add_compile_options(/fsanitize=address)
      string(REGEX REPLACE "/RTC[0-9]?" "" CMAKE_C_FLAGS_DEBUG "${CMAKE_C_FLAGS_DEBUG}")
      # MSVC's ASan runtime is an LLVM-compiler-rt DLL shipped beside cl.exe.
      get_filename_component(_rgdb_compiler_dir "${CMAKE_C_COMPILER}" DIRECTORY)
      set(RGDB_ASAN_RUNTIME_DLL
          "${_rgdb_compiler_dir}/clang_rt.asan_dynamic-x86_64.dll")
      if(NOT EXISTS "${RGDB_ASAN_RUNTIME_DLL}")
        message(WARNING
          "MSVC ASan runtime not found next to cl.exe: ${RGDB_ASAN_RUNTIME_DLL}")
        set(RGDB_ASAN_RUNTIME_DLL "")
      endif()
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
      set(RGDB_ASAN_RUNTIME_DLL
          "${RGDB_ASAN_LIB_DIR}/clang_rt.asan_dynamic-x86_64.dll")
      if(NOT EXISTS "${RGDB_ASAN_RUNTIME_DLL}")
        message(WARNING
          "clang-cl ASan runtime not found: ${RGDB_ASAN_RUNTIME_DLL}")
        set(RGDB_ASAN_RUNTIME_DLL "")
      endif()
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
# pg_query (libpg_query): fetched from upstream at a pinned tag and compiled
# with the project toolchain so both x64 and x86 builds get a matching library.
# ---------------------------------------------------------------------------
include(cmake/libpg_query.cmake)

add_subdirectory(src)

if(RGDB_BUILD_TCL)
  add_subdirectory(bindings/tcl)
endif()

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
    rgdb_copy_asan_runtime(${rgdb_test})
    set(rgdb_test_dir "${CMAKE_BINARY_DIR}/test-work/${rgdb_test}")
    file(MAKE_DIRECTORY "${rgdb_test_dir}")
    add_test(NAME ${rgdb_test}
             COMMAND $<TARGET_FILE:${rgdb_test}>
             WORKING_DIRECTORY "${rgdb_test_dir}")
  endforeach()
endif()
