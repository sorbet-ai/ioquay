# ioquay

One native audio and MIDI library for desktop apps, with a C ABI for Dart FFI and C++ alike:

- one enumeration of inputs and outputs: stable ids, the bus each is on (USB, Bluetooth, built-in,
  HDMI, ...), USB IDs, native formats, device periods, the shared and exclusive rates;
- streams on WASAPI (Windows), Core Audio (macOS) and ALSA (Linux): an output or an input on a
  device, shared or exclusive, at a period, its callback on the device's real-time thread;
- one period, exclusive and Bluetooth policy: exclusive on request, refused when another program
  holds the device or its system volume can't be read; a Bluetooth output's exclusive buffer starts
  at its default period, doubles on its glitches, and plays shared past twice that, what it learned
  reported for the app to keep;
- an exclusive output's system volume applied as the mixer would, a fade on every (re)open, a post
  hook with the exact samples the device gets;
- glitch accounting in one place: late wake-ups, slow callbacks, stalls, failures, the burst timing
  of the callbacks, one event log; a stream reopened on a storm of glitches; a stream whose device
  fails keeps running without it on request;
- MIDI in (`include/ioquay_midi.h`): WinMM and Windows MIDI Services (UMP), CoreMIDI (MIDI 1.0 bytes
  and MIDI 2.0 UMP), the ALSA sequencer; stable ids and slots, hot-plug by refresh; two sinks on the
  driver's thread: MIDI 1.0 as USB-MIDI packets, and UMP (MIDI 2.0 untouched, MIDI 1.0 as type 2
  when no MIDI 1.0 sink is set); injection of virtual inputs for tests; a monitor ring;
- real-time scheduling: MMCSS "Pro Audio" at critical priority, a 1 ms timer while a stream is open,
  no power throttling (Windows); Core Audio's real-time IO thread.

`include/ioquay.h` is the API, `include/ioquay_util.h` the lock-free pieces (ring, burst timing, event
queue, clock) for an app's own real-time code.

## Build and test

    git submodule update --init
    cmake -S . -B build
    cmake --build build --config Release
    ctest --test-dir build -C Release        # the self-test: null and fake backends only
    build/Release/ioquay_check --list           # this computer's devices (nothing is opened)

Before pushing, run `ci/local.sh`: CI's jobs on this commit, here (Windows, a Mac over ssh, Linux in Docker).
`ci/common.sh` and `ci/local_lib.sh` are shared with the other repositories that run their CI this
way: this repository is their source, the others copy them at a pinned commit (`ci/common.sh`).

Linux needs `libasound2-dev` (audio loads ALSA at run time; MIDI links the sequencer). Windows
fetches Microsoft's Windows MIDI Services SDK package (pinned by its hash) at configure time for
MIDI 2.0; its DLL and .pri (`IOQ_MIDI2_FILES`) go next to the app's exe.

## Tests never open a real device

The self-test runs on null devices (miniaudio's null backend: silent, with real timing) and on fake
endpoints: a null device on a chosen bus that wakes on a grid (`ioq_stream_config.fake`,
`fake_bus`, `fake_wake_us`), so a Bluetooth radio's late wake-ups and the policy's steps are the
same on any machine. Any stream can be a null device on either backend (`null_device`), and a
stream can be opened paused and started once the app has set up what its callback needs
(`paused`, `ioq_stream_start`).

## License

Apache-2.0, Copyright 2026 Sorbet AI. See NOTICE for miniaudio.
