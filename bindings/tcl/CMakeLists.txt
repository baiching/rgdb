# ---------------------------------------------------------------------------
# rgdb_tcl: Tcl 9.0 native extension exposing the os.h low-level API.
# ---------------------------------------------------------------------------
set(RGDB_TCL_ROOT "" CACHE PATH "Root directory of a Tcl 9.0 installation")

find_program(RGDB_TCLSH NAMES tclsh tclsh90 tclsh9.0
  HINTS
    "${RGDB_TCL_ROOT}/bin"
    "$ENV{TCL_ROOT}/bin"
)

if(RGDB_TCLSH)
  get_filename_component(_rgdb_tcl_bin_dir "${RGDB_TCLSH}" DIRECTORY)
  get_filename_component(_rgdb_tcl_root_guess "${_rgdb_tcl_bin_dir}" DIRECTORY)
endif()

find_path(RGDB_TCL_INCLUDE_DIR
  NAMES tcl.h
  HINTS
    "${RGDB_TCL_ROOT}/include"
    "${_rgdb_tcl_root_guess}/include"
    "$ENV{TCL_ROOT}/include"
)

find_library(RGDB_TCL_LIBRARY
  NAMES tcl90 tcl9.0 tcl9 tcl
  HINTS
    "${RGDB_TCL_ROOT}/lib"
    "${_rgdb_tcl_root_guess}/lib"
    "$ENV{TCL_ROOT}/lib"
)

if(NOT RGDB_TCL_INCLUDE_DIR OR NOT RGDB_TCL_LIBRARY)
  message(FATAL_ERROR
    "rgdb_tcl requires Tcl 9.0 headers and library. "
    "Set -DRGDB_TCL_ROOT=<Tcl installation root> or TCL_ROOT.")
endif()

file(READ "${RGDB_TCL_INCLUDE_DIR}/tcl.h" _rgdb_tcl_header)
if(NOT _rgdb_tcl_header MATCHES "#[ \t]*define[ \t]+TCL_MAJOR_VERSION[ \t]+9")
  message(FATAL_ERROR "rgdb_tcl requires Tcl 9.x headers (found ${RGDB_TCL_INCLUDE_DIR})")
endif()

add_library(rgdb_tcl MODULE rgdb_tcl.c)
target_include_directories(rgdb_tcl PRIVATE "${RGDB_TCL_INCLUDE_DIR}")
target_link_libraries(rgdb_tcl PRIVATE os "${RGDB_TCL_LIBRARY}")

if(MSVC)
  target_compile_definitions(rgdb_tcl PRIVATE _CRT_SECURE_NO_WARNINGS)
endif()

set_target_properties(rgdb_tcl PROPERTIES
  PREFIX ""
  OUTPUT_NAME "rgdb_tcl"
  C_STANDARD 11
  C_STANDARD_REQUIRED ON
)

# Keep the Tcl loader source next to the built module so `source rgdb.tcl`
# works directly from the build output directory.
add_custom_command(TARGET rgdb_tcl POST_BUILD
  COMMAND ${CMAKE_COMMAND} -E copy_if_different
    "${CMAKE_CURRENT_SOURCE_DIR}/rgdb.tcl"
    "$<TARGET_FILE_DIR:rgdb_tcl>/rgdb.tcl"
)

# A sanitizer-enabled module cannot be loaded unless the ASan runtime DLL is
# resolvable. Copy it next to the module for x64 MSVC/clang-cl builds.
if(RGDB_ENABLE_SANITIZERS AND CMAKE_SIZEOF_VOID_P EQUAL 8)
  set(_rgdb_tcl_asan_dll "")
  if(MSVC)
    get_filename_component(_rgdb_tcl_cc_dir "${CMAKE_C_COMPILER}" DIRECTORY)
    set(_rgdb_tcl_asan_dll
      "${_rgdb_tcl_cc_dir}/clang_rt.asan_dynamic-x86_64.dll")
  elseif(CMAKE_C_COMPILER_ID MATCHES "Clang"
         AND CMAKE_C_SIMULATE_ID STREQUAL "MSVC"
         AND RGDB_ASAN_LIB_DIR)
    set(_rgdb_tcl_asan_dll
      "${RGDB_ASAN_LIB_DIR}/clang_rt.asan_dynamic-x86_64.dll")
  endif()
  if(_rgdb_tcl_asan_dll AND EXISTS "${_rgdb_tcl_asan_dll}")
    add_custom_command(TARGET rgdb_tcl POST_BUILD
      COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${_rgdb_tcl_asan_dll}"
        "$<TARGET_FILE_DIR:rgdb_tcl>"
    )
  endif()
endif()

message(STATUS "rgdb_tcl: Tcl include ${RGDB_TCL_INCLUDE_DIR}, library ${RGDB_TCL_LIBRARY}")
