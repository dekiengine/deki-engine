# DekiReflectionCodegen.cmake
#
# Build-time codegen step using the C++26 static-reflection generator
# (reflection_codegen.cpp). It compiles the generator with a reflection-capable
# GCC (16, with -freflection) and runs it to emit, per package, one <Component>.gen.h stub per
# reflected type plus ONE merged <Prefix>Reflection<shard>.gen.cpp holding every
# definition. The generator is invoked via COMMAND (a plain g++ call), so this
# works regardless of the project's own compiler (MSVC, xtensa-gcc, etc.).
#
# WHY ONE MERGED .gen.cpp
# Package source lists come from file(GLOB CONFIGURE_DEPENDS), which is evaluated at
# CONFIGURE time. A per-type .gen.cpp is therefore a brand new path that only joins
# the build at the next configure: adding a reflected type cost two builds, one to
# generate and one to compile. A file that always exists under the same name changes
# only in content, which the ordinary dependency scan already handles. Nothing is
# lost: package DLLs are unity-built, so these were already being concatenated.
#
# The same rule cuts the other way for CLEANUP: orphans (from the old scheme, or from
# a deleted/renamed type) are emptied in place by the generator rather than deleted,
# because a consumer may already have globbed a file into a target earlier in the same
# configure. Removing it then fails the configure with "Cannot find source file".
#
# WORK UNITS
# A generator TU costs a fixed ~2s (parsing the generator plus the reflection headers)
# before it emits anything, so one TU per package makes 20 small packages pay that floor
# 20 times. This file packs packages into "work units" of about UNIT_TARGET_HEADERS
# reflected headers each, paying the floor once per unit instead.
#
# Splitting a big package the other way (into parallel shards) is supported but off by
# default - see the note on SHARD_MIN_HEADERS in the planner below for the measurements.
#
# Usage:
#   include(DekiReflectionCodegen.cmake)
#   deki_reflection_codegen(
#     UNIT_PREFIX      <name used for scratch dirs + target names>
#     PACKAGE_DIRS      <dir1> <dir2> ...      # four parallel lists, one entry per package
#     PACKAGE_TAGS      <tag1> <tag2> ...      # substring identifying the package, e.g. "deki-2d"
#     PACKAGE_PREFIXES  <Pfx1> <Pfx2> ...      # {Prefix}Registration.gen.cpp
#     PACKAGE_OUTDIRS   <out1> <out2> ...      # where that package's .gen.* go
#     GENERATOR_SRC    <path to reflection_codegen.cpp>
#     GXX              <path to g++ 16 with -freflection>
#     INCLUDE_DIRS     <list of -I roots>
#     DEFINES          <list of compile defines, same as the engine build>
#     [UNIT_TARGET_HEADERS <n>]               # unit sizing knob, default 12
#     [SHARD_MIN_HEADERS <n>]                 # split packages over n headers; 0 (default) = never
#     [CORE_BUILD|PLUGIN]
#   )
#
# For each package tag the function sets, in the caller's scope:
#   DEKI_RC_TARGETS_<c_identifier(tag)> - the codegen targets that package must
#   depend on (more than one when the package is sharded).

# Hands a build-time command its flags in a way that survives a folder named in
# any language.
#
# On Windows, Ninja runs a command too long for one command line from a .bat
# file. CMake writes that file in UTF-8 and cmd.exe reads it in the console's
# code page, so a path with letters outside it (a project under a folder named
# in Greek on a Western Windows) arrives broken: "The system cannot find the
# path specified". The include list makes these commands that long.
#
# So when the flags are long and hold such letters, they go in a response file
# (one quoted flag per line, as GCC reads `@file`) and <out_args> is "@<file>".
# Otherwise <out_args> is the flags themselves and nothing changes. <out_dep>
# is the response file, to depend on, or empty.
function(_deki_refl_command_args out_args out_dep rsp_file)
  set(_args ${ARGN})
  string(JOIN " " _joined ${_args})
  string(LENGTH "${_joined}" _length)
  set(_outside_ascii FALSE)
  if("${_joined}${CMAKE_BINARY_DIR}" MATCHES "[^\t -~]")
    set(_outside_ascii TRUE)
  endif()
  if(NOT (CMAKE_HOST_WIN32 AND _outside_ascii AND _length GREATER 4000))
    set(${out_args} ${_args} PARENT_SCOPE)
    set(${out_dep} "" PARENT_SCOPE)
    return()
  endif()

  set(_text "")
  foreach(_arg IN LISTS _args)
    string(REPLACE "\\" "\\\\" _arg "${_arg}")
    string(REPLACE "\"" "\\\"" _arg "${_arg}")
    string(APPEND _text "\"${_arg}\"\n")
  endforeach()
  # Written only when it changed, so its date tells a rebuild is due.
  set(_old "")
  if(EXISTS "${rsp_file}")
    file(READ "${rsp_file}" _old)
  endif()
  if(NOT _old STREQUAL _text)
    file(WRITE "${rsp_file}" "${_text}")
  endif()
  set(${out_args} "@${rsp_file}" PARENT_SCOPE)
  set(${out_dep} "${rsp_file}" PARENT_SCOPE)
endfunction()

