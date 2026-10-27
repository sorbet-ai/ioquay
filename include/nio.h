/* SPDX-FileCopyrightText: 2026 Sorbet AI
 * SPDX-License-Identifier: Apache-2.0
 *
 * native-io: audio devices for an app, on miniaudio (WASAPI on Windows, Core Audio on macOS, ALSA on
 * Linux, and a null backend for tests).
 *
 *   - one enumeration of inputs and outputs: stable ids, how each is connected (its bus), USB IDs,
 *     native formats, device periods;
 *   - streams: an output or an input on a device, shared or exclusive, at a period, with a callback
 *     on the device's real-time thread; the period, exclusive and Bluetooth policy; an exclusive
 *     output's system volume applied as the mixer would; a fade on every (re)open; a post hook with
 *     the exact samples the device gets;
 *   - the glitches each stream has (late wake-ups, slow callbacks, stalls, failures), counted and in
 *     one event log, with the burst timing of its callbacks; a stream reopened on a storm of them;
 *     a stream whose device fails keeps calling its callback in real time without it;
 *   - real-time scheduling (MMCSS "Pro Audio" critical, 1 ms timer, no power throttling on Windows).
 *
 * Every device operation runs on one service thread of this library (COM, Core Audio and ALSA are
 * only ever touched there); calls that open or close wait for it. Every string is UTF-8. Every
 * function is safe to call from any thread, except from inside a stream's callbacks.
 */
#ifndef NIO_H
#define NIO_H

#include <stdint.h>

#include "nio_api.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Bumped whenever a struct or a function below changes. */
#define NIO_API_VERSION 1

/* backends (nio_init) */
#define NIO_BACKEND_SYSTEM 0 /* WASAPI, Core Audio, ALSA */
#define NIO_BACKEND_NULL 1   /* silent devices with real timing (tests): miniaudio's null backend */
/* (On either backend a stream can run on a null device of its own: nio_stream_config.null_device,
 * and the fake endpoint for tests: .fake.) */

/* errors */
#define NIO_OK 0
#define NIO_ERR_NO_CONTEXT -1    /* the audio system could not be initialised */
#define NIO_ERR_NOT_FOUND -2     /* no such device */
#define NIO_ERR_OPEN -3          /* the device would not open or start: os_result has why */
#define NIO_ERR_PERMISSION -5    /* macOS: audio input is not allowed for this app */
#define NIO_ERR_LOST -6          /* the device went away while running */
#define NIO_ERR_BAD_ARG -10
#define NIO_ERR_NOT_INITIALISED -11

/* how a device is connected (nio_device.bus) */
#define NIO_BUS_UNKNOWN 0
#define NIO_BUS_USB 1
#define NIO_BUS_BLUETOOTH 2 /* classic or LE: adds 200-300 ms */
#define NIO_BUS_BUILTIN 3
#define NIO_BUS_HDMI 4      /* HDMI or DisplayPort */
#define NIO_BUS_VIRTUAL 5   /* aggregate, virtual, AirPlay, remote desktop */
#define NIO_BUS_THUNDERBOLT 6
#define NIO_BUS_PCI 7

/* One device of the last enumeration. Every field 4 bytes wide (no padding). */
typedef struct nio_device {
    char name[256];          /* NUL terminated */
    char id[256];            /* stable: WASAPI endpoint id, Core Audio UID, ALSA name; else the name */
    int32_t capture;         /* 1 an input, 0 an output */
    int32_t is_default;      /* the system's default of its kind */
    int32_t bus;             /* NIO_BUS_* */
    int32_t usb_vid, usb_pid; /* the USB device it is on (or under), 0 when not known */
    int32_t native_bits;     /* 16, 24, 32 (integer), -32 (float) or 0 (unknown) */
    int32_t native_rate;     /* Hz or 0 */
    int32_t native_channels;
    int32_t period_min, period_default; /* the device's periods, frames (0: unknown; not asked of Bluetooth) */
    int32_t shared_rate;     /* the rate a shared stream runs at (the system mixer's), 0 unknown */
    int32_t exclusive_rate;  /* the rate an exclusive stream runs at (the device's own format), 0 unknown */
} nio_device;

