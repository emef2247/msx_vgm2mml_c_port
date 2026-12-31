# msx_vgm2mml - C port of msx_vgm2mml.
#
# This CMakeLists.txt is the single build definition for the C port;
# the source list below is the same set the equivalence tests in
# tests/ validate against the Python implementation.
#
# The supported entry points are the presets in CMakePresets.json
# (linux / windows-cross / windows) or the setup scripts (setup.sh,
# setup.ps1). Manual configure/build commands are in README.md.

cmake_minimum_required(VERSION 3.21)
project(msx_vgm2mml C)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "" FORCE)
endif()

add_executable(msx_vgm2mml
    src/main.c
    src/vgm.c
    src/gzload.c
    src/opll.c
    src/pass.c
    src/segment.c
    src/native.c
    src/nativefm.c
    src/nativepcm.c
    src/nativewave.c
    src/sha256.c
    src/psgscc.c
    src/mml.c
    src/util.c
    src/perf.c
    src/loopplan.c
    src/bank.c
    src/mmltext.c
    src/oseg.c
    src/oplltarget.c
    src/timing.c
    src/ties.c
    src/macros.c
    src/merge.c
    src/target.c
    src/jsondom.c
    src/variant_tables.c
    src/variant_core.c
    src/fm_init.c
    src/variant_fm.c
    src/variant_opl.c
    src/variant_opl3.c
    src/variant_4op.c
    src/variant_wave.c
    src/variant_misc.c
    src/variant_export.c
    src/jsonw.c
    src/csvw.c
    src/pyfmt.c
    src/melpat.c
    src/pdump.c
    src/force.c
    src/dbg.c
    src/legacy.c
    src/natdiag.c
    src/nattrace.c
    src/natopm.c
    src/loopstruct.c
    src/natjson.c
    src/natopna.c
    src/natopn.c
    src/natopn2.c
    src/natdcsg.c
    src/natmsm6258.c
    src/perfdump.c
    src/accplan.c
    src/plan.c
    src/scoreguide.c
    src/planbuild.c
    src/bperf.c
    src/scorenorm.c
    src/blueprint.c
    src/relmac.c
    src/dvgm.c
    src/huctrace.c
    src/hucproj.c
    src/nesatrace.c
    src/nesaproj.c
)

set_target_properties(msx_vgm2mml PROPERTIES
  C_STANDARD 99
  C_EXTENSIONS ON
  C_STANDARD_REQUIRED ON
)

if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(msx_vgm2mml PRIVATE -Wall -Wextra)
endif()

if(WIN32)
  # Windows compatibility shims (mkdir/realpath/qsort_r/lstat);
  # a no-op on POSIX, force-included only for Windows builds.
  if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(msx_vgm2mml PRIVATE
      "SHELL:-include ${CMAKE_CURRENT_SOURCE_DIR}/src/wincompat.h")
  endif()
  # merge.c uses iconv (CP932 conversion). The official Windows
  # binary must link win-iconv (public domain), never GNU libiconv:
  # locate the static archive and verify its identity before
  # linking. win-iconv's archive contains a single object,
  # win_iconv.o, and its iconv.h defines WINICONV_CONST; GNU
  # libiconv has neither marker. Preferring .a keeps find_library
  # from picking the DLL import library, which would make the
  # .exe depend on iconv.dll at runtime. Configure fails when
  # win-iconv cannot be identified, so an unintended GNU libiconv
  # link cannot slip into a distribution build.
  option(MSX_ALLOW_GNU_LIBICONV
    "Allow a non-win-iconv iconv on Windows (local use only; the result is NOT the official distribution build)"
    OFF)
  set(_msx_old_suffixes ${CMAKE_FIND_LIBRARY_SUFFIXES})
  set(CMAKE_FIND_LIBRARY_SUFFIXES .a)
  find_library(MSX_ICONV_LIBRARY NAMES iconv libiconv)
  find_path(MSX_ICONV_INCLUDE_DIR NAMES iconv.h)
  set(CMAKE_FIND_LIBRARY_SUFFIXES ${_msx_old_suffixes})
  if(NOT MSX_ICONV_LIBRARY)
    message(FATAL_ERROR
      "msx_vgm2mml: no static iconv archive found for the Windows "
      "build. Install win-iconv (Ubuntu: win-iconv-mingw-w64-dev) "
      "and re-run CMake.")
  endif()
  set(_msx_iconv_is_winiconv OFF)
  if(MSX_ICONV_INCLUDE_DIR)
    file(READ "${MSX_ICONV_INCLUDE_DIR}/iconv.h" _msx_iconv_h)
    if(_msx_iconv_h MATCHES "WINICONV_CONST")
      set(_msx_iconv_is_winiconv ON)
    endif()
  endif()
  if(_msx_iconv_is_winiconv AND CMAKE_AR)
    execute_process(
      COMMAND ${CMAKE_AR} t "${MSX_ICONV_LIBRARY}"
      OUTPUT_VARIABLE _msx_iconv_members
      ERROR_QUIET OUTPUT_STRIP_TRAILING_WHITESPACE)
    if(NOT _msx_iconv_members MATCHES "win_iconv\\.o")
      set(_msx_iconv_is_winiconv OFF)
    endif()
  endif()
  if(_msx_iconv_is_winiconv)
    message(STATUS
      "msx_vgm2mml: Windows iconv = win-iconv: ${MSX_ICONV_LIBRARY}")
    set(MSX_ICONV_KIND "win-iconv" CACHE INTERNAL "")
  elseif(MSX_ALLOW_GNU_LIBICONV)
    message(WARNING
      "msx_vgm2mml: iconv at ${MSX_ICONV_LIBRARY} is NOT win-iconv. "
      "MSX_ALLOW_GNU_LIBICONV=ON, so it will be linked anyway; the "
      "resulting binary is a local-use build, not the official "
      "distribution build (see THIRD_PARTY_NOTICES.md).")
    set(MSX_ICONV_KIND "non-win-iconv (allowed by MSX_ALLOW_GNU_LIBICONV)"
      CACHE INTERNAL "")
  else()
    message(FATAL_ERROR
      "msx_vgm2mml: iconv at ${MSX_ICONV_LIBRARY} is not win-iconv "
      "(its iconv.h lacks WINICONV_CONST or the archive lacks "
      "win_iconv.o). The official Windows build links win-iconv "
      "only; install win-iconv (Ubuntu: win-iconv-mingw-w64-dev) "
      "and re-run CMake. For a local-use build with another iconv, "
      "pass -DMSX_ALLOW_GNU_LIBICONV=ON.")
  endif()
  set(MSX_ICONV_ARCHIVE_PATH "${MSX_ICONV_LIBRARY}" CACHE INTERNAL
    "Resolved iconv archive for the Windows build")
  target_link_libraries(msx_vgm2mml PRIVATE ${MSX_ICONV_LIBRARY})
  # Release binaries are statically linked so the .exe needs no DLLs.
  if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
    target_link_options(msx_vgm2mml PRIVATE -static)
  endif()
else()
  target_link_libraries(msx_vgm2mml PRIVATE m)
endif()
