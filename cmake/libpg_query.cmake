# ---------------------------------------------------------------------------
# libpg_query: PostgreSQL parser library fetched from upstream at a pinned
# revision and built with the same compiler/toolchain as the rest of rgdb.
# ---------------------------------------------------------------------------
include(FetchContent)

set(RGDB_PG_QUERY_TAG "18.1.0" CACHE STRING "Pinned libpg_query release tag")
set(RGDB_PG_QUERY_SOURCE_DIR "" CACHE PATH "Optional local libpg_query source tree")

if(RGDB_PG_QUERY_SOURCE_DIR)
  set(FETCHCONTENT_SOURCE_DIR_PG_QUERY "${RGDB_PG_QUERY_SOURCE_DIR}" CACHE PATH "" FORCE)
endif()

FetchContent_Declare(pg_query
  GIT_REPOSITORY https://github.com/pganalyze/libpg_query.git
  GIT_TAG "${RGDB_PG_QUERY_TAG}"
  GIT_SHALLOW TRUE
  GIT_PROGRESS TRUE
)

FetchContent_MakeAvailable(pg_query)

set(_pg_query_root "${pg_query_SOURCE_DIR}")
if(NOT EXISTS "${_pg_query_root}/src/pg_query.c")
  message(FATAL_ERROR "libpg_query source was not populated correctly: ${_pg_query_root}")
endif()

# clang-cl defines _MSC_VER but uses a conforming preprocessor, so PostgreSQL's
# legacy-MSVC VA_ARGS_NARGS() branch breaks. Use the standard branch there.
if(MSVC AND CMAKE_C_COMPILER_ID MATCHES "Clang")
  set(_rgdb_pg_c_h "${_pg_query_root}/src/postgres/include/c.h")
  file(READ "${_rgdb_pg_c_h}" _rgdb_pg_c_h_text)
  set(_rgdb_pg_c_h_patched "${_rgdb_pg_c_h_text}")
  string(REPLACE
    "#ifdef _MSC_VER\r\n#define EXPAND(args) args"
    "#if defined(_MSC_VER) && !defined(__clang__)\r\n#define EXPAND(args) args"
    _rgdb_pg_c_h_patched "${_rgdb_pg_c_h_patched}")
  string(REPLACE
    "#ifdef _MSC_VER\n#define EXPAND(args) args"
    "#if defined(_MSC_VER) && !defined(__clang__)\n#define EXPAND(args) args"
    _rgdb_pg_c_h_patched "${_rgdb_pg_c_h_patched}")
  if(NOT _rgdb_pg_c_h_patched STREQUAL _rgdb_pg_c_h_text)
    file(WRITE "${_rgdb_pg_c_h}" "${_rgdb_pg_c_h_patched}")
  endif()
endif()

# Upstream's Makefile.msvc globs these same source sets. It ships generated
# PostgreSQL parser sources/headers, so no configure/make step is required.
file(GLOB _pg_query_sources CONFIGURE_DEPENDS
  "${_pg_query_root}/src/*.c"
  "${_pg_query_root}/src/postgres/*.c"
)
list(APPEND _pg_query_sources
  "${_pg_query_root}/vendor/xxhash/xxhash.c"
  "${_pg_query_root}/vendor/upb/upb.c"
  "${_pg_query_root}/vendor/upb/third_party/utf8_range/utf8_range.c"
  "${_pg_query_root}/protobuf/pg_query.upb_minitable.c"
)

add_library(pg_query STATIC ${_pg_query_sources})
add_library(rgdb::pg_query ALIAS pg_query)

target_include_directories(pg_query
  PUBLIC
    "${_pg_query_root}"
  PRIVATE
    "${_pg_query_root}/vendor"
    "${_pg_query_root}/vendor/upb"
    "${_pg_query_root}/vendor/upb/third_party/utf8_range"
    "${_pg_query_root}/src/include"
    "${_pg_query_root}/src/postgres/include"
)

if(WIN32)
  target_include_directories(pg_query PRIVATE
    "${_pg_query_root}/src/postgres/include/port/win32"
    "${_pg_query_root}/src/postgres/include/port/win32_msvc"
  )
endif()

if(MSVC)
  target_compile_definitions(pg_query PRIVATE _CRT_SECURE_NO_WARNINGS)
  # Do not apply rgdb's /W4 /WX settings to upstream sources.
  target_compile_options(pg_query PRIVATE /W0)
  if(CMAKE_C_COMPILER_ID MATCHES "Clang")
    # PostgreSQL's generic-msvc.h passes uint32_t* to Interlocked* (long*);
    # MSVC accepts this silently, clang-cl rejects it as a pointer mismatch.
    target_compile_options(pg_query PRIVATE -Wno-incompatible-pointer-types)
  endif()
elseif(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(pg_query PRIVATE -fno-strict-aliasing -fwrapv)
endif()

set(RGDB_HAVE_PG_QUERY TRUE)
