# native-io

(A working name: the library's name is pending.)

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
- real-time scheduling: MMCSS "Pro Audio" at critical priority, a 1 ms timer while a stream is open,
  no power throttling (Windows); Core Audio's real-time IO thread.

`include/nio.h` is the API, `include/nio_util.h` the lock-free pieces (ring, burst timing, event
queue, clock) for an app's own real-time code.

## Build and test

    git submodule update --init
    cmake -S . -B build
    cmake --build build --config Release
    ctest --test-dir build -C Release        # the self-test: null and fake backends only
    build/Release/nio_check --list           # this computer's devices (nothing is opened)

Linux needs `libasound2-dev` for the headers only; ALSA is loaded at run time.

## Tests never open a real device

The self-test runs on miniaudio's null backend (silent devices with real timing) and on the fake
backend: the null backend as an endpoint on a chosen bus that wakes on a grid (`nio_test_endpoint`),
so a Bluetooth radio's late wake-ups and the policy's steps are the same on any machine.

## License

Apache-2.0, Copyright 2026 Sorbet AI. See NOTICE for miniaudio.