/* Version (NIO_API_VERSION), miniaudio's version, the structs' sizes for a binding's layout check. */
NIO_API int32_t nio_api_version(void);
NIO_API const char* nio_miniaudio_version(void);
NIO_API int32_t nio_sizeof(int32_t which); /* 0 nio_device, 1 nio_stream_config, 2 nio_block, 3 nio_stream_status, 4 nio_event */

/* Starts the service thread and the audio system (NIO_BACKEND_*). Opens no device. NIO_OK, or
 * NIO_ERR_NO_CONTEXT. Again while initialised: NIO_OK (the backend stays). */
NIO_API int32_t nio_init(int32_t backend);
/* Closes every stream, stops the service thread. */
NIO_API void nio_shutdown(void);
NIO_API int32_t nio_backend(void); /* -1 when not initialised */

/* A fresh device list (on the service thread; returns when it is there). Returns its generation. */
NIO_API uint32_t nio_enumerate(void);
NIO_API int32_t nio_device_count(int32_t capture);
NIO_API int32_t nio_device_get(int32_t capture, int32_t i, nio_device* out); /* NIO_OK or NIO_ERR_BAD_ARG */
/* 1: the system's default output changed since the last call (a stream on "" follows it itself) */
NIO_API int32_t nio_default_changed(void);
/* 1: a device came or went since the last call (Windows, macOS; enumerate again to see which) */
NIO_API int32_t nio_devices_changed(void);

/* ---------------------------------------------------------------- streams */

typedef struct nio_stream_config {
    int32_t capture;          /* 1 an input, 0 an output */
    char device[256];         /* a device's id or exact name; "" the system default (followed when it changes) */
    int32_t period;           /* frames: exclusive, the device buffer asked (0: the device's smallest);
                                 shared, the period asked (the system may round it) */
    int32_t exclusive;        /* 1: exclusive mode asked (Windows); the policy may refuse it: excl_result says why */
    int32_t channels;         /* 0: 2 */
    int32_t rate;             /* 0: the device's own */
    int32_t shared_queue;     /* an output in shared mode: periods kept queued at most (WASAPI; 0 the whole buffer) */
    int32_t fade_in_ms;       /* a linear fade in on every open and reopen, 0 none */
    int32_t reopen_on_storm;  /* 1: more than 3 glitches within 1 s open the stream again (at most every 3 s) */
    int32_t keep_running;     /* 1: when the device fails or goes away, the callback keeps being called in
                                 real time without it (state NIO_STREAM_FAILED) until the stream is closed */
    int32_t learned;          /* the policy's memory for this device from an earlier stream (status.learned):
                                 frames, -1 shared only, 0 nothing */
    int32_t whole_buffers;    /* 1: a callback per device buffer (miniaudio's noFixedSizedCallback), 0 fixed periods */
    int32_t null_device;      /* 1: a null device (no sound, real timing: an app without a device), whatever the backend */
    /* tests: a null device as a fake endpoint: `device` its id ("" "fake-endpoint"), on fake_bus
       (NIO_BUS_*), smallest period 3 ms, default 10 ms, exclusive allowed; fake_wake_us > 0: it
       wakes at most that often (the times on a grid of that step, as a Bluetooth radio's bursts), so
       a shorter period comes late, as WASAPI sees it, on the schedule's own clock (the same glitches
       and policy steps on any machine) */
    int32_t fake, fake_bus, fake_wake_us;
    /* tests: a null or fake output applies this system volume (linear) as an exclusive output's */
    int32_t test_volume_on;
    float test_volume;
    int32_t paused;           /* 1: opened, not started: nio_stream_start starts it (the app sets up what the
                                 callback needs from what opened: its rate, its buffer) */
} nio_stream_config;

