# DekiPrecompiledHeader.cmake
#
# deki_precompiled_header_works(<out>)
#
# Sets <out> to TRUE when the C++ compiler of this build can be trusted with a
# precompiled header.
#
# GCC keeps a precompiled header as an image of its memory, and loads it at the
# address it was made at. On Windows that fails ("PCH allocation failure") when
# the address is taken, and whether it is depends on where Windows puts the
# compiler. Most builds of GCC for Windows load at a fixed address, and then
# the header always fits, also after a restart. One that Windows may move (the
# compiler of the ESP32, ESP32-S2 and ESP32-S3) failed anywhere from 1 to 45
# times in 60, differently for each header made. So the compiler's own file is
# asked, not a trial run, which may be lucky.

# Sets <out> to TRUE when Windows loads <program> at the address it was linked
# for: it does not allow to be moved, or lacks the table needed for that.
function(deki_loads_at_fixed_address out program)
  set(${out} FALSE PARENT_SCOPE)
  # where the PE header starts, as a little-endian number
  file(READ "${program}" _hex OFFSET 60 LIMIT 4 HEX)
  if(NOT _hex MATCHES "^(..)(..)(..)(..)$")
    return()
  endif()
  math(EXPR _pe "0x${CMAKE_MATCH_4}${CMAKE_MATCH_3}${CMAKE_MATCH_2}${CMAKE_MATCH_1}")
  file(READ "${program}" _signature OFFSET ${_pe} LIMIT 4 HEX)
  if(NOT _signature STREQUAL "50450000")
    return()
  endif()
  # Characteristics, bit 0: the relocation table was left out.
  math(EXPR _at "${_pe} + 22")
  file(READ "${program}" _characteristics OFFSET ${_at} LIMIT 1 HEX)
  # DllCharacteristics, bit 6: may be moved.
  math(EXPR _at "${_pe} + 94")
  file(READ "${program}" _dll_characteristics OFFSET ${_at} LIMIT 1 HEX)
  if(_characteristics STREQUAL "" OR _dll_characteristics STREQUAL "")
    return()
  endif()
  math(EXPR _stripped "0x${_characteristics} & 0x01")
  math(EXPR _movable "0x${_dll_characteristics} & 0x40")
  if(_stripped OR NOT _movable)
    set(${out} TRUE PARENT_SCOPE)
  endif()
endfunction()

function(deki_precompiled_header_works out)
  if(NOT CMAKE_HOST_WIN32 OR NOT CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
    set(${out} TRUE PARENT_SCOPE)
    return()
  endif()
  # g++ only starts the compiler proper, which is the one that loads it.
  execute_process(COMMAND "${CMAKE_CXX_COMPILER}" -print-prog-name=cc1plus
    OUTPUT_VARIABLE _compiler OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
  if(NOT EXISTS "${_compiler}" AND EXISTS "${_compiler}.exe")
    set(_compiler "${_compiler}.exe")
  endif()
  set(_works FALSE)
  if(EXISTS "${_compiler}")
    deki_loads_at_fixed_address(_works "${_compiler}")
  endif()
  if(NOT _works)
    message(STATUS "Deki: no precompiled header, as Windows may move this compiler in memory")
  endif()
  set(${out} ${_works} PARENT_SCOPE)
endfunction()
