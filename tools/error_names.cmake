# SPDX-FileCopyrightText: 2026 Sorbet AI
# SPDX-License-Identifier: Apache-2.0
#
# ctest ioquay.error_names: every error the public headers define (IOQ_OK, IOQ_ERR_*) has its name in
# ioq_error_name (src/policy.c), so no code the library returns is nameless.
#   cmake -DSRC=<ioquay> -P tools/error_names.cmake
file(READ "${SRC}/src/policy.c" _named)
set(_missing "")
set(_count 0)
foreach(_h ioquay.h ioquay_midi.h)
  file(STRINGS "${SRC}/include/${_h}" _defines REGEX "^#define IOQ_(OK|ERR_[A-Z0-9_]+) ")
  foreach(_d IN LISTS _defines)
    string(REGEX REPLACE "^#define (IOQ_[A-Z0-9_]+) .*" "\\1" _e "${_d}")
    math(EXPR _count "${_count} + 1")
    string(FIND "${_named}" "IOQ_NAME(${_e});" _at)
    if(_at EQUAL -1)
      list(APPEND _missing ${_e})
    endif()
  endforeach()
endforeach()
if(_count LESS 2)
  message(FATAL_ERROR "error names: no errors found in the headers")
endif()
if(_missing)
  message(FATAL_ERROR "error names: ioq_error_name has no name for ${_missing}")
endif()
message(STATUS "error names: all ${_count} named")