/* One buffer, given to the callback. */
typedef struct nio_block {
    int64_t host_ns;          /* the callback's start, nio_clock_ns */
    int64_t frame;            /* the stream's frames before this buffer (0 at each open) */
    int64_t dev_pos, dev_us;  /* output: the device plays frame dev_pos at dev_us (IAudioClock every 8th
                                 callback, Core Audio's presentation time); input: this buffer's device
                                 position and capture time. dev_us 0: not known */
    int32_t frames;
    int32_t channels;
    int32_t rate;
    int32_t flags;            /* NIO_BLOCK_* */
    int32_t session;          /* bumped at every open of the stream (frames restart at 0) */
    int32_t reserved;
} nio_block;

#define NIO_BLOCK_DISCONTINUITY 1 /* input: the system flagged a gap before this buffer */
#define NIO_BLOCK_TIME_ERROR 2    /* input: dev_us is unreliable */
#define NIO_BLOCK_NO_DEVICE 4     /* the device failed: the callback runs on the library's clock (keep_running) */

/* An output fills `data` (interleaved float, frames x channels); an input reads it. */
typedef void (*nio_fn)(void* user, float* data, const nio_block* b);
/* An output's samples after the library's own last stage (the exclusive volume, the fade), before
 * the conversion to the device's format: exactly what the device gets. */
typedef void (*nio_post_fn)(void* user, const float* data, const nio_block* b);
/* An input's buffers as the device hands them over, before they are split into callbacks: their
 * size, NIO_BLOCK_* flags, device position and capture time (0: not reported). */
typedef void (*nio_packet_fn)(void* user, int32_t frames, int32_t flags, int64_t dev_pos, int64_t dev_us);

typedef struct nio_callbacks {
    nio_fn fn;            /* required */
    nio_post_fn post;     /* may be NULL */
    nio_packet_fn packet; /* may be NULL */
    void* user;
} nio_callbacks;

typedef struct nio_stream nio_stream;

/* Opens and starts a stream (on the service thread; returns when it runs or failed). NULL only for
 * a bad argument or no context; a stream whose device failed is returned in state FAILED (see
 * nio_stream_status), and with keep_running its callback runs anyway. */
NIO_API nio_stream* nio_stream_open(const nio_stream_config* c, const nio_callbacks* cb);
/* Stops and closes it; no callback runs after this returns. */
NIO_API void nio_stream_close(nio_stream* s);
/* Starts a stream opened paused (on the service thread). NIO_OK, or NIO_ERR_OPEN (os_result: why). */
NIO_API int32_t nio_stream_start(nio_stream* s);
/* Tests: a null or fake output's test system volume, now (as nio_stream_config.test_volume_on and
 * .test_volume; ramped over the next buffer). */
NIO_API void nio_stream_test_volume(nio_stream* s, int32_t on, float volume);
/* 1: an output reads where the device plays (dev_pos / dev_us) at every callback, not every 8th. */
NIO_API void nio_stream_measure(nio_stream* s, int32_t on);

/* stream states */
#define NIO_STREAM_CLOSED 0
#define NIO_STREAM_RUNNING 1
#define NIO_STREAM_LOST 2   /* was running, stopped by itself (unplugged); closed (keep_running: FAILED) */
#define NIO_STREAM_FAILED 3 /* could not be opened, or lost with keep_running: the callback runs without a device */

/* why exclusive mode was not used (nio_stream_status.excl_result) */
#define NIO_EXCL_NONE 0           /* not asked, or exclusive */
#define NIO_EXCL_BUSY -17         /* another program holds the device (MA_BUSY) */
#define NIO_EXCL_NO_VOLUME -1000  /* its system volume could not be read (exclusive would bypass it) */
#define NIO_EXCL_POLICY -1001     /* the Bluetooth policy: it glitched at every exclusive buffer tried */
#define NIO_EXCL_NA -1002         /* this system has no exclusive mode */
/* any other value: miniaudio's ma_result of the failed exclusive attempt */

