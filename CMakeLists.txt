# SPDX-FileCopyrightText: 2026 Sorbet AI
# SPDX-License-Identifier: Apache-2.0
#
# ioquay: one native audio and MIDI library for an app (C ABI), on Sorbet AI's miniaudio fork
# (third_party/miniaudio, a submodule pinned by commit).
#   ioquay_static   the static library (an app links it into its own binary)
#   ioquay_objects  the objects with ioquay's functions exported, for an app's own shared library
#   ioquay          the shared library
#   ioquay_check    the self-test (--selftest) and the system's device list (--list)
#   ctest        the self-test on the null and fake backends (no real device is opened)
cmake_minimum_required(VERSION 3.16)
project(ioquay LANGUAGES C CXX)

option(IOQ_SHARED "Build the shared library" ON)
option(IOQ_CHECK "Build ioquay_check and its test" ON)

set(_ioq_src src/device.c src/platform.c src/policy.c src/util.c src/selftest.c src/midi.c src/selftest_midi.c)

# Windows: MIDI 2.0 through Windows MIDI Services' SDK (Microsoft's Windows.Devices.Midi2 NuGet
# package, MIT, fetched pinned by its hash): C++/WinRT headers made from its winmd with the Windows
# SDK's cppwinrt.exe; its DLL and .pri go next to the app's exe (IOQ_MIDI2_FILES).
set(IOQ_MIDI2_FILES "" CACHE INTERNAL "")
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
  find_program(IOQ_CPPWINRT cppwinrt HINTS "${_kits}/bin/${_sdk}/x64" "${_kits}/bin/10.0.26100.0/x64" "${_kits}/bin/10.0.22621.0/x64" NO_DEFAULT_PATH)
  if(IOQ_CPPWINRT AND EXISTS "${_midi2_dir}/ref/native/Windows.Devices.Midi2.winmd")
    set(IOQ_MIDI2_GEN "${CMAKE_CURRENT_BINARY_DIR}/midi2_winrt")
    add_custom_command(
      OUTPUT "${IOQ_MIDI2_GEN}/winrt/Windows.Devices.Midi2.h"
      COMMAND "${IOQ_CPPWINRT}" -in "${_midi2_dir}/ref/native/Windows.Devices.Midi2.winmd" -ref "${_sdk}" -out "${IOQ_MIDI2_GEN}"
      DEPENDS "${_midi2_dir}/ref/native/Windows.Devices.Midi2.winmd"
      COMMENT "C++/WinRT headers of Windows.Devices.Midi2")
    list(APPEND _ioq_src src/midi_wms.cpp "${IOQ_MIDI2_GEN}/winrt/Windows.Devices.Midi2.h")
    if(MSVC)
      set_source_files_properties(src/midi_wms.cpp PROPERTIES COMPILE_OPTIONS "/std:c++20;/EHsc;/bigobj")
    else()
      set_source_files_properties(src/midi_wms.cpp PROPERTIES COMPILE_OPTIONS "-std=c++20;-fexceptions")
    endif()
    set(IOQ_MIDI2_FILES "${_midi2_dir}/runtimes/win-x64/native/Windows.Devices.Midi2.dll" "${_midi2_dir}/runtimes/win-x64/native/Windows.Devices.Midi2.pri"
      CACHE INTERNAL "the Windows MIDI Services SDK's files that go next to the exe")
    message(STATUS "ioquay: MIDI 2.0 through Windows MIDI Services (${IOQ_CPPWINRT}, SDK ${_sdk})")
  else()
    set(IOQ_NO_WMS 1)
    message(WARNING "ioquay: no cppwinrt.exe or no Windows MIDI Services SDK: built without MIDI 2.0")
  endif()
endif()

function(ioq_setup t vis)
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
    if(IOQ_NO_WMS)
      target_compile_definitions(${t} PRIVATE IOQ_NO_WMS)
    else()
      target_include_directories(${t} PRIVATE "${IOQ_MIDI2_GEN}")
      target_link_libraries(${t} ${vis} windowsapp)
    endif()
  elseif(APPLE)
    target_compile_options(${t} PRIVATE -Wall -Wextra -Wno-unused-parameter -Wno-unused-function)
    target_link_libraries(${t} ${vis} "-framework CoreFoundation" "-framework CoreAudio" "-framework AudioToolbox" "-framework AVFoundation" "-framework CoreMIDI" objc)
  else()
    target_compile_options(${t} PRIVATE -Wall -Wextra -Wno-unused-parameter -Wno-unused-function)
    find_package(Threads REQUIRED)
    find_package(ALSA REQUIRED) # (the sequencer, for MIDI; audio loads ALSA at run time)
    target_compile_definitions(${t} PRIVATE IOQ_ALSA_SEQ)
    target_link_libraries(${t} ${vis} m Threads::Threads ALSA::ALSA ${CMAKE_DL_LIBS})
  endif()
endfunction()

add_library(ioquay_static STATIC ${_ioq_src})
ioq_setup(ioquay_static PUBLIC)
target_compile_definitions(ioquay_static PUBLIC IOQ_STATIC)

# the objects, to build into an app's own shared library that exports ioquay's functions (a Dart
# FFI library: Striso Live's striso_audio): target_link_libraries(<it> PRIVATE ioquay_objects)
add_library(ioquay_objects OBJECT ${_ioq_src})
ioq_setup(ioquay_objects PUBLIC)
target_compile_definitions(ioquay_objects PUBLIC IOQ_EXPORT)

if(IOQ_SHARED)
  add_library(ioquay SHARED ${_ioq_src})
  ioq_setup(ioquay PRIVATE)
  target_compile_definitions(ioquay PRIVATE IOQ_BUILD_SHARED)
endif()

if(IOQ_CHECK)
  enable_testing()
  add_executable(ioquay_check tools/ioquay_check.c)
  set_target_properties(ioquay_check PROPERTIES C_STANDARD 11)
  target_link_libraries(ioquay_check PRIVATE ioquay_static)
  if(MSVC)
    target_compile_definitions(ioquay_check PRIVATE _CRT_SECURE_NO_WARNINGS)
  endif()
  add_test(NAME ioquay.selftest COMMAND ioquay_check --selftest)
  add_test(NAME ioquay.midi COMMAND ioquay_check --midi)
  if(IOQ_MIDI2_FILES)
    add_custom_command(TARGET ioquay_check POST_BUILD COMMAND ${CMAKE_COMMAND} -E copy_if_different ${IOQ_MIDI2_FILES} "$<TARGET_FILE_DIR:ioquay_check>")
  endif()
endif()
