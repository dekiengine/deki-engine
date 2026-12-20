# DekiReflectionCodegenStep.cmake
#
# One build step of DekiReflectionCodegen.cmake, run as
#   cmake -DSTEP=<step file> -DDONE=<marker> -P DekiReflectionCodegenStep.cmake
#
# The first configure of a build directory has to generate already, because the
# sources it lists must exist. The build tool knows nothing of that: it has no
# record of these outputs, so the first build made every one of them again, at
# the cost of the compiles the configure had just paid for. Now the configure
# leaves a marker for what it made, and the step uses it once: when nothing has
# changed since, there is nothing to do.
#
# The marker holds a hash of the step file, which holds the compiler and every
# flag, so a step that changed since is run. So is one with an input newer than
# its output, and one without a marker, which is every step from then on.
#
# The step file sets:
#   DEKI_STEP_NAME      what it generates, for messages
#   DEKI_STEP_OUTPUT    the file the build tool waits for
#   DEKI_STEP_INPUTS    the files it is made from
#   DEKI_STEP_READ      the compiler's list of headers read last time
#   DEKI_STEP_DEPFILE   where the build tool looks for that list (optional)
# and defines deki_step_run(<result variable>), which makes the output.

cmake_minimum_required(VERSION 3.16)

include("${STEP}")

# Sets <out> to TRUE when the marker says the configure made the output this
# step would make, and nothing it was made from is newer.
function(_deki_step_is_done out)
  set(${out} FALSE PARENT_SCOPE)
  if(NOT EXISTS "${DONE}" OR NOT EXISTS "${DEKI_STEP_OUTPUT}" OR NOT EXISTS "${DEKI_STEP_READ}")
    return()
  endif()
  file(READ "${DONE}" _made_by)
  file(MD5 "${STEP}" _step_hash)
  if(NOT _made_by STREQUAL _step_hash)
    return()
  endif()

  file(READ "${DEKI_STEP_READ}" _text)
  string(REPLACE "\r" "" _text "${_text}")
  # the target the list is for
  string(REGEX REPLACE "^[^\n]*: " "" _text "${_text}")
  # line joins: a backslash, made by string(ASCII), before the newline
  string(ASCII 92 _bs)
  string(REPLACE "${_bs}\n" " " _text "${_text}")
  # a space in a path
  string(REPLACE "${_bs} " "<sp>" _text "${_text}")
  string(REGEX REPLACE "[ \t\n]+" ";" _text "${_text}")
  foreach(_input IN LISTS DEKI_STEP_INPUTS _text)
    if(_input STREQUAL "")
      continue()
    endif()
    string(REPLACE "<sp>" " " _input "${_input}")
    # Also true for a file that is gone.
    if("${_input}" IS_NEWER_THAN "${DEKI_STEP_OUTPUT}")
      return()
    endif()
  endforeach()
  set(${out} TRUE PARENT_SCOPE)
endfunction()

_deki_step_is_done(_done)
file(REMOVE "${DONE}")
if(NOT _done)
  deki_step_run(_result)
  if(NOT _result EQUAL 0)
    message(FATAL_ERROR "Reflection codegen failed for ${DEKI_STEP_NAME}; the compiler's or the generator's output is above.")
  endif()
endif()
if(DEKI_STEP_DEPFILE)
  # The build tool takes this one away after reading it.
  configure_file("${DEKI_STEP_READ}" "${DEKI_STEP_DEPFILE}" COPYONLY)
endif()
