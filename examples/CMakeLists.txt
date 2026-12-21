# SPDX-FileCopyrightText: 2026 Sorbet AI
# SPDX-License-Identifier: Apache-2.0
#
# ioquay's examples: a project of their own, written as an app uses ioquay, from outside (its
# public headers and its CMake targets only).
#   list_devices   the outputs and inputs: how each is connected, its format and periods
#   tone           a quiet tone on the default output (--null: a null device)
#   midi_monitor   every MIDI message of every input, as UMP (--demo: a virtual input)
#
#   cmake -S . -B build && cmake --build build --config Release
# ioquay comes from GitHub (FetchContent; -DFETCHCONTENT_SOURCE_DIR_IOQUAY=<a checkout>: that one),
# or, with -DIOQ_EXAMPLES_FIND_PACKAGE=ON, from an install (find_package; CMAKE_PREFIX_PATH: where).
# ioquay's own tests build them both ways and run them (tools/examples.cmake).
cmake_minimum_required(VERSION 3.17)
project(ioquay_examples C)

option(IOQ_EXAMPLES_FIND_PACKAGE "ioquay installed (find_package) rather than its source (FetchContent)" OFF)
if(IOQ_EXAMPLES_FIND_PACKAGE)
  find_package(ioquay 5 CONFIG REQUIRED)
else()
  include(FetchContent)
  # (pinned by commit, as an app pins it: the commit these examples were last written against)
  FetchContent_Declare(ioquay GIT_REPOSITORY https://github.com/sorbet-ai/ioquay.git GIT_TAG 59f65235ca1416d7efaf12c0d5bf8d8433890177 GIT_SUBMODULES_RECURSE TRUE)
  FetchContent_MakeAvailable(ioquay)
endif()

foreach(ex list_devices tone midi_monitor)
  add_executable(${ex} ${ex}.c)
  target_link_libraries(${ex} PRIVATE ioquay::static)
endforeach()
