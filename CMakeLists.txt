# SPDX-FileCopyrightText: 2026 Sorbet AI
# SPDX-License-Identifier: Apache-2.0
#
# native-io: one native audio and MIDI library for an app (C ABI), on Sorbet AI's miniaudio fork
# (third_party/miniaudio, a submodule pinned by commit).
#   nio_static   the static library (an app links it into its own binary: define NIO_STATIC, or
#                NIO_EXPORT to export its functions from the app's own shared library)
#   nio          the shared library
#   nio_check    the self-test (--selftest) and the system's device list (--list)
#   ctest        the self-test on the null and fake backends (no real device is opened)
cmake_minimum_required(VERSION 3.16)
project(native_io LANGUAGES C CXX)

option(NIO_SHARED "Build the shared library" ON)
option(NIO_CHECK "Build nio_check and its test" ON)

set(_nio_src src/device.c src/platform.c src/policy.c src/util.c src/selftest.c)

function(nio_setup t)
  set_target_properties(${t} PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON C_VISIBILITY_PRESET hidden POSITION_INDEPENDENT_CODE ON)
  target_include_directories(${t} PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
  target_include_directories(${t} PRIVATE src "${CMAKE_CURRENT_SOURCE_DIR}/third_party/miniaudio")
  if(MSVC)
    target_compile_definitions(${t} PRIVATE _CRT_SECURE_NO_WARNINGS)
    target_compile_options(${t} PRIVATE /W3 /utf-8)
    target_link_libraries(${t} PRIVATE cfgmgr32 ole32 shell32)
  elseif(APPLE)
    target_compile_options(${t} PRIVATE -Wall -Wextra -Wno-unused-parameter -Wno-unused-function)
    target_link_libraries(${t} PRIVATE "-framework CoreFoundation" "-framework CoreAudio" "-framework AudioToolbox" "-framework AVFoundation" objc)
  else()
    target_compile_options(${t} PRIVATE -Wall -Wextra -Wno-unused-parameter -Wno-unused-function)
    find_package(Threads REQUIRED)
    target_link_libraries(${t} PRIVATE m Threads::Threads ${CMAKE_DL_LIBS})
  endif()
endfunction()

add_library(nio_static STATIC ${_nio_src})
nio_setup(nio_static)
target_compile_definitions(nio_static PUBLIC NIO_STATIC)
if(MSVC)
  target_link_libraries(nio_static INTERFACE cfgmgr32 ole32 shell32)
elseif(APPLE)
  target_link_libraries(nio_static INTERFACE "-framework CoreFoundation" "-framework CoreAudio" "-framework AudioToolbox" "-framework AVFoundation" objc)
else()
  target_link_libraries(nio_static INTERFACE m Threads::Threads ${CMAKE_DL_LIBS})
endif()

if(NIO_SHARED)
  add_library(nio SHARED ${_nio_src})
  nio_setup(nio)
  target_compile_definitions(nio PRIVATE NIO_BUILD_SHARED)
endif()

if(NIO_CHECK)
  enable_testing()
  add_executable(nio_check tools/nio_check.c)
  set_target_properties(nio_check PROPERTIES C_STANDARD 11)
  target_link_libraries(nio_check PRIVATE nio_static)
  if(MSVC)
    target_compile_definitions(nio_check PRIVATE _CRT_SECURE_NO_WARNINGS)
  endif()
  add_test(NAME nio.selftest COMMAND nio_check --selftest)
endif()