# Writes the file DekiReflectionCodegenStep.cmake runs for one build step (what
# it has to set is described there). Each COMMAND runs when the one before it
# succeeded. The file is only touched when it changed, and the step depends on
# it, so other flags or another compiler run the step again.
function(_deki_refl_write_step step_file)
  # PARSE_ARGV keeps an argument with a semicolon in it (a PATH) in one piece.
  cmake_parse_arguments(PARSE_ARGV 1 STEP "" "NAME;OUTPUT;READ;DEPFILE" "INPUTS;COMMANDS")
  set(_text "# AUTO-GENERATED by DekiReflectionCodegen.cmake - DO NOT EDIT\n")
  foreach(_v NAME OUTPUT READ DEPFILE)
    string(APPEND _text "set(DEKI_STEP_${_v} [==[${STEP_${_v}}]==])\n")
  endforeach()
  string(APPEND _text "set(DEKI_STEP_INPUTS")
  foreach(_input IN LISTS STEP_INPUTS)
    string(APPEND _text "\n  [==[${_input}]==]")
  endforeach()
  string(APPEND _text ")\nfunction(deki_step_run out)\n  set(_rc 0)\n")
  # "THEN" stands between the commands.
  set(_open FALSE)
  foreach(_arg IN LISTS STEP_COMMANDS)
    if(_arg STREQUAL "THEN")
      string(APPEND _text "\n      RESULT_VARIABLE _rc)\n  endif()\n")
      set(_open FALSE)
      continue()
    endif()
    if(NOT _open)
      string(APPEND _text "  if(_rc EQUAL 0)\n    execute_process(COMMAND")
      set(_open TRUE)
    endif()
    string(APPEND _text "\n      [==[${_arg}]==]")
  endforeach()
  string(APPEND _text "\n      RESULT_VARIABLE _rc)\n  endif()\n  set(\${out} \"\${_rc}\" PARENT_SCOPE)\nendfunction()\n")
  set(_old "")
  if(EXISTS "${step_file}")
    file(READ "${step_file}" _old)
  endif()
  if(NOT _old STREQUAL _text)
    file(WRITE "${step_file}" "${_text}")
  endif()
endfunction()

# Leaves the marker that says this configure has just made what the step makes.
function(_deki_refl_mark_done step_file)
  file(MD5 "${step_file}" _hash)
  file(WRITE "${step_file}.done" "${_hash}")
endfunction()

# A property: this file may be included in one scope and used from another.
set_property(GLOBAL PROPERTY _DEKI_REFL_STEP_SCRIPT "${CMAKE_CURRENT_LIST_DIR}/DekiReflectionCodegenStep.cmake")

