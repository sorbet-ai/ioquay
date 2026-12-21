# SPDX-FileCopyrightText: 2026 Sorbet AI
# SPDX-License-Identifier: Apache-2.0
#
# ioquay: one native audio and MIDI library for an app (C ABI), on Sorbet AI's miniaudio fork
# (third_party/miniaudio, a submodule pinned by commit).
#   ioquay_static   the static library (an app links it into its own binary): ioquay::static
#   ioquay          the shared library (IOQ_SHARED): ioquay::shared
#   ioquay_objects  the objects with ioquay's functions exported, for an app's own shared library
#                   (IOQ_OBJECTS)
#   ioquay_testing_static, ioquay_testing_objects
#                   the test build (IOQ_TEST_BUILD): the same, built with IOQ_TESTING, and the
#                   self-tests: what tests drive (include/ioquay_test.h); an app's tests link these,
#                   the app the others
#   ioquay_check    the self-tests (--selftest, --midi), the system's device list (--list), and the
#                   check that the shipped library has nothing of the test build (--shipped)
#                   (IOQ_CHECK)
#   ctest        the self-tests on the null and fake backends (no real device is opened), and the
#                examples (examples/, a project of their own) built from outside both ways and run
# The options default to ON in ioquay's own build and OFF in a project that adds it
# (add_subdirectory, FetchContent): an app gets ioquay::static and what it asks for. cmake --install
# installs ioquay::static and ioquay::shared, the headers, lib/cmake/ioquay (find_package(ioquay))
# and lib/pkgconfig/ioquay.pc (IOQ_INSTALL).
# What ioquay needs from the system (IOQ_SYSTEM_LIBS) is written once, here: its targets link it, and
# the .pc files carry it to a build that is not CMake's: pkgconfig/<config>/ioquay.pc and
# ioquay_testing.pc in the build folder (a Rust crate's build script: its link libraries, and the
# files that go beside the executable, runtime_dir and runtime_files), and the installed ioquay.pc.
cmake_minimum_required(VERSION 3.16)
project(ioquay LANGUAGES C CXX)
file(STRINGS include/ioquay.h _api REGEX "^#define IOQ_API_VERSION [0-9]+")
string(REGEX REPLACE "^#define IOQ_API_VERSION " "" IOQ_API_VERSION "${_api}")

if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
  set(_top ON)
else()
  set(_top OFF)
endif()
option(IOQ_SHARED "Build the shared library" ${_top})
option(IOQ_OBJECTS "Build ioquay_objects" ${_top})
option(IOQ_TEST_BUILD "Build the test build (ioquay_testing_static, ioquay_testing_objects)" ${_top})
option(IOQ_CHECK "Build ioquay_check and the tests (needs IOQ_TEST_BUILD)" ${_top})
option(IOQ_INSTALL "Install the library, its headers, its CMake package and ioquay.pc" ${_top})
if(IOQ_CHECK AND NOT IOQ_TEST_BUILD)
  message(FATAL_ERROR "ioquay: IOQ_CHECK needs IOQ_TEST_BUILD")
endif()

