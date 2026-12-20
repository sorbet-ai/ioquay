# SPDX-FileCopyrightText: 2026 Sorbet AI
# SPDX-License-Identifier: Apache-2.0
#
# ioquay: one native audio and MIDI library for an app (C ABI), on Sorbet AI's miniaudio fork
# (third_party/miniaudio, a submodule pinned by commit).
#   ioquay_static   the static library (an app links it into its own binary)
#   ioquay_objects  the objects with ioquay's functions exported, for an app's own shared library
#   ioquay          the shared library
#   ioquay_testing_static, ioquay_testing_objects
#                   the test build: the same, built with IOQ_TESTING, and the self-tests: what tests
#                   drive (include/ioquay_test.h); an app's tests link these, the app the others
#   ioquay_check    the self-tests (--selftest, --midi), the system's device list (--list), and the
#                   check that the shipped library has nothing of the test build (--shipped)
#   ctest        the self-tests on the null and fake backends (no real device is opened)
# What ioquay needs from the system (IOQ_SYSTEM_LIBS) is written once, here: its targets link it, and
# pkgconfig/<config>/ioquay.pc and ioquay_testing.pc in the build folder carry it to a build that is
# not CMake's (a Rust crate's build script: its link libraries, and the files that go beside the
# executable, runtime_dir and runtime_files).
cmake_minimum_required(VERSION 3.16)
project(ioquay LANGUAGES C CXX)
file(STRINGS include/ioquay.h _api REGEX "^#define IOQ_API_VERSION [0-9]+")
string(REGEX REPLACE "^#define IOQ_API_VERSION " "" IOQ_API_VERSION "${_api}")

option(IOQ_SHARED "Build the shared library" ON)
option(IOQ_CHECK "Build ioquay_check and its test" ON)

set(_ioq_src src/device.c src/platform.c src/policy.c src/util.c src/midi.c)
set(_ioq_test_src src/selftest.c src/selftest_midi.c)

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
    set(IOQ_MIDI2_DIR "${_midi2_dir}/runtimes/win-x64/native")
    set(IOQ_MIDI2_FILES "${IOQ_MIDI2_DIR}/Windows.Devices.Midi2.dll" "${IOQ_MIDI2_DIR}/Windows.Devices.Midi2.pri"
      CACHE INTERNAL "the Windows MIDI Services SDK's files that go next to the exe")
    message(STATUS "ioquay: MIDI 2.0 through Windows MIDI Services (${IOQ_CPPWINRT}, SDK ${_sdk})")
  else()
    set(IOQ_NO_WMS 1)
    message(WARNING "ioquay: no cppwinrt.exe or no Windows MIDI Services SDK: built without MIDI 2.0")
  endif()
endif()

# what ioquay needs from the system, linked by every target and written into ioquay.pc: library
# names (-l<name>) and macOS frameworks (-framework <name>)
if(WIN32)
  set(IOQ_SYSTEM_LIBS cfgmgr32 ole32 shell32 winmm user32 advapi32)
  if(NOT IOQ_NO_WMS)
    list(APPEND IOQ_SYSTEM_LIBS windowsapp)
  endif()
elseif(APPLE)
  set(IOQ_SYSTEM_LIBS "-framework CoreFoundation" "-framework CoreAudio" "-framework AudioToolbox" "-framework AVFoundation" "-framework CoreMIDI" objc)
else()
  find_package(ALSA REQUIRED) # (the sequencer, for MIDI; audio loads ALSA at run time)
  set(IOQ_SYSTEM_LIBS asound pthread dl m)
endif()