function(deki_reflection_codegen)
  cmake_parse_arguments(ARG "CORE_BUILD;PLUGIN" "UNIT_PREFIX;GENERATOR_SRC;GXX;UNIT_TARGET_HEADERS;SHARD_MIN_HEADERS"
                            "PACKAGE_DIRS;PACKAGE_TAGS;PACKAGE_PREFIXES;PACKAGE_OUTDIRS;INCLUDE_DIRS;DEFINES;EXCLUDE_REGEX" ${ARGN})
  # CORE_BUILD and PLUGIN both glob recursively + use source-relative includes; CORE_BUILD
  # also emits CoreRegistration + aggregation, PLUGIN emits components only (no registration).
  if(ARG_CORE_BUILD OR ARG_PLUGIN)
    set(_recursive TRUE)
  else()
    set(_recursive FALSE)
  endif()
  if(NOT ARG_UNIT_TARGET_HEADERS)
    set(ARG_UNIT_TARGET_HEADERS 12)
  endif()

  get_property(_step_script GLOBAL PROPERTY _DEKI_REFL_STEP_SCRIPT)

  list(LENGTH ARG_PACKAGE_DIRS _npkgs)
  if(_npkgs EQUAL 0)
    message(FATAL_ERROR "deki_reflection_codegen: no PACKAGE_DIRS given")
  endif()
  foreach(_l PACKAGE_TAGS PACKAGE_PREFIXES PACKAGE_OUTDIRS)
    list(LENGTH ARG_${_l} _n)
    if(NOT _n EQUAL _npkgs)
      message(FATAL_ERROR "deki_reflection_codegen: ${_l} has ${_n} entries, expected ${_npkgs}")
    endif()
  endforeach()
  math(EXPR _lastmod "${_npkgs} - 1")

  # ---------------------------------------------------------------------------
  # 1. Per-package inputs: the reflected headers and the explicit adapter functions.
  # ---------------------------------------------------------------------------
  foreach(_i RANGE ${_lastmod})
    list(GET ARG_PACKAGE_DIRS  ${_i} _dir)
    list(GET ARG_PACKAGE_TAGS  ${_i} _tag)

    # Package dirs glob top-level (subdirs hold editor-only extension headers that need
    # the editor DLL); the engine-core and plugin builds glob recursively.
    if(_recursive)
      file(GLOB_RECURSE _hdrs CONFIGURE_DEPENDS "${_dir}/*.h")
      list(FILTER _hdrs EXCLUDE REGEX "/generated/")
      # Keep only headers that can declare a reflected type: a component names
      # Component or Behaviour, the other kinds carry a marker. This spares the
      # generator TU non-compiling internals (the engine's ESP32 platform headers
      # need ESP-IDF). A PROJECT header may instead derive from a component of the
      # project's own (`class Slime : public EnemyBase`) and never spell either
      # word, so in plugin mode any derived class qualifies; project headers must
      # compile on the desktop anyway. DEKI_NODE headers must be listed directly:
      # node structs live in their own headers with no component, so relying on
      # a transitive include from some component header is fragile (removing
      # that include silently drops every node from codegen).
      set(_keep "")
      foreach(_h ${_hdrs})
        file(READ "${_h}" _ht)
        set(_reflected FALSE)
        if(_ht MATCHES "Component" OR _ht MATCHES "Behaviour" OR _ht MATCHES "DEKI_SERIALIZABLE" OR _ht MATCHES "DEKI_NODE\\(")
          set(_reflected TRUE)
        elseif(ARG_PLUGIN AND _ht MATCHES ": *public ")
          set(_reflected TRUE)
        endif()
        if(_reflected)
          list(APPEND _keep "${_h}")
        endif()
      endforeach()
      set(_hdrs ${_keep})
    else()
      file(GLOB _hdrs CONFIGURE_DEPENDS "${_dir}/*.h")
    endif()
    # EXCLUDE_REGEX: files a stripped build must not reflect, because their
    # components are not compiled and a table naming them would not link. The
    # same list filters the adapter scan below: an adapter registration
    # function lives in the component's own .cpp, and that .cpp is out too.
    # Each regex names its package directory, so one list serves every package.
    foreach(_x ${ARG_EXCLUDE_REGEX})
      list(FILTER _hdrs EXCLUDE REGEX "${_x}")
    endforeach()
    list(SORT _hdrs)
    set(_PKG_HDRS_${_i} "${_hdrs}")
    list(LENGTH _hdrs _nh)
    set(_PKG_NHDR_${_i} ${_nh})

    # Scan .cpp files for explicit adapter registration functions, the one thing
    # reflection can't see (they're free functions defined in .cpp, not headers).
    # Convention: void {Prefix}_Register{Name}Adapters().
    list(GET ARG_PACKAGE_PREFIXES ${_i} _pfx)
    file(GLOB _cpps CONFIGURE_DEPENDS "${_dir}/*.cpp")
    foreach(_x ${ARG_EXCLUDE_REGEX})
      list(FILTER _cpps EXCLUDE REGEX "${_x}")
    endforeach()
    list(SORT _cpps)
    set(_adapters "")
    foreach(_c ${_cpps})
      file(READ "${_c}" _ctext)
      string(REGEX MATCHALL "void[ \t\r\n]+${_pfx}_Register[A-Za-z0-9_]+Adapters[ \t\r\n]*\\(" _defs "${_ctext}")
      foreach(_d ${_defs})
        string(REGEX MATCH "${_pfx}_Register[A-Za-z0-9_]+Adapters" _fn "${_d}")
        if(NOT _fn IN_LIST _adapters)
          list(APPEND _adapters "${_fn}")
        endif()
      endforeach()
    endforeach()
    set(_PKG_ADAPTERS_${_i} "${_adapters}")
  endforeach()

  # ---------------------------------------------------------------------------
  # 2. Plan the work units. Each entry is "<comma-separated package indices>:<shard>:<shards>".
  #    Packages are packed together in declaration order until a unit is full; a package
  #    over SHARD_MIN_HEADERS is instead split into shards of its own.
  #
  #    Sharding is OFF by default, and that is a measured choice, not caution. Splitting a
  #    package parallelises its per-component emit (~2/3 of its cost) but makes every shard
  #    re-pay the ~2s fixed floor AND re-parse the package's whole header set. That only wins
  #    when there are spare cores. During a real rebuild there are none: a dozen generators
  #    are already competing with each other, so on this 8-core box splitting the plugin
  #    into 2 shards measured 24.6s + 17.7s against 13.9s unsplit. Turn it on only for a
  #    machine with many more cores than work units.
  # ---------------------------------------------------------------------------
  if(NOT ARG_SHARD_MIN_HEADERS)
    set(ARG_SHARD_MIN_HEADERS 0)
  endif()
  set(_units "")
  set(_stale_units "")
  set(_pack_pkgs "")
  set(_pack_count 0)
  foreach(_i RANGE ${_lastmod})
    set(_n ${_PKG_NHDR_${_i}})
    if(ARG_SHARD_MIN_HEADERS GREATER 0 AND _n GREATER ARG_SHARD_MIN_HEADERS)
      # flush whatever is packed so far, so shards stay a package's own units
      list(LENGTH _pack_pkgs _pack_len)
      if(_pack_len GREATER 0)
        string(REPLACE ";" "," _packed "${_pack_pkgs}")
        list(APPEND _units "${_packed}:0:1")
        set(_pack_pkgs "")
        set(_pack_count 0)
      endif()
      math(EXPR _shards "(${_n} + ${ARG_UNIT_TARGET_HEADERS} - 1) / ${ARG_UNIT_TARGET_HEADERS}")
      math(EXPR _lastshard "${_shards} - 1")
      foreach(_k RANGE ${_lastshard})
        list(APPEND _units "${_i}:${_k}:${_shards}")
      endforeach()
    else()
      # NOTE: test the LENGTH, never the list itself. A pack holding only package index 0
      # is the string "0", and if(<string>) treats "0" as boolean false - which silently
      # dropped the whole pack (and, for a single-package caller like the engine core
      # build, produced zero work units and generated nothing).
      list(LENGTH _pack_pkgs _pack_len)
      math(EXPR _sum "${_pack_count} + ${_n}")
      if(_pack_len GREATER 0 AND _sum GREATER ARG_UNIT_TARGET_HEADERS)
        string(REPLACE ";" "," _packed "${_pack_pkgs}")
        list(APPEND _units "${_packed}:0:1")
        set(_pack_pkgs "")
        set(_pack_count 0)
      endif()
      list(APPEND _pack_pkgs ${_i})
      math(EXPR _pack_count "${_pack_count} + ${_n}")
    endif()
  endforeach()
  list(LENGTH _pack_pkgs _pack_len)
  if(_pack_len GREATER 0)
    string(REPLACE ";" "," _packed "${_pack_pkgs}")
    list(APPEND _units "${_packed}:0:1")
  endif()
  list(LENGTH _units _nunits)
  if(_nunits EQUAL 0)
    message(FATAL_ERROR "deki_reflection_codegen: planned 0 work units for ${_npkgs} package(s)")
  endif()

  # ---------------------------------------------------------------------------
  # 3. Shared precompiled header for the generator's stable include prefix.
  # ---------------------------------------------------------------------------
  # Every generator TU re-parses <meta> + the engine reflection headers; that fixed
  # cost dominates small units. Precompile that prefix ONCE (shared across all units)
  # and force-include it.
  #
  # STALENESS IS CORRECTNESS here, not just speed: the .gch embeds the CONTENT of
  # the engine headers it includes, and GCC does NOT gracefully ignore a .gch whose
  # headers changed on disk - it loads the old definitions and the TU's own fresh
  # #include then redefines every type (a wall of "redefinition of 'struct
  # DekiRefl::Exported'" errors). So the .gch must be rebuilt whenever anything in
  # its include closure changes: the compile emits a depfile (-MD), the configure-
  # time gate checks every path recorded in it, and under Ninja a build-time rule
  # with DEPFILE regenerates the .gch before any build-time codegen consumes it.
  # The host compiler's directory must come FIRST on PATH for every call below.
  #
  # g++ is only a driver: cc1plus lives in lib/gcc/... rather than beside it, so
  # Windows resolves cc1plus's DLLs through PATH - and so does the generator
  # this function builds and then runs. A firmware build runs inside ESP-IDF's
  # environment, whose PATH starts with the cross toolchains, and those ship
  # their own libstdc++-6.dll and libgcc_s_seh-1.dll from an older GCC. cc1plus
  # loads those instead of its own and dies before it can print anything, so the
  # failure surfaces as "generator compile failed" with no diagnostics at all.
  # Merely having the compiler's directory somewhere on PATH is not enough: the
  # shadowing copies are what has to be outranked.
  #
  # Scoped to these calls only, via a launcher, so the surrounding build keeps
  # its own cmake, ninja and python.
  get_filename_component(_gxx_dir "${ARG_GXX}" DIRECTORY)
  if(_gxx_dir AND CMAKE_VERSION VERSION_GREATER_EQUAL 3.25)
    set(_host_env "${CMAKE_COMMAND}" -E env
        "--modify" "PATH=path_list_prepend:${_gxx_dir}")
  elseif(_gxx_dir)
    # Older CMake has no --modify, so compose the PATH here instead. ESP-IDF
    # ships 3.30, so this is the fallback for a bare 3.16 host build.
    if(WIN32)
      set(_deki_path_sep ";")
    else()
      set(_deki_path_sep ":")
    endif()
    string(REPLACE ";" "\\;" _deki_path_escaped
           "${_gxx_dir}${_deki_path_sep}$ENV{PATH}")
    set(_host_env "${CMAKE_COMMAND}" -E env "PATH=${_deki_path_escaped}")
  else()
    set(_host_env "")
  endif()

  # The compiler cache, when the build has one (DekiCompilerCache.cmake sets
  # DEKI_COMPILER_CACHE). A unit's cost is the generator's compile, and ccache
  # keeps only what a compile with -c makes, so with the cache each unit is
  # compiled and then linked as two commands. Its depfile already names every
  # header the generator read, which is what the cache goes by.
  set(_cache ${DEKI_COMPILER_CACHE})

  set(_flags_common -std=c++26 -freflection -DDEKI_REFLECT)
  foreach(d ${ARG_INCLUDE_DIRS})
    list(APPEND _flags_common "-I${d}")
  endforeach()
  foreach(d ${ARG_DEFINES})
    list(APPEND _flags_common "-D${d}")
  endforeach()

  get_filename_component(_gensrcdir "${ARG_GENERATOR_SRC}" DIRECTORY)
  set(_pch_src "${_gensrcdir}/reflection_codegen_pch.h")
  set(_pch_active FALSE)
  if(EXISTS "${_pch_src}")
    # One PCH per flag set. A .gch records the defines it was built under and
    # GCC refuses one whose defines do not match, so a single shared directory
    # serves whichever caller reached it first and every other caller parses
    # the headers from scratch with a -Winvalid-pch warning. The per-package
    # compile checks have 23 different define sets; callers that agree on
    # flags still share one PCH.
    string(MD5 _pch_key "${_flags_common}")
    string(SUBSTRING "${_pch_key}" 0 12 _pch_key)
    set(_pchdir "${CMAKE_BINARY_DIR}/reflcodegen/_pch/${_pch_key}")
    set(_pch_hdr "${_pchdir}/reflection_codegen_pch.h")
    set(_pch_gch "${_pch_hdr}.gch")
    set(_pch_dep "${_pch_gch}.d")
    # A copy of the depfile for the check below. Ninja reads a custom command's
    # depfile into its own log and deletes it, so after the build-time rule
    # (further down) has run, ${_pch_dep} is gone and every configure took the
    # PCH for stale and rebuilt it.
    set(_pch_dep_kept "${_pch_gch}.deps")
    # Copy next to where the .gch lives so `-include <name>` + `-I${_pchdir}` resolves the
    # header AND finds its sibling .gch (GCC looks for <resolved-header>.gch).
    configure_file("${_pch_src}" "${_pch_hdr}" COPYONLY)

    # PCH flags mirror the generator TU's (std/reflection/defines/includes) minus
    # the per-unit scratch -I.
    set(_pch_flags ${_flags_common} "-I${_pchdir}")

    # Configure-time staleness: missing artifacts, a newer pch source/generator, or
    # ANY file recorded in the previous compile's depfile being newer than the .gch.
    set(_pch_stale FALSE)
    if(NOT EXISTS "${_pch_gch}" OR NOT EXISTS "${_pch_dep_kept}")
      set(_pch_stale TRUE)
    elseif("${_pch_src}" IS_NEWER_THAN "${_pch_gch}" OR "${ARG_GENERATOR_SRC}" IS_NEWER_THAN "${_pch_gch}")
      set(_pch_stale TRUE)
    else()
      file(READ "${_pch_dep_kept}" _pch_dtxt)
      string(REPLACE "\r" "" _pch_dtxt "${_pch_dtxt}")
      # The depfile's line joins (a backslash before the newline), written with
      # the backslash made by string(ASCII): CMake reads "\\\n" as a backslash
      # and an "n", which matched nothing. Each join then reached
      # separate_arguments as an escaped newline, a "file" that does not exist,
      # so every PCH was stale and every configure rebuilt all of them (32 here,
      # two minutes) and then reran every package's codegen.
      string(ASCII 92 _bs)
      string(REPLACE "${_bs}\n" " " _pch_dtxt "${_pch_dtxt}")
      # Strip the "<path>.gch:" make-target (greedy: dep paths never contain ".gch:").
      string(REGEX REPLACE "^.*\\.gch:" "" _pch_dtxt "${_pch_dtxt}")
      separate_arguments(_pch_dlist UNIX_COMMAND "${_pch_dtxt}")
      foreach(_pd ${_pch_dlist})
        if(NOT EXISTS "${_pd}" OR "${_pd}" IS_NEWER_THAN "${_pch_gch}")
          set(_pch_stale TRUE)
          break()
        endif()
      endforeach()
    endif()

    # The build-time step, written before the header is made here: an output
    # older than its own step file would be made again on every build.
    _deki_refl_command_args(_pch_args _pch_args_file "${_pch_gch}.rsp" ${_pch_flags})
    set(_pch_step "${_pch_gch}.step.cmake")
    _deki_refl_write_step("${_pch_step}"
      NAME "the shared PCH"
      OUTPUT "${_pch_gch}"
      READ "${_pch_dep_kept}"
      DEPFILE "${_pch_dep}"
      INPUTS "${_pch_hdr}" "${_pch_src}" "${ARG_GENERATOR_SRC}" ${_pch_args_file}
      COMMANDS ${_host_env} ${_cache} "${ARG_GXX}" ${_pch_args} -MD -MF "${_pch_dep_kept}"
               -x c++-header "${_pch_hdr}" -o "${_pch_gch}")

    if(_pch_stale)
      message(STATUS "Reflection codegen: building shared PCH")
      execute_process(COMMAND ${_host_env} ${_cache} "${ARG_GXX}" ${_pch_flags} -MD -MF "${_pch_dep}"
                              -x c++-header "${_pch_hdr}" -o "${_pch_gch}"
                      RESULT_VARIABLE _pch_rc)
      if(NOT _pch_rc EQUAL 0)
        message(WARNING "deki_reflection_codegen: shared PCH build failed; generator will compile without it")
        file(REMOVE "${_pch_gch}" "${_pch_dep}" "${_pch_dep_kept}")
      else()
        file(COPY_FILE "${_pch_dep}" "${_pch_dep_kept}")
        _deki_refl_mark_done("${_pch_step}")
      endif()
    endif()

    if(EXISTS "${_pch_gch}")
      set(_pch_active TRUE)
      # Build-time regeneration (Ninja only: DEPFILE carries the full include
      # closure), so the header-edit hot path - which regenerates codegen via the
      # stamp custom command WITHOUT reconfiguring - never compiles against a stale
      # .gch. ONE rule per build tree: the .gch path is global (CMAKE_BINARY_DIR),
      # so the guard must be too. It was a DIRECTORY property, which let a second
      # caller in another directory scope (the package unit tests under tests/)
      # register a duplicate rule and fail the Ninja generate with "multiple
      # rules generate reflcodegen/_pch/...".
      if(CMAKE_GENERATOR MATCHES "Ninja")
        # The guard is keyed BY PCH, not per build tree. There is one .gch per
        # flag set (_pch_key above), and a single global boolean gave the first
        # one a rebuild rule and every other one none: those were then refreshed
        # only at configure time, so editing an engine reflection header and
        # rebuilding left them stale. A stale .gch does not fail quietly - it
        # surfaces as "redefinition of struct Deki::DekiRefl::..." from the
        # header the .gch already contains. Keying by _pch_key keeps the
        # duplicate-rule protection the comment below describes while giving
        # every distinct PCH its own rule.
        get_property(_pch_rule_added GLOBAL PROPERTY _DEKI_REFLCODEGEN_PCH_RULE_${_pch_key})
        if(NOT _pch_rule_added)
          set_property(GLOBAL PROPERTY _DEKI_REFLCODEGEN_PCH_RULE_${_pch_key} TRUE)
          add_custom_command(
            OUTPUT "${_pch_gch}"
            COMMAND "${CMAKE_COMMAND}" "-DSTEP=${_pch_step}" "-DDONE=${_pch_step}.done" -P "${_step_script}"
            DEPENDS "${_pch_hdr}" "${_pch_src}" "${ARG_GENERATOR_SRC}" ${_pch_args_file} "${_pch_step}"
            DEPFILE "${_pch_dep}"
            COMMENT "Reflection codegen shared PCH"
            VERBATIM)
        endif()
      endif()
    endif()
  endif()

  # ---------------------------------------------------------------------------
  # 4. Emit one codegen step per work unit.
  # ---------------------------------------------------------------------------
  set(_all_targets "")
  foreach(_unit ${_units})
    string(REPLACE ":" ";" _parts "${_unit}")
    list(GET _parts 0 _modcsv)
    list(GET _parts 1 _shard)
    list(GET _parts 2 _shardcount)
    string(REPLACE "," ";" _pkgidx "${_modcsv}")

    # Unit name: first package's tag, plus the shard when the package is split. Stable
    # across configures as long as the package set is, so Ninja doesn't churn.
    list(GET _pkgidx 0 _first)
    list(GET ARG_PACKAGE_TAGS ${_first} _firsttag)
    string(MAKE_C_IDENTIFIER "${ARG_UNIT_PREFIX}_${_firsttag}" _unitid)
    if(_shardcount GREATER 1)
      set(_unitid "${_unitid}_s${_shard}")
    endif()

    # Per-unit codegen scratch (include manifest, the compiled generator, stamp).
    set(_gendir "${CMAKE_CURRENT_BINARY_DIR}/reflcodegen/${_unitid}")
    file(MAKE_DIRECTORY "${_gendir}")

    # ---- the unit's include manifest + package descriptor table ----
    set(_inc "// AUTO-GENERATED by DekiReflectionCodegen.cmake - DO NOT EDIT\n")
    string(APPEND _inc "#define DEKI_CODEGEN_SHARD_INDEX ${_shard}\n")
    string(APPEND _inc "#define DEKI_CODEGEN_SHARD_COUNT ${_shardcount}\n")
    if(ARG_CORE_BUILD)
      string(APPEND _inc "#define DEKI_CORE_BUILD 1\n")
    endif()
    if(ARG_PLUGIN)
      string(APPEND _inc "#define DEKI_NO_REGISTRATION 1\n")
    endif()

    set(_unit_hdrs "")
    set(_rows "")
    foreach(_i ${_pkgidx})
      list(GET ARG_PACKAGE_DIRS     ${_i} _dir)
      list(GET ARG_PACKAGE_TAGS     ${_i} _tag)
      list(GET ARG_PACKAGE_PREFIXES ${_i} _pfx)
      list(GET ARG_PACKAGE_OUTDIRS  ${_i} _out)
      set(_adapters "${_PKG_ADAPTERS_${_i}}")
      string(MAKE_C_IDENTIFIER "${_tag}" _tagid)
      list(LENGTH _adapters _nad)
      if(_nad GREATER 0)
        string(APPEND _inc "static constexpr const char* const kAdapters_${_tagid}[] = {")
        foreach(_a ${_adapters})
          string(APPEND _inc " \"${_a}\",")
        endforeach()
        string(APPEND _inc " };\n")
        set(_adref "kAdapters_${_tagid}")
      else()
        set(_adref "nullptr")
      endif()
      string(APPEND _rows "    { \"${_tag}\", \"${_pfx}\", \"${_dir}\", \"${_out}\", ${_adref}, ${_nad} },\n")
      list(APPEND _unit_hdrs ${_PKG_HDRS_${_i}})
    endforeach()
    string(APPEND _inc "static constexpr CodegenPackage kPackages[] = {\n${_rows}};\n")
    list(LENGTH _pkgidx _npkgs_unit)
    string(APPEND _inc "static constexpr int kPackageCount = ${_npkgs_unit};\n")

    foreach(_i ${_pkgidx})
      list(GET ARG_PACKAGE_DIRS ${_i} _dir)
      list(GET ARG_PACKAGE_TAGS ${_i} _tag)
      foreach(h ${_PKG_HDRS_${_i}})
        if(_recursive)
          file(RELATIVE_PATH _rel "${_dir}" "${h}")
          string(APPEND _inc "#include \"${_rel}\"\n")
        else()
          get_filename_component(_n "${h}" NAME)
          string(APPEND _inc "#include \"${_tag}/${_n}\"\n")
        endif()
      endforeach()
    endforeach()

    # Write-if-different: an unconditional file(WRITE) bumps the .inc mtime on every
    # configure, which would defeat the freshness gate below (and the build-time
    # stamp) by making every unit look changed. Only rewrite when the include set
    # actually changed, so mtimes stay meaningful.
    set(_inc_existing "")
    if(EXISTS "${_gendir}/deki_codegen_includes.inc")
      file(READ "${_gendir}/deki_codegen_includes.inc" _inc_existing)
    endif()
    if(NOT "${_inc_existing}" STREQUAL "${_inc}")
      file(WRITE "${_gendir}/deki_codegen_includes.inc" "${_inc}")
    endif()

    # ---- bootstrap stubs ----
    # Each component header does `#include "generated/<X>.gen.h"` (the engine's own:
    # `"deki/generated/<X>.gen.h"`), which doesn't exist
    # on a fresh package (generated/ is gitignored). The generator must COMPILE the
    # header to reflect it, so seed empty stubs first; the generator then overwrites
    # them with the real files. Without the stubs, a fresh-package install fails to
    # compile the header on the very first configure.
    foreach(_i ${_pkgidx})
      list(GET ARG_PACKAGE_OUTDIRS ${_i} _out)
      file(MAKE_DIRECTORY "${_out}")
      foreach(h ${_PKG_HDRS_${_i}})
        file(READ "${h}" _hc)
        string(REGEX MATCHALL "#include \"(deki/)?generated/[^\"]+\\.gen\\.h\"" _gincs "${_hc}")
        foreach(_gi ${_gincs})
          string(REGEX REPLACE "#include \"(deki/)?generated/([^\"]+)\"" "\\2" _gn "${_gi}")
          if(NOT EXISTS "${_out}/${_gn}")
            file(WRITE "${_out}/${_gn}" "#pragma once\n")
          endif()
        endforeach()
      endforeach()
    endforeach()

    # ---- generator flags for this unit (the .inc dir goes first on the include path) ----
    set(_flags "-I${_gendir}" ${_flags_common})
    if(_pch_active)
      # Force-include the precompiled prefix (first, so GCC serves it from the .gch). The
      # generator's own #include of the same headers then de-dupes via include guards.
      list(APPEND _flags "-I${_pchdir}" -include reflection_codegen_pch.h -Winvalid-pch)
    endif()

    set(_tool "${_gendir}/autogen_tool.exe")
    set(_stamp "${_gendir}/codegen.stamp")
    # Every header the generator read last time, as the compiler lists them: the
    # unit's own and those of the packages it builds on. A component's reflection
    # holds its base class's fields, so a change to a base in another package
    # makes this unit stale too, and the unit's own headers do not show that.
    set(_depfile "${_gendir}/codegen.d")

    # Orphan per-type .gen.cpp files (from the old one-file-per-type scheme, or from a
    # type that was deleted or renamed) are emptied in place by the GENERATOR, not
    # removed here. Deleting them at configure time is not safe: a consumer may already
    # have globbed them into a target earlier in this same configure, and CMake then
    # fails with "Cannot find source file". Content is free to change at any point; the
    # SET of files is not.

    # ---- configure-time generation, gated on staleness ----
    # It still guarantees a downstream file(GLOB) sees the .gen.cpp on a fresh checkout
    # (or when a header / the generator changed), but skips the expensive C++26
    # compile+run when the outputs are already up to date. Adding/removing a source file
    # forces a full reconfigure (CONFIGURE_DEPENDS globs), so the gate is what keeps that
    # from re-running every unit's generator.
    set(_stale FALSE)
    if(NOT EXISTS "${_stamp}")
      set(_stale TRUE)  # fresh checkout, or the scratch dir was wiped
    else()
      foreach(_i ${_pkgidx})
        list(GET ARG_PACKAGE_OUTDIRS ${_i} _out)
        file(GLOB _existing_gen "${_out}/*.gen.cpp")
        if(NOT _existing_gen)
          set(_stale TRUE)  # generated/ was wiped
          break()
        endif()
      endforeach()
    endif()
    set(_read_hdrs "")
    if(NOT _stale AND EXISTS "${_depfile}")
      file(READ "${_depfile}" _deptext)
      # the target the list is for
      string(REGEX REPLACE "^[^\n]*: " "" _deptext "${_deptext}")
      # line continuations
      string(REGEX REPLACE "\\\\\r?\n" " " _deptext "${_deptext}")
      # a space in a path
      string(REPLACE "\\ " "<sp>" _deptext "${_deptext}")
      string(REGEX REPLACE "[ \t\r\n]+" ";" _deptext "${_deptext}")
      foreach(_dep ${_deptext})
        string(REPLACE "<sp>" " " _dep "${_dep}")
        if(EXISTS "${_dep}")
          list(APPEND _read_hdrs "${_dep}")
        else()
          # a header it read is gone
          set(_stale TRUE)
        endif()
      endforeach()
    endif()
    if(NOT _stale)
      foreach(_dep "${ARG_GENERATOR_SRC}" "${_gendir}/deki_codegen_includes.inc" ${_unit_hdrs} ${_read_hdrs})
        if("${_dep}" IS_NEWER_THAN "${_stamp}")
          set(_stale TRUE)
          break()
        endif()
      endforeach()
    endif()

    # Compiled and run after the loop, all stale units together (see below).
    if(_stale)
      list(APPEND _stale_units "${_unitid}")
      set(_STALE_FLAGS_${_unitid} "${_flags};-MMD;-MF;${_depfile};-MT;${_stamp}")
      set(_STALE_TOOL_${_unitid} "${_tool}")
      set(_STALE_STAMP_${_unitid} "${_stamp}")
      set(_STALE_STEP_${_unitid} "${_gendir}/codegen.step.cmake")
    endif()

    # ---- build-time: regenerate when the generator or any unit header changes ----
    # When the PCH is in play (Ninja), depend on the .gch so its rebuild rule runs
    # first and this compile never consumes a stale precompiled prefix.
    set(_stamp_pch_dep "")
    if(_pch_active AND CMAKE_GENERATOR MATCHES "Ninja")
      set(_stamp_pch_dep "${_pch_gch}")
    endif()
    # The headers read last time are dependencies as well (see _depfile). They are
    # named here and not handed over as a DEPFILE, which only Ninja and newer
    # Makefile generators take; the list is the one from the last generation, and
    # the configure-time check above reads the same list.
    _deki_refl_command_args(_tool_args _tool_args_file "${_gendir}/codegen.rsp" ${_flags})
    set(_step "${_gendir}/codegen.step.cmake")
    if(_cache)
      set(_make_tool
          ${_host_env} ${_cache} "${ARG_GXX}" ${_tool_args} -MMD -MF "${_depfile}" -MT "${_stamp}"
          -c "${ARG_GENERATOR_SRC}" -o "${_tool}.o"
          THEN ${_host_env} "${ARG_GXX}" "${_tool}.o" -o "${_tool}")
    else()
      set(_make_tool
          ${_host_env} "${ARG_GXX}" ${_tool_args} -MMD -MF "${_depfile}" -MT "${_stamp}" "${ARG_GENERATOR_SRC}"
          -o "${_tool}")
    endif()
    _deki_refl_write_step("${_step}"
      NAME "${_unitid}"
      OUTPUT "${_stamp}"
      READ "${_depfile}"
      INPUTS "${ARG_GENERATOR_SRC}" ${_unit_hdrs} "${_gendir}/deki_codegen_includes.inc" ${_stamp_pch_dep}
             ${_tool_args_file}
      COMMANDS ${_make_tool}
               THEN ${_host_env} "${_tool}"
               THEN "${CMAKE_COMMAND}" -E touch "${_stamp}")
    add_custom_command(
      OUTPUT "${_stamp}"
      COMMAND "${CMAKE_COMMAND}" "-DSTEP=${_step}" "-DDONE=${_step}.done" -P "${_step_script}"
      DEPENDS "${ARG_GENERATOR_SRC}" ${_unit_hdrs} ${_read_hdrs} "${_gendir}/deki_codegen_includes.inc"
              ${_stamp_pch_dep} ${_tool_args_file} "${_step}"
      COMMENT "Reflection codegen (C++26) for ${_unitid}"
      VERBATIM
    )
    add_custom_target("reflcodegen_${_unitid}" ALL DEPENDS "${_stamp}")
    list(APPEND _all_targets "reflcodegen_${_unitid}")

    # Record the target against every package it generates for, so the caller can
    # order each package's compilation after its codegen.
    foreach(_i ${_pkgidx})
      list(GET ARG_PACKAGE_TAGS ${_i} _tag)
      string(MAKE_C_IDENTIFIER "${_tag}" _tagid)
      list(APPEND _RC_TARGETS_${_tagid} "reflcodegen_${_unitid}")
      set(DEKI_RC_TARGETS_${_tagid} "${_RC_TARGETS_${_tagid}}" PARENT_SCOPE)
    endforeach()
  endforeach()

  # ---- configure-time generation of the stale units ----
  # A unit's cost is the generator's compile (the reflection runs at compile time); the
  # run that writes the files is short. One unit after another made a fresh configure
  # pay every compile in turn: 20 units at ~3.5s each were over a minute of every board
  # build. The compiles now go out together, as many at a time as the host has cores,
  # and the generators then run in order, so each one's summary line is kept. The units
  # do not depend on each other: the build-time step below already runs them in
  # parallel under Ninja.
  #
  # execute_process runs its COMMANDs at the same time, as a pipeline. Each compile's
  # standard output goes to the next one's input, which g++ never reads and never
  # writes to. Their diagnostics share one stream, so a failed unit is compiled again
  # on its own to report what the compiler said about it.
  list(LENGTH _stale_units _nstale)
  if(_nstale GREATER 0)
    cmake_host_system_information(RESULT _ncores QUERY NUMBER_OF_LOGICAL_CORES)
    if(NOT _ncores OR _ncores LESS 1)
      set(_ncores 1)
    endif()
    set(_pending ${_stale_units})
    list(LENGTH _pending _npending)
    while(_npending GREATER 0)
      set(_take ${_ncores})
      if(_take GREATER _npending)
        set(_take ${_npending})
      endif()
      list(SUBLIST _pending 0 ${_take} _batch)
      # Not SUBLIST at the end of the list: a start index equal to its length is
      # an error, which left the last batch pending for ever.
      if(_take LESS _npending)
        list(SUBLIST _pending ${_take} -1 _pending)
      else()
        set(_pending "")
      endif()
      list(LENGTH _pending _npending)
      set(_cmds "")
      foreach(_u ${_batch})
        message(STATUS "Reflection codegen: regenerating ${_u}")
        if(_cache)
          # So that a link that fails leaves no older generator behind to run.
          file(REMOVE "${_STALE_TOOL_${_u}}")
          list(APPEND _cmds COMMAND ${_host_env} ${_cache} "${ARG_GXX}" ${_STALE_FLAGS_${_u}}
                            -c "${ARG_GENERATOR_SRC}" -o "${_STALE_TOOL_${_u}}.o")
        else()
          list(APPEND _cmds COMMAND ${_host_env} "${ARG_GXX}" ${_STALE_FLAGS_${_u}} "${ARG_GENERATOR_SRC}"
                            -o "${_STALE_TOOL_${_u}}")
        endif()
      endforeach()
      execute_process(${_cmds} RESULTS_VARIABLE _rcs OUTPUT_QUIET ERROR_QUIET)
      # With the cache the compiles above made objects. The links go out
      # together too; a failed one is reported with the compile's check below.
      if(_cache)
        set(_links "")
        set(_k 0)
        foreach(_u ${_batch})
          list(GET _rcs ${_k} _rc)
          math(EXPR _k "${_k} + 1")
          if(_rc EQUAL 0)
            list(APPEND _links COMMAND ${_host_env} "${ARG_GXX}" "${_STALE_TOOL_${_u}}.o" -o "${_STALE_TOOL_${_u}}")
          endif()
        endforeach()
        if(_links)
          execute_process(${_links} OUTPUT_QUIET ERROR_QUIET)
        endif()
      endif()

      set(_k 0)
      foreach(_u ${_batch})
        list(GET _rcs ${_k} _rc)
        math(EXPR _k "${_k} + 1")
        if(NOT _rc EQUAL 0 OR NOT EXISTS "${_STALE_TOOL_${_u}}")
          # Capture what the compiler said. Without this a failure here reports only
          # "generator compile failed", and the diagnostics that would explain it -
          # a missing define, a header that needs the target's SDK - are lost, which
          # leaves the reader guessing at the one thing the compiler already knew.
          set(_flags ${_STALE_FLAGS_${_u}})
          execute_process(COMMAND ${_host_env} "${ARG_GXX}" ${_flags} "${ARG_GENERATOR_SRC}" -o "${_STALE_TOOL_${_u}}"
                          RESULT_VARIABLE _rc
                          OUTPUT_VARIABLE _compile_out
                          ERROR_VARIABLE _compile_err)
          if(NOT _rc EQUAL 0)
            string(REPLACE ";" " " _flags_shown "${_flags}")
            message(FATAL_ERROR "deki_reflection_codegen: generator compile failed for ${_u}.\n"
                                "The C++26 reflection generator needs GCC 16 with -freflection (${ARG_GXX} was used); "
                                "install it (MSYS2: pacman -S mingw-w64-x86_64-gcc; Ubuntu: ppa:ubuntu-toolchain-r/test g++-16) "
                                "and pass -DDEKI_GXX16=<path to g++>.\n\n"
                                "Command:\n  ${ARG_GXX} ${_flags_shown} ${ARG_GENERATOR_SRC} -o ${_STALE_TOOL_${_u}}\n\n"
                                "Compiler said:\n${_compile_err}${_compile_out}")
          endif()
        endif()
      endforeach()
    endwhile()

    foreach(_u ${_stale_units})
      execute_process(COMMAND ${_host_env} "${_STALE_TOOL_${_u}}" RESULT_VARIABLE _rc2)
      if(NOT _rc2 EQUAL 0)
        message(FATAL_ERROR "deki_reflection_codegen: generator run failed for ${_u}. "
                            "Reflection metadata would be stale or missing and the build would fail later with unrelated-looking link errors; the generator's output is above.")
      endif()
      # Stamped so later configures skip the unit, and marked so the first build
      # does not make it again (DekiReflectionCodegenStep.cmake).
      file(TOUCH "${_STALE_STAMP_${_u}}")
      _deki_refl_mark_done("${_STALE_STEP_${_u}}")
    endforeach()
  endif()

  list(LENGTH _units _nunits)
  message(STATUS "Reflection codegen: ${_npkgs} package(s) in ${_nunits} work unit(s)")
endfunction()