if(NOT EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/third_party/miniaudio/miniaudio.h")
  message(FATAL_ERROR "ioquay: third_party/miniaudio is empty (a submodule): run git submodule update --init")
endif()

set(_ioq_src src/device.c src/platform.c src/policy.c src/util.c src/midi.c)
set(_ioq_test_src src/selftest.c src/selftest_midi.c)

# Windows: MIDI 2.0 through Windows MIDI Services' SDK (Microsoft's Windows.Devices.Midi2 NuGet
# package, MIT, fetched pinned by its hash): C++/WinRT headers made from its winmd with the Windows
# SDK's cppwinrt.exe; its DLL and .pri, of the architecture built for, go next to the app's exe
# (IOQ_MIDI2_FILES). IOQ_MIDI2=OFF builds without it; with it on, what it needs is required.
option(IOQ_MIDI2 "Windows: MIDI 2.0 through Windows MIDI Services" ON)
set(IOQ_MIDI2_FILES "" CACHE INTERNAL "")
if(WIN32 AND IOQ_MIDI2)
  # the architecture built for (the compiler's target), and this machine's (cppwinrt.exe runs here)
  set(_target_arch "${CMAKE_C_COMPILER_ARCHITECTURE_ID}")
  if(NOT _target_arch)
    set(_target_arch "${CMAKE_SYSTEM_PROCESSOR}")
  endif()
  foreach(_v _target_arch CMAKE_HOST_SYSTEM_PROCESSOR)
    string(TOLOWER "${${_v}}" _a)
    if(_a MATCHES "^(x64|amd64|x86_64)$")
      set(_a x64)
    elseif(_a MATCHES "^(arm64|aarch64)$")
      set(_a arm64)
    else()
      message(FATAL_ERROR "ioquay: Windows MIDI Services has no build for ${_a} (${_v}): configure with -DIOQ_MIDI2=OFF")
    endif()
    set(${_v}_ioq ${_a})
  endforeach()
  set(_arch ${_target_arch_ioq})
  set(_host ${CMAKE_HOST_SYSTEM_PROCESSOR_ioq})

  set(_midi2_ver 0.99.92-preview.11)
  set(_midi2_pkg "${CMAKE_CURRENT_BINARY_DIR}/midi2/Windows.Devices.Midi2.${_midi2_ver}.nupkg")
  set(_midi2_dir "${CMAKE_CURRENT_BINARY_DIR}/midi2/pkg")
  if(NOT EXISTS "${_midi2_dir}/ref/native/Windows.Devices.Midi2.winmd")
    file(DOWNLOAD "https://github.com/microsoft/MIDI/releases/download/inbox-preview-11/Windows.Devices.Midi2.${_midi2_ver}.nupkg" "${_midi2_pkg}"
      EXPECTED_HASH SHA256=13afc6e6da2adac309ab8c174352f46f1c0ebe2d79e65475bd6274defb73df74 STATUS _st)
    list(GET _st 0 _code)
    if(NOT _code EQUAL 0)
      list(GET _st 1 _why)
      message(FATAL_ERROR "ioquay: the Windows MIDI Services SDK package did not download (${_why}): configure with -DIOQ_MIDI2=OFF to build without MIDI 2.0")
    endif()
    file(ARCHIVE_EXTRACT INPUT "${_midi2_pkg}" DESTINATION "${_midi2_dir}")
  endif()
  get_filename_component(_kits "[HKEY_LOCAL_MACHINE\\SOFTWARE\\Microsoft\\Windows Kits\\Installed Roots;KitsRoot10]" ABSOLUTE)
  # the Windows SDK the build compiles against: Visual Studio's generator's, else the developer
  # environment's (vcvars: WindowsSDKVersion, as Ninja and Makefiles compile with it); its own
  # cppwinrt makes the headers, so they match that SDK's winrt headers
  set(_sdk "${CMAKE_VS_WINDOWS_TARGET_PLATFORM_VERSION}")
  if(NOT _sdk)
    string(REGEX REPLACE "[\\/]+$" "" _sdk "$ENV{WindowsSDKVersion}")
  endif()
  if(NOT _sdk)
    message(FATAL_ERROR "ioquay: no Windows SDK in use (no Visual Studio generator, and no WindowsSDKVersion: configure from a developer prompt), or configure with -DIOQ_MIDI2=OFF")
  endif()
  find_program(IOQ_CPPWINRT cppwinrt HINTS "${_kits}/bin/${_sdk}/${_host}" NO_DEFAULT_PATH)
  if(NOT IOQ_CPPWINRT)
    message(FATAL_ERROR "ioquay: the Windows SDK in use (${_sdk}) has no cppwinrt.exe (${_kits}/bin/${_sdk}/${_host}): install it whole, or configure with -DIOQ_MIDI2=OFF")
  endif()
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
  set(IOQ_MIDI2_DIR "${_midi2_dir}/runtimes/win-${_arch}/native")
  set(IOQ_MIDI2_FILES "${IOQ_MIDI2_DIR}/Windows.Devices.Midi2.dll" "${IOQ_MIDI2_DIR}/Windows.Devices.Midi2.pri"
    CACHE INTERNAL "the Windows MIDI Services SDK's files that go next to the exe")
  message(STATUS "ioquay: MIDI 2.0 through Windows MIDI Services (${IOQ_CPPWINRT}, SDK ${_sdk}, ${_arch})")
elseif(WIN32)
  set(IOQ_NO_WMS 1)
  message(STATUS "ioquay: built without MIDI 2.0 (IOQ_MIDI2=OFF)")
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
  target_include_directories(${t} PUBLIC "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>" "$<INSTALL_INTERFACE:include>")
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

# what ioquay needs from the system, as a .pc's Libs (the library is static: they go with it)
set(IOQ_PC_LIBS "")
foreach(l IN LISTS IOQ_SYSTEM_LIBS)
  if(l MATCHES "^-")
    string(APPEND IOQ_PC_LIBS " ${l}")
  else()
    string(APPEND IOQ_PC_LIBS " -l${l}")
  endif()
endforeach()

# pkgconfig/<config>/<name>.pc: the static library <lib> and what it needs from the system
function(ioq_pkgconfig name lib)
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
    CONTENT "libdir=$<TARGET_FILE_DIR:${lib}>\nincludedir=${CMAKE_CURRENT_SOURCE_DIR}/include\n${_runtime}\nName: ${name}\nDescription: ioquay, audio and MIDI I/O\nVersion: ${IOQ_API_VERSION}\nCflags: -I\${includedir} -DIOQ_STATIC\nLibs: -L\${libdir} -l$<TARGET_FILE_BASE_NAME:${lib}>${IOQ_PC_LIBS}\n")
