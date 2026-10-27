# SPDX-FileCopyrightText: 2026 Sorbet AI
# SPDX-License-Identifier: Apache-2.0
#
# native-io: one native audio and MIDI library for an app (C ABI), on Sorbet AI's miniaudio fork
# (third_party/miniaudio, a submodule pinned by commit).
#   nio_static   the static library (an app links it into its own binary)
#   nio_objects  the objects with native-io's functions exported, for an app's own shared library
#   nio          the shared library
#   nio_check    the self-test (--selftest) and the system's device list (--list)
#   ctest        the self-test on the null and fake backends (no real device is opened)
cmake_minimum_required(VERSION 3.16)
project(native_io LANGUAGES C CXX)

option(NIO_SHARED "Build the shared library" ON)
option(NIO_CHECK "Build nio_check and its test" ON)

set(_nio_src src/device.c src/platform.c src/policy.c src/util.c src/selftest.c src/midi.c src/selftest_midi.c)

# Windows: MIDI 2.0 through Windows MIDI Services' SDK (Microsoft's Windows.Devices.Midi2 NuGet
# package, MIT, fetched pinned by its hash): C++/WinRT headers made from its winmd with the Windows
# SDK's cppwinrt.exe; its DLL and .pri go next to the app's exe (NIO_MIDI2_FILES).
set(NIO_MIDI2_FILES "" CACHE INTERNAL "")
if(WIN32)
  set(_midi2_ver 0.99.92-preview.11)
  set(_midi2_pkg "${CMAKE_CURRENT_BINARY_DIR}/midi2/Windows.Devices.Midi2.${_midi2_ver}.nupkg")
  set(_midi2_dir "${CMAKE_CURRENT_BINARY_DIR}/midi2/pkg")
  if(NOT EXISTS "${_midi2_dir}/ref/native/Windows.Devices.Midi2.winmd")
    file(DOWNLOAD "https://github.com/microsoft/MIDI/releases/download/inbox-preview-11/Windows.Devices.Midi2.${_midi2_ver}.nupkg" "${_midi2_pkg}"
      EXPECTED_HASH SHA256=13afc6e6da2adac309ab8c174352f46f1c0ebe2d79e65475bd6274defb73df74 STATUS _st)
    list(GET _st 0 _code)
    if(_code EQUAL 0)
      file(ARCHIVE_EXTRACT INPUT "${_midi2_pkg}" DESTINATION "${_midi2_dir}")
    endif()
  endif()
  get_filename_component(_kits "[HKEY_LOCAL_MACHINE\\SOFTWARE\\Microsoft\\Windows Kits\\Installed Roots;KitsRoot10]" ABSOLUTE)
  # the Windows SDK in use: Visual Studio's generator says; else the newest with cppwinrt
  set(_sdk "${CMAKE_VS_WINDOWS_TARGET_PLATFORM_VERSION}")
  if(NOT _sdk OR NOT EXISTS "${_kits}/bin/${_sdk}")
    file(GLOB _bins LIST_DIRECTORIES true "${_kits}/bin/10.*")
    list(SORT _bins COMPARE NATURAL ORDER DESCENDING)
    set(_sdk "")
    foreach(_b IN LISTS _bins)
      if(NOT _sdk AND EXISTS "${_b}/x64/cppwinrt.exe")
        get_filename_component(_sdk "${_b}" NAME)
      endif()
    endforeach()
  endif()
  find_program(NIO_CPPWINRT cppwinrt HINTS "${_kits}/bin/${_sdk}/x64" "${_kits}/bin/10.0.26100.0/x64" "${_kits}/bin/10.0.22621.0/x64" NO_DEFAULT_PATH)
  if(NIO_CPPWINRT AND EXISTS "${_midi2_dir}/ref/native/Windows.Devices.Midi2.winmd")
    set(NIO_MIDI2_GEN "${CMAKE_CURRENT_BINARY_DIR}/midi2_winrt")
    add_custom_command(
      OUTPUT "${NIO_MIDI2_GEN}/winrt/Windows.Devices.Midi2.h"
      COMMAND "${NIO_CPPWINRT}" -in "${_midi2_dir}/ref/native/Windows.Devices.Midi2.winmd" -ref "${_sdk}" -out "${NIO_MIDI2_GEN}"
      DEPENDS "${_midi2_dir}/ref/native/Windows.Devices.Midi2.winmd"
      COMMENT "C++/WinRT headers of Windows.Devices.Midi2")
    list(APPEND _nio_src src/midi_wms.cpp "${NIO_MIDI2_GEN}/winrt/Windows.Devices.Midi2.h")
    if(MSVC)
      set_source_files_properties(src/midi_wms.cpp PROPERTIES COMPILE_OPTIONS "/std:c++20;/EHsc;/bigobj")
    else()
      set_source_files_properties(src/midi_wms.cpp PROPERTIES COMPILE_OPTIONS "-std=c++20;-fexceptions")
    endif()
    set(NIO_MIDI2_FILES "${_midi2_dir}/runtimes/win-x64/native/Windows.Devices.Midi2.dll" "${_midi2_dir}/runtimes/win-x64/native/Windows.Devices.Midi2.pri"
      CACHE INTERNAL "the Windows MIDI Services SDK's files that go next to the exe")
    message(STATUS "native-io: MIDI 2.0 through Windows MIDI Services (${NIO_CPPWINRT}, SDK ${_sdk})")
  else()
    set(NIO_NO_WMS 1)
    message(WARNING "native-io: no cppwinrt.exe or no Windows MIDI Services SDK: built without MIDI 2.0")
  endif()
