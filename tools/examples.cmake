# SPDX-FileCopyrightText: 2026 Sorbet AI
# SPDX-License-Identifier: Apache-2.0
#
# ctest's ioquay.examples.*: builds the examples (examples/) as an app would and runs them (null
# devices, a virtual MIDI input: nothing real is opened).
#   FROM=package  against ioquay installed from the build folder BUILD (find_package)
#   FROM=source   against ioquay's source SRC (FetchContent, SRC in place of GitHub's)
# WORK: a folder of its own; CONFIG, GEN, PLATFORM, EXE: the build's configuration, generator, platform,
# executables' suffix.
function(run)
  execute_process(COMMAND ${ARGN} RESULT_VARIABLE r)
  if(NOT r EQUAL 0)
    string(REPLACE ";" " " cmd "${ARGN}")
    message(FATAL_ERROR "examples (${FROM}): failed (${r}): ${cmd}")
  endif()
endfunction()

set(args -S "${SRC}/examples" -B "${WORK}/build" -G "${GEN}" "-DCMAKE_BUILD_TYPE=${CONFIG}")
if(PLATFORM)
  list(APPEND args -A "${PLATFORM}")
endif()
if(FROM STREQUAL "package")
  file(REMOVE_RECURSE "${WORK}/install")
  run(${CMAKE_COMMAND} --install "${BUILD}" --config ${CONFIG} --prefix "${WORK}/install")
  list(APPEND args -DIOQ_EXAMPLES_FIND_PACKAGE=ON "-DCMAKE_PREFIX_PATH=${WORK}/install")
else()
  list(APPEND args -DIOQ_EXAMPLES_FIND_PACKAGE=OFF "-DFETCHCONTENT_SOURCE_DIR_IOQUAY=${SRC}")
endif()
run(${CMAKE_COMMAND} ${args})
run(${CMAKE_COMMAND} --build "${WORK}/build" --config ${CONFIG} --parallel 4)
foreach(ex "list_devices;--null" "tone;--null;0.3" "midi_monitor;--demo")
  list(GET ex 0 name)
  list(REMOVE_AT ex 0)
  set(exe "${WORK}/build/${CONFIG}/${name}${EXE}")
  if(NOT EXISTS "${exe}")
    set(exe "${WORK}/build/${name}${EXE}")
  endif()
  run("${exe}" ${ex})
endforeach()