endfunction()

add_library(ioquay_static STATIC ${_ioq_src})
ioq_setup(ioquay_static PUBLIC OFF)
target_compile_definitions(ioquay_static PUBLIC IOQ_STATIC)
set_target_properties(ioquay_static PROPERTIES EXPORT_NAME static)
add_library(ioquay::static ALIAS ioquay_static)
ioq_pkgconfig(ioquay ioquay_static)

# the objects, to build into an app's own shared library that exports ioquay's functions (Striso
# Live's striso_audio): target_link_libraries(<it> PRIVATE ioquay_objects)
if(IOQ_OBJECTS)
  add_library(ioquay_objects OBJECT ${_ioq_src})
  ioq_setup(ioquay_objects PUBLIC OFF)
  target_compile_definitions(ioquay_objects PUBLIC IOQ_EXPORT)
endif()

if(IOQ_SHARED)
  add_library(ioquay SHARED ${_ioq_src})
  ioq_setup(ioquay PRIVATE OFF)
  target_compile_definitions(ioquay PRIVATE IOQ_BUILD_SHARED)
  set_target_properties(ioquay PROPERTIES EXPORT_NAME shared)
  add_library(ioquay::shared ALIAS ioquay)
endif()

# the test build: an app's tests link these instead
if(IOQ_TEST_BUILD)
  add_library(ioquay_testing_static STATIC ${_ioq_src})
  ioq_setup(ioquay_testing_static PUBLIC ON)
  target_compile_definitions(ioquay_testing_static PUBLIC IOQ_STATIC)
  ioq_pkgconfig(ioquay_testing ioquay_testing_static)
  add_library(ioquay_testing_objects OBJECT ${_ioq_src})
  ioq_setup(ioquay_testing_objects PUBLIC ON)
  target_compile_definitions(ioquay_testing_objects PUBLIC IOQ_EXPORT)
endif()