endif()

function(nio_setup t vis)
  set_target_properties(${t} PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON C_VISIBILITY_PRESET hidden POSITION_INDEPENDENT_CODE ON)
  target_include_directories(${t} PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
  target_include_directories(${t} PRIVATE src "${CMAKE_CURRENT_SOURCE_DIR}/third_party/miniaudio")
  if(WIN32)
    target_compile_definitions(${t} PRIVATE _CRT_SECURE_NO_WARNINGS)
    if(MSVC)
      target_compile_options(${t} PRIVATE /W3 /utf-8)
    else()
      target_compile_options(${t} PRIVATE -Wall -Wno-unused-parameter -Wno-unused-function)
    endif()
    target_link_libraries(${t} ${vis} cfgmgr32 ole32 shell32 winmm)
    if(NIO_NO_WMS)
      target_compile_definitions(${t} PRIVATE NIO_NO_WMS)
    else()
      target_include_directories(${t} PRIVATE "${NIO_MIDI2_GEN}")
      target_link_libraries(${t} ${vis} windowsapp)
    endif()
  elseif(APPLE)
    target_compile_options(${t} PRIVATE -Wall -Wextra -Wno-unused-parameter -Wno-unused-function)
    target_link_libraries(${t} ${vis} "-framework CoreFoundation" "-framework CoreAudio" "-framework AudioToolbox" "-framework AVFoundation" "-framework CoreMIDI" objc)
  else()
    target_compile_options(${t} PRIVATE -Wall -Wextra -Wno-unused-parameter -Wno-unused-function)
    find_package(Threads REQUIRED)
    find_package(ALSA REQUIRED) # (the sequencer, for MIDI; audio loads ALSA at run time)
    target_compile_definitions(${t} PRIVATE NIO_ALSA_SEQ)
    target_link_libraries(${t} ${vis} m Threads::Threads ALSA::ALSA ${CMAKE_DL_LIBS})
  endif()
endfunction()

add_library(nio_static STATIC ${_nio_src})
nio_setup(nio_static PUBLIC)
target_compile_definitions(nio_static PUBLIC NIO_STATIC)

# the objects, to build into an app's own shared library that exports native-io's functions (a Dart
# FFI library: Striso Live's striso_audio): target_link_libraries(<it> PRIVATE nio_objects)
add_library(nio_objects OBJECT ${_nio_src})
nio_setup(nio_objects PUBLIC)
target_compile_definitions(nio_objects PUBLIC NIO_EXPORT)

if(NIO_SHARED)
  add_library(nio SHARED ${_nio_src})
  nio_setup(nio PRIVATE)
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
  add_test(NAME nio.midi COMMAND nio_check --midi)
  if(NIO_MIDI2_FILES)
    add_custom_command(TARGET nio_check POST_BUILD COMMAND ${CMAKE_COMMAND} -E copy_if_different ${NIO_MIDI2_FILES} "$<TARGET_FILE_DIR:nio_check>")
  endif()
endif()