/* the policy's note (nio_stream_status.note): why the buffer is what it is */
#define NIO_NOTE_NONE 0
#define NIO_NOTE_BT_FLOOR 1  /* a Bluetooth output: the buffer at least the device's default period */
#define NIO_NOTE_BT_RAISED 2 /* a Bluetooth output: the buffer raised after glitches */
#define NIO_NOTE_BT_SHARED 3 /* a Bluetooth output: exclusive glitched up to `tried` frames, playing shared */

/* real-time scheduling of a thread (nio_stream_status.rt) */
#define NIO_RT_MMCSS 1         /* the thread is in MMCSS "Pro Audio" (Windows) */
#define NIO_RT_CRITICAL 2      /* ... at AVRT_PRIORITY_CRITICAL */
#define NIO_RT_TIME_CRITICAL 4 /* THREAD_PRIORITY_TIME_CRITICAL */
#define NIO_RT_HAL 8           /* macOS: Core Audio's real-time IO thread */

/* Every field 4 bytes wide (no padding). */
typedef struct nio_stream_status {
    int32_t state, error, os_result; /* NIO_STREAM_*, NIO_ERR_*, the system's code of a failure (ma_result) */
    int32_t capture;
    char device_id[256], device_name[256]; /* what opened ("" none) */
    int32_t rate, channels, bits, exclusive; /* bits: the device's format, 16, 24, 32, -32 (float) */
    int32_t period;          /* frames per wake-up (exclusive: the device buffer) */
    int32_t buffer;          /* the device buffer, frames */
    int32_t stream_latency;  /* frames the system reports on top (WASAPI stream latency; Core Audio's
                                device + stream latency + safety offset) */
    int32_t period_min, period_default;
    int32_t bus;             /* NIO_BUS_* of the open device */
    int32_t excl_result;     /* NIO_EXCL_* */
    int32_t learned;         /* the policy's memory for this device now: frames, -1 shared only, 0 nothing */
    int32_t note, tried;     /* NIO_NOTE_*, the last exclusive buffer that glitched (frames) */
    float volume;            /* the output volume this library applies: an exclusive output's system volume, 1 else */
    int32_t clock;           /* 1: the output reports where it plays (dev_pos / dev_us) */
    int32_t rt;              /* NIO_RT_* of the device thread */
    uint32_t callbacks, glitches, late, slow, stalls, failures, recoveries;
    uint32_t discontinuities; /* input: buffers the system flagged (after the first) */
    uint32_t nominal_us, max_gap_us, recent_gap_us, burst, burst_max; /* burst timing (nio_timing) */
    float ahead;             /* output: frames from what plays to a callback's first frame (smoothed; 0 unknown) */
    int32_t session;
    int32_t stream_latency_us; /* stream_latency as the system reports it, us (WASAPI: GetStreamLatency to 1 us) */
    uint32_t reserved[3];
} nio_stream_status;

NIO_API int32_t nio_stream_status_get(nio_stream* s, nio_stream_status* out); /* NIO_OK or NIO_ERR_BAD_ARG */

/* ---------------------------------------------------------------- events */

#define NIO_EV_LATE 1     /* a wake-up later than 1.5 periods + 1 ms after the one before. a: interval us, b: period us */
#define NIO_EV_SLOW 2     /* a callback took more than 7/8 of the period. a: its us, b: period us */
#define NIO_EV_STALL 3    /* no wake-up for 200 ms */
#define NIO_EV_FAILED 4   /* the device failed or went away. a: ma_result */
#define NIO_EV_REOPEN 5   /* opened again by itself. a: 1 a glitch storm, 2 the policy, 3 the device came back */
#define NIO_EV_OPEN 6     /* a: buffer frames, b: 1 exclusive, c: rate */
#define NIO_EV_RT 7       /* a: NIO_RT_* of the device thread */
#define NIO_EV_POLICY 8   /* the Bluetooth policy stepped. a: new frames (-1: shared), b: the frames that glitched */