# a target of ioquay's sources (vis: how it passes the system libraries on); testing: the test build
function(ioq_setup t vis testing)
  set_target_properties(${t} PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON C_VISIBILITY_PRESET hidden POSITION_INDEPENDENT_CODE ON)
  target_include_directories(${t} PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
  target_include_directories(${t} PRIVATE src "${CMAKE_CURRENT_SOURCE_DIR}/third_party/miniaudio")
  target_link_libraries(${t} ${vis} ${IOQ_SYSTEM_LIBS})
  if(testing)
    target_sources(${t} PRIVATE ${_ioq_test_src})
    target_compile_definitions(${t} PRIVATE IOQ_TESTING)
  endif()
  if(WIN32)
    target_compile_definitions(${t} PRIVATE _CRT_SECURE_NO_WARNINGS)
    if(MSVC)
      target_compile_options(${t} PRIVATE /W3 /utf-8)
    else()
      target_compile_options(${t} PRIVATE -Wall -Wno-unused-parameter -Wno-unused-function)
    endif()
    if(IOQ_NO_WMS)
      target_compile_definitions(${t} PRIVATE IOQ_NO_WMS)
    else()
      target_include_directories(${t} PRIVATE "${IOQ_MIDI2_GEN}")
    endif()
  elseif(APPLE)
    target_compile_options(${t} PRIVATE -Wall -Wextra -Wno-unused-parameter -Wno-unused-function)
  else()
    target_compile_options(${t} PRIVATE -Wall -Wextra -Wno-unused-parameter -Wno-unused-function)
    target_compile_definitions(${t} PRIVATE IOQ_ALSA_SEQ)
  endif()
endfunction()

# pkgconfig/<config>/<name>.pc: the static library <lib> and what it needs from the system
function(ioq_pkgconfig name lib)
  set(_private "")
  foreach(l IN LISTS IOQ_SYSTEM_LIBS)
    if(l MATCHES "^-")
      string(APPEND _private " ${l}")
    else()
      string(APPEND _private " -l${l}")
    endif()
  endforeach()
  set(_runtime "")
  if(IOQ_MIDI2_FILES)
    set(_names "")
    foreach(f IN LISTS IOQ_MIDI2_FILES)
      get_filename_component(_n "${f}" NAME)
      list(APPEND _names "${_n}")
    endforeach()
    string(REPLACE ";" " " _names "${_names}")
    set(_runtime "runtime_dir=${IOQ_MIDI2_DIR}\nruntime_files=${_names}\n")
  endif()
  file(GENERATE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/pkgconfig/$<CONFIG>/${name}.pc"
    CONTENT "libdir=$<TARGET_FILE_DIR:${lib}>\nincludedir=${CMAKE_CURRENT_SOURCE_DIR}/include\n${_runtime}\nName: ${name}\nDescription: ioquay, audio and MIDI I/O\nVersion: ${IOQ_API_VERSION}\nCflags: -I\${includedir} -DIOQ_STATIC\nLibs: -L\${libdir} -l$<TARGET_FILE_BASE_NAME:${lib}>\nLibs.private:${_private}\n")
endfunction()

add_library(ioquay_static STATIC ${_ioq_src})
ioq_setup(ioquay_static PUBLIC OFF)
target_compile_definitions(ioquay_static PUBLIC IOQ_STATIC)
ioq_pkgconfig(ioquay ioquay_static)

# the objects, to build into an app's own shared library that exports ioquay's functions (Striso
# Live's striso_audio): target_link_libraries(<it> PRIVATE ioquay_objects)
add_library(ioquay_objects OBJECT ${_ioq_src})
ioq_setup(ioquay_objects PUBLIC OFF)
target_compile_definitions(ioquay_objects PUBLIC IOQ_EXPORT)

if(IOQ_SHARED)
  add_library(ioquay SHARED ${_ioq_src})
  ioq_setup(ioquay PRIVATE OFF)
  target_compile_definitions(ioquay PRIVATE IOQ_BUILD_SHARED)
endif()

# the test build: an app's tests link these instead
add_library(ioquay_testing_static STATIC ${_ioq_src})
ioq_setup(ioquay_testing_static PUBLIC ON)
target_compile_definitions(ioquay_testing_static PUBLIC IOQ_STATIC)
ioq_pkgconfig(ioquay_testing ioquay_testing_static)
add_library(ioquay_testing_objects OBJECT ${_ioq_src})
ioq_setup(ioquay_testing_objects PUBLIC ON)
target_compile_definitions(ioquay_testing_objects PUBLIC IOQ_EXPORT)

if(IOQ_CHECK)
  enable_testing()
  # the names of ioquay_test.h's functions, which --shipped looks for in the shipped library
  file(STRINGS include/ioquay_test.h _decls REGEX "^IOQ_API ")
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/include/ioquay_test.h")
  set(_names "")
  foreach(_d IN LISTS _decls)
    string(REGEX MATCH "(ioq_[a-z0-9_]+)\\(" _m "${_d}")
    list(APPEND _names "\"${CMAKE_MATCH_1}\"")
  endforeach()
  list(JOIN _names ", " _names)
  file(GENERATE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/check/ioquay_test_api.h"
    CONTENT "/* ioquay_test.h's functions (CMakeLists.txt writes it) */\nstatic const char* const test_api[] = {${_names}};\n")
  add_executable(ioquay_check tools/ioquay_check.c)
  set_target_properties(ioquay_check PROPERTIES C_STANDARD 11)
  target_include_directories(ioquay_check PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/check")
  target_link_libraries(ioquay_check PRIVATE ioquay_testing_static)
  if(MSVC)
    target_compile_definitions(ioquay_check PRIVATE _CRT_SECURE_NO_WARNINGS)
  endif()
  add_test(NAME ioquay.selftest COMMAND ioquay_check --selftest)
  add_test(NAME ioquay.midi COMMAND ioquay_check --midi)
  if(IOQ_SHARED)
    add_test(NAME ioquay.shipped COMMAND ioquay_check --shipped "$<TARGET_FILE:ioquay>")
  endif()
  if(IOQ_MIDI2_FILES)
    add_custom_command(TARGET ioquay_check POST_BUILD COMMAND ${CMAKE_COMMAND} -E copy_if_different ${IOQ_MIDI2_FILES} "$<TARGET_FILE_DIR:ioquay_check>")
  endif()
endif()
