#!/usr/bin/env bash
# Job "build" of .github/workflows/ci.yml, on Windows, macOS and Linux alike: configure, build and
# self-test (ctest: the null and fake backends; no real audio device is opened, MIDI inputs are
# listed, not opened) in build/, Release, with CMake's default generator (Windows: Visual Studio,
# MSVC; macOS and Linux: Makefiles, the system's cc).
# Then ci/local_lib_test.sh: the local runs' library (ci/local_lib.sh), shared with the other
# repositories, with two runs at once.
# Usage: ci/build.sh            JOBS: builds and tests at once (default: the CPU count)
. "$(dirname "$0")/lib.sh"
need cmake ctest
windows=0
case "$(uname -s)" in
MINGW* | MSYS* | CYGWIN*)
  windows=1
  vswhere="/c/Program Files (x86)/Microsoft Visual Studio/Installer/vswhere.exe"
  [ -x "$vswhere" ] && [ -n "$("$vswhere" -latest -products '*' -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath)" ] || {
    echo "ci: no Visual Studio with the C++ tools (MSVC x64)" >&2
    if [ -n "${GITHUB_ACTIONS:-}" ]; then echo "::error::no Visual Studio with the C++ tools (MSVC x64)"; fi
    exit 127
  }
  ;;
*) need cc c++ make ;;
esac
cmake --version | head -n 1
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
if [ "$windows" = 1 ] && ! grep -q '^IOQ_MIDI2_FILES:INTERNAL=.' build/CMakeCache.txt; then
  # cppwinrt.exe (the Windows SDK) or Windows MIDI Services' package missing: CMake only warns
  echo "ci: configured without MIDI 2.0 (Windows MIDI Services): see CMake's warning above" >&2
  if [ -n "${GITHUB_ACTIONS:-}" ]; then echo "::error::configured without MIDI 2.0 (no cppwinrt.exe or no Windows MIDI Services package)"; fi
  exit 1
fi
cmake --build build --config Release --parallel "$jobs"
ctest --test-dir build -C Release --output-on-failure --parallel "$jobs"
ci/local_lib_test.sh