# the install: the shipped libraries, the headers (not ioquay_test.h), the CMake package, ioquay.pc;
# Windows: the Windows MIDI Services SDK's files beside the executables (bin)
if(IOQ_INSTALL)
  include(CMakePackageConfigHelpers)
  set(_targets ioquay_static)
  if(IOQ_SHARED)
    list(APPEND _targets ioquay)
  endif()
  install(TARGETS ${_targets} EXPORT ioquayTargets ARCHIVE DESTINATION lib LIBRARY DESTINATION lib RUNTIME DESTINATION bin)
  install(FILES include/ioquay.h include/ioquay_api.h include/ioquay_midi.h include/ioquay_util.h DESTINATION include)
  install(EXPORT ioquayTargets NAMESPACE ioquay:: DESTINATION lib/cmake/ioquay)
  file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/install/ioquayConfig.cmake"
    "# ioquay's CMake package: ioquay::static (and ioquay::shared when it was built)\ninclude(\"\${CMAKE_CURRENT_LIST_DIR}/ioquayTargets.cmake\")\n")
  write_basic_package_version_file("${CMAKE_CURRENT_BINARY_DIR}/install/ioquayConfigVersion.cmake" VERSION ${IOQ_API_VERSION} COMPATIBILITY ExactVersion)
  install(FILES "${CMAKE_CURRENT_BINARY_DIR}/install/ioquayConfig.cmake" "${CMAKE_CURRENT_BINARY_DIR}/install/ioquayConfigVersion.cmake" DESTINATION lib/cmake/ioquay)
  file(GENERATE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/install/$<CONFIG>/ioquay.pc"
    CONTENT "prefix=\${pcfiledir}/../..\nlibdir=\${prefix}/lib\nincludedir=\${prefix}/include\n\nName: ioquay\nDescription: ioquay, audio and MIDI I/O\nVersion: ${IOQ_API_VERSION}\nCflags: -I\${includedir} -DIOQ_STATIC\nLibs: -L\${libdir} -l$<TARGET_FILE_BASE_NAME:ioquay_static>${IOQ_PC_LIBS}\n")
  install(FILES "${CMAKE_CURRENT_BINARY_DIR}/install/$<CONFIG>/ioquay.pc" DESTINATION lib/pkgconfig)
  if(IOQ_MIDI2_FILES)
    install(FILES ${IOQ_MIDI2_FILES} DESTINATION bin)
  endif()
endif()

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
  add_test(NAME ioquay.error_names COMMAND ${CMAKE_COMMAND} -DSRC=${CMAKE_CURRENT_SOURCE_DIR} -P ${CMAKE_CURRENT_SOURCE_DIR}/tools/error_names.cmake)
  if(IOQ_SHARED)
    add_test(NAME ioquay.shipped COMMAND ioquay_check --shipped "$<TARGET_FILE:ioquay>")
  endif()
  if(IOQ_MIDI2_FILES)
    add_custom_command(TARGET ioquay_check POST_BUILD COMMAND ${CMAKE_COMMAND} -E copy_if_different ${IOQ_MIDI2_FILES} "$<TARGET_FILE_DIR:ioquay_check>")
  endif()
  # the examples, from outside: against this build installed (find_package), and against this
  # source (FetchContent); each built and run (null devices, a virtual MIDI input)
  if(IOQ_INSTALL AND IOQ_SHARED)
    foreach(_from package source)
      add_test(NAME ioquay.examples.${_from} COMMAND ${CMAKE_COMMAND} -DFROM=${_from} -DSRC=${CMAKE_CURRENT_SOURCE_DIR} -DBUILD=${CMAKE_CURRENT_BINARY_DIR}
        -DWORK=${CMAKE_CURRENT_BINARY_DIR}/examples-${_from} -DCONFIG=$<CONFIG> "-DGEN=${CMAKE_GENERATOR}" "-DPLATFORM=${CMAKE_GENERATOR_PLATFORM}" "-DEXE=${CMAKE_EXECUTABLE_SUFFIX}"
        -P ${CMAKE_CURRENT_SOURCE_DIR}/tools/examples.cmake)
    endforeach()
  endif()
endif()
