# DekiCompilerCache.cmake
#
# Compiles through ccache when there is one: the copy the editor ships next to
# itself (DEKI_EDITOR_DIR), or one on PATH. A source compiled before, in this
# build folder, in another one or in another project, then comes back from the
# cache instead of being compiled again: a clean build, a new project for the
# same board or a build after the Clean button mostly reads what it made last time.
#
# How it is told to look at a source:
# - base_dir: the project's own paths count as relative ones, so the same
#   package source in two projects is one entry. ccache hands the compiler
#   those paths in their relative form, so __FILE__ in a project source reads
#   "..\..\packages\deki-2d\Sprite.cpp" where it was the full path. The code
#   is the same (only those strings differ, checked on a Miyoo Mini build),
#   and the log shows the file name alone as before. ESP-IDF's builds do the
#   same (CCACHE_BASEDIR, see deki-esp32-integration).
# - hash_dir=false: the folder the compiler ran in does not count either.
# - depend_mode: the headers a source read come from the compile itself (-MD),
#   where ccache otherwise runs the preprocessor once more for every source it
#   has not seen yet. That second pass undoes what a precompiled header saves.
# - absolute_paths_in_stderr: messages keep the full paths the editor links to.
# - sloppiness=pch_defines,time_macros: without these ccache leaves every
#   source that uses a precompiled header alone. The first is safe, as the
#   header is made with the same options as its sources. The second would let
#   a kept file answer __DATE__ or __TIME__ with an old value, so it is left
#   out when the game or its packages use them (TIME_MACROS_USED).
#
# The settings go on ccache's command line, not in its environment or its
# configuration file, so a ccache the user set up for other work keeps its own.
# The cache folder and its size limit are ccache's default ones, which ESP-IDF's
# builds use too.
#
#   deki_compiler_cache(<project root> [TIME_MACROS_USED] [CODEGEN_ONLY])
#
# Sets, in the caller's scope:
#   CMAKE_C_COMPILER_LAUNCHER    ccache and its settings, unless CODEGEN_ONLY
#   CMAKE_CXX_COMPILER_LAUNCHER  the same
#   DEKI_COMPILER_CACHE          the reflection generator's launcher, or empty:
#                                the same without base_dir. With a base_dir
#                                ccache writes the headers a compile read into
#                                its depfile as relative paths, and the
#                                generator's own check reads that list at
#                                configure time, where they lead nowhere: every
#                                unit looked stale and was made again on every
#                                build. The generator has the project's paths
#                                compiled in, so it gains nothing from base_dir.
# CODEGEN_ONLY is for a build that compiles its own sources another way and
# wants the cache only for the reflection generator (DekiReflectionCodegen.cmake).
#
# A launcher the build was already given wins, and -DDEKI_NO_COMPILER_CACHE=ON
# turns this off (for bisecting a compiler problem, say).

function(deki_compiler_cache project_root)
  cmake_parse_arguments(ARG "TIME_MACROS_USED;CODEGEN_ONLY" "" "" ${ARGN})
  set(DEKI_COMPILER_CACHE "" PARENT_SCOPE)
  if(DEKI_NO_COMPILER_CACHE)
    return()
  endif()
  # MSVC's sources stay as they are: its debug information and its header
  # list (/showIncludes) are not what depend mode is made for. The reflection
  # generator is GCC on every host, so it keeps the cache.
  if(MSVC)
    set(ARG_CODEGEN_ONLY TRUE)
  endif()
  if(NOT ARG_CODEGEN_ONLY AND (CMAKE_C_COMPILER_LAUNCHER OR CMAKE_CXX_COMPILER_LAUNCHER))
    return()
  endif()

  # A path kept from an earlier configure goes stale when the editor moves.
  if(DEKI_CCACHE_EXE AND NOT EXISTS "${DEKI_CCACHE_EXE}")
    unset(DEKI_CCACHE_EXE CACHE)
  endif()
  set(_hints "")
  if(DEKI_EDITOR_DIR)
    list(APPEND _hints "${DEKI_EDITOR_DIR}")
  endif()
  find_program(DEKI_CCACHE_EXE NAMES ccache HINTS ${_hints})
  if(NOT DEKI_CCACHE_EXE)
    return()
  endif()

  set(_sloppiness "pch_defines")
  if(NOT ARG_TIME_MACROS_USED)
    string(APPEND _sloppiness ",time_macros")
  endif()
  set(_settings
      "hash_dir=false"
      "depend_mode=true"
      "absolute_paths_in_stderr=true"
      "sloppiness=${_sloppiness}")

  # An empty base_dir, as a base directory from the environment
  # (CCACHE_BASEDIR, which an ESP-IDF build sets) would apply otherwise.
  set(DEKI_COMPILER_CACHE "${DEKI_CCACHE_EXE}" "base_dir=" ${_settings} PARENT_SCOPE)
  if(NOT ARG_CODEGEN_ONLY)
    set(_launcher "${DEKI_CCACHE_EXE}" "base_dir=${project_root}" ${_settings})
    set(CMAKE_C_COMPILER_LAUNCHER "${_launcher}" PARENT_SCOPE)
    set(CMAKE_CXX_COMPILER_LAUNCHER "${_launcher}" PARENT_SCOPE)
    # Clang (the web's emcc too) writes the times of the files it read into a
    # precompiled header. A clean build makes those files anew, so the header
    # came out different every time, and every source that uses it missed the
    # cache: 407 of 476 in a web build. Without the times the header is the
    # same for the same sources. Only what the header records changes, not
    # the code. A directory option, so the libraries added below get it too.
    if(CMAKE_CXX_COMPILER_ID MATCHES "Clang" OR CMAKE_C_COMPILER_ID MATCHES "Clang")
      add_compile_options(
        "$<$<COMPILE_LANG_AND_ID:CXX,Clang,AppleClang>:SHELL:-Xclang -fno-pch-timestamp>"
        "$<$<COMPILE_LANG_AND_ID:C,Clang,AppleClang>:SHELL:-Xclang -fno-pch-timestamp>")
    endif()
  endif()
  message(STATUS "Compiler cache: ${DEKI_CCACHE_EXE}")
endfunction()