typedef struct nio_event {
    uint32_t seq;   /* 1, 2, 3, ... */
    int32_t type;   /* NIO_EV_* */
    int32_t stream; /* the stream's number (nio_stream_number) */
    int32_t capture;
    int64_t t_us;   /* nio_clock_us */
    int32_t a, b, c;
    int32_t reserved;
} nio_event;

/* Up to max events newer than after_seq, oldest first; returns how many. The last 512 are kept. */
NIO_API int32_t nio_events(uint32_t after_seq, nio_event* out, int32_t max);
NIO_API uint32_t nio_events_lost(void);
NIO_API int32_t nio_stream_number(nio_stream* s);

/* ---------------------------------------------------------------- platform */

/* macOS: AVAuthorizationStatus for audio input (0 undetermined, 1 restricted, 2 denied, 3 authorized),
 * -1 elsewhere; nio_mic_request shows the system prompt (the answer lands in nio_mic_status). */
NIO_API int32_t nio_mic_status(void);
NIO_API void nio_mic_request(void);
/* Windows: other programs' active sessions on that output (id or name; "" the default); -1 unknown. */
NIO_API int32_t nio_output_sessions_active(const char* device);
/* The service thread's and the process's real-time setup (Windows): NIO_RT_* of the service
 * thread; 1 while timeBeginPeriod(1) is held; 1 when the process asked not to be throttled. */
NIO_API void nio_rt_info(int32_t* service_rt, int32_t* timer_1ms, int32_t* power_throttling_off);
/* CPU time of the calling thread (us, wraps), for measurements of a callback's thread. */
NIO_API uint32_t nio_thread_cpu_us(void);

/* ---------------------------------------------------------------- tests (null devices) */

/* Every every_n-th input callback (and, with output 1, output callback) comes up to max_late_us
 * late (the callback sleeps). 0 off. */
NIO_API void nio_test_jitter(int32_t max_late_us, int32_t every_n, int32_t output);
/* The null input gives a sine of hz at amplitude on every channel instead of silence. hz 0: silence. */
NIO_API void nio_test_input(float hz, float amplitude);

/* Self-tests: the timing, the policy, the event log and sessions on null devices and fake endpoints.
 * Writes a report (lines) into report; returns the failures. Not while the app uses the library. */
NIO_API int32_t nio_selftest(char* report, int32_t report_size);

/* ---------------------------------------------------------------- the policy, as functions (tests, apps) */

/* WASAPI's IAudioClient3 rule: the smallest engine period min + k * fundamental at least `asked`
 * (or the largest there is). */
NIO_API int32_t nio_shared_period(int32_t asked, int32_t fundamental, int32_t min, int32_t max);
/* The exclusive buffer to open with: asked (0: the device's smallest), at least 16 and the device's
 * smallest; a Bluetooth device's at least its default period and what it learned. */
NIO_API int32_t nio_exclusive_period(int32_t asked, int32_t period_min, int32_t period_default, int32_t bus, int32_t learned);
/* The bus a device's identifiers name (any case): a device instance id, a devnode's enumerator, the
 * device interface path of a kernel streaming filter, joined in one text. Bluetooth by its bus
 * drivers (BTHENUM: A2DP, BTHHFENUM: hands-free, BTHLE*: LE Audio, BlueALSA), USB ("USB\", "\USB#",
 * USB as the enumerator), built-in (HDAUDIO, INTELAUDIO); else NIO_BUS_UNKNOWN. */
NIO_API int32_t nio_bus_from_text(const char* text);

#ifdef __cplusplus
}
#endif

#endif
