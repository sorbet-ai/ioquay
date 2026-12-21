# ioquay

One native audio and MIDI library for desktop apps, with a C ABI (Rust, C, C++ alike):

- one enumeration of inputs and outputs: stable ids, the bus each is on (USB, Bluetooth, built-in,
  HDMI, ...), USB IDs, native formats, device periods, the shared and exclusive rates;
- streams on WASAPI (Windows), Core Audio (macOS) and ALSA (Linux): an output or an input on a
  device, shared or exclusive, at a period, its callback on the device's real-time thread;
- one period, exclusive and Bluetooth policy: exclusive on request, refused when another program
  holds the device or its system volume can't be read; a Bluetooth output's exclusive buffer starts
  at its default period, doubles on its glitches, and plays shared past twice that, what it learned
  reported per device for the app to keep and give back;
- an exclusive output's system volume applied as the mixer would, a fade on every (re)open, a post
  hook with the exact samples the device gets;
- glitch accounting in one place: late wake-ups, slow callbacks, stalls, failures, the burst timing
  of the callbacks, one event log; a stream reopened on a storm of glitches; a stream whose device
  fails keeps running without it on request;
- MIDI in (`include/ioquay_midi.h`): WinMM and Windows MIDI Services (UMP), CoreMIDI (MIDI 1.0 bytes
  and MIDI 2.0 UMP), the ALSA sequencer; stable ids and slots, hot-plug by refresh; two sinks on the
  driver's thread: MIDI 1.0 as USB-MIDI packets, and UMP (MIDI 2.0 untouched, MIDI 1.0 as type 2
  when no MIDI 1.0 sink is set); injection of virtual inputs; a monitor ring;
- real-time scheduling: MMCSS "Pro Audio" at critical priority, a 1 ms timer while a stream is open,
  no power throttling (Windows); Core Audio's real-time IO thread.

`include/ioquay.h` is the API, `include/ioquay_util.h` the lock-free pieces (ring, burst timing, event
queue, clock) for an app's own real-time code.

## The library and its test build

An app ships `ioquay_static`, `ioquay_objects` (built into its own shared library, which exports
ioquay's functions) or the shared `ioquay`. Its tests link the test build instead,
`ioquay_testing_static` or `ioquay_testing_objects`: the same sources built with `IOQ_TESTING`, and
the self-tests, with what tests drive (`include/ioquay_test.h`): fake endpoints, a test volume, late
buffers and a known input on null devices, MIDI sinks that record, a MIDI 2.0 source to send into.
The structs are the same in both. The shipped library has none of it (`ioquay_check --shipped`
checks the shared library's exports).

A build that is not CMake's (a Rust crate's build script) takes what the library needs from the
system from `pkgconfig/<config>/ioquay.pc` (or `ioquay_testing.pc`) in the build folder: `Libs`
(the static library, then the system's libraries it needs), and on Windows `runtime_dir` and
`runtime_files`, the Windows MIDI Services SDK's files that go beside the executable.

## Using it from another project

- CMake, from the source: `FetchContent_Declare(ioquay GIT_REPOSITORY https://github.com/sorbet-ai/ioquay.git
  GIT_TAG <commit> GIT_SUBMODULES_RECURSE TRUE)`, `FetchContent_MakeAvailable(ioquay)`, then link
  `ioquay::static`. A project that adds ioquay builds only what it links: the options `IOQ_SHARED`,
  `IOQ_OBJECTS`, `IOQ_TEST_BUILD` (the test build), `IOQ_CHECK` and `IOQ_INSTALL` are on in ioquay's
  own build and off in another's.
- CMake, installed: `cmake --install build --prefix <dir>` puts `ioquay::static` (and
  `ioquay::shared`), the headers and `lib/cmake/ioquay` there: `find_package(ioquay 5 CONFIG
  REQUIRED)` with `CMAKE_PREFIX_PATH=<dir>`. `lib/pkgconfig/ioquay.pc` is for other builds; on
  Windows the Windows MIDI Services SDK's files are in `bin`, to go beside the app's executable.
- `examples/` is such a project, written from outside with the public API only: `list_devices`,
  `tone`, `midi_monitor`. The tests build it both ways and run it (`ioquay.examples.package`,
  `ioquay.examples.source`).

## Build and test

    git submodule update --init
    cmake -S . -B build
    cmake --build build --config Release
    ctest --test-dir build -C Release        # the self-tests (null and fake backends only), the shipped library's exports, the examples
    build/Release/ioquay_check --list           # this computer's devices (nothing is opened); build/ioquay_check
                                                # with a single-configuration generator (Makefiles, Ninja)

Before pushing, run `ci/local.sh`: CI's jobs on this commit, here (Windows, a Mac over ssh, Linux in Docker).
Jobs from every repository's runs take turns through one queue per machine, a lane each, so runs at once don't slow each other down
(run by run, each run's longest job first); to stop a run, stop its `ci/local.sh` (never a job by a pattern): its jobs, their containers and its Mac jobs end with it.
`ci/local.sh --affected [<base>]` runs only the jobs whose inputs changed since `<base>` (default: upstream main), for iterating.
`ci/common.sh` and `ci/local_lib.sh` are shared with the other repositories that run their CI this
way: this repository is their source, the others copy them at a pinned commit (`ci/common.sh`);
`ci/local_lib_test.sh` (the `lib` jobs, which run only when `ci/` changes) checks the library with two runs at once.

Linux needs `libasound2-dev` (audio loads ALSA at run time; MIDI links the sequencer). Windows
fetches Microsoft's Windows MIDI Services SDK package (pinned by its hash) at configure time for
MIDI 2.0, and makes its C++/WinRT headers with the Windows SDK's cppwinrt.exe; its DLL and .pri, of
the architecture built for (x64, ARM64; `IOQ_MIDI2_FILES`), go next to the app's exe. Without either
the configure stops; `-DIOQ_MIDI2=OFF` builds without MIDI 2.0.

## Tests never open a real device

The self-test runs on null devices (miniaudio's null backend: silent, with real timing) and on fake
endpoints: a null device on a chosen bus that wakes on a grid (`ioq_test_stream_open` with
`ioq_test_stream.fake`, `bus`, `wake_us`), so a Bluetooth radio's late wake-ups and the policy's
steps are the same on any machine. Any stream can be a null device on either backend
(`null_device`), and a stream can be opened paused and started once the app has set up what its
callback needs (`paused`, `ioq_stream_start`).

## License

Apache-2.0, Copyright 2026 Sorbet AI. See NOTICE for miniaudio.
