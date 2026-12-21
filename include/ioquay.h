/* SPDX-FileCopyrightText: 2026 Sorbet AI
 * SPDX-License-Identifier: Apache-2.0
 *
 * ioquay: audio devices for an app, on miniaudio (WASAPI on Windows, Core Audio on macOS, ALSA on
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
 * Errors are IOQ_ERR_* below and IOQ_ERR_MIDI_* (ioquay_midi.h); ioq_error_name names any of them.
 *
 * Every device operation runs on one service thread of this library (COM, Core Audio and ALSA are
 * only ever touched there); calls that open or close wait for it. Every string is UTF-8. Every
 * function is safe to call from any thread, except from inside a stream's callbacks; ioq_init and
 * ioq_shutdown are the app's to order (not at once, and no other call of this file while either
 * runs).
 *
 * What tests drive (fake endpoints, late buffers, a known input, the self-tests) is not in this
 * library: it is in its test build (ioquay_test.h, the ioquay_testing_* targets).
 */
#ifndef IOQ_H
#define IOQ_H

#include <stdint.h>

#include "ioquay_api.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Bumped whenever a struct or a function below changes. */
#define IOQ_API_VERSION 5

/* backends (ioq_init) */
#define IOQ_BACKEND_SYSTEM 0 /* WASAPI, Core Audio, ALSA */
#define IOQ_BACKEND_NULL 1   /* silent devices with real timing (tests): miniaudio's null backend */
/* (On either backend a stream can run on a null device of its own: ioq_stream_config.null_device.) */

/* errors */
#define IOQ_OK 0
#define IOQ_ERR_NO_CONTEXT -1    /* the audio system could not be initialised */
#define IOQ_ERR_NOT_FOUND -2     /* no such device */
#define IOQ_ERR_OPEN -3          /* the device would not open or start: os_result has why */
#define IOQ_ERR_PERMISSION -5    /* macOS: audio input is not allowed for this app */
#define IOQ_ERR_LOST -6          /* the device went away while running */
#define IOQ_ERR_BAD_ARG -10
#define IOQ_ERR_NOT_INITIALISED -11 /* before ioq_init (or after ioq_shutdown) */
/* An error's name as the headers define it ("IOQ_OK", "IOQ_ERR_NOT_FOUND", "IOQ_ERR_MIDI_GONE", ...),
 * for a log or a message; NULL for no such error. */
IOQ_API const char* ioq_error_name(int32_t error);

/* limits */
#define IOQ_MAX_DEVICES 64 /* inputs, and outputs, an enumeration lists (more are left out) */
#define IOQ_MAX_STREAMS 16 /* streams open at once */

/* how a device is connected (ioq_device.bus) */
#define IOQ_BUS_UNKNOWN 0
#define IOQ_BUS_USB 1
#define IOQ_BUS_BLUETOOTH 2 /* classic or LE: adds 200-300 ms */
#define IOQ_BUS_BUILTIN 3
#define IOQ_BUS_HDMI 4      /* HDMI or DisplayPort */
#define IOQ_BUS_VIRTUAL 5   /* aggregate, virtual, AirPlay, remote desktop */
#define IOQ_BUS_THUNDERBOLT 6
#define IOQ_BUS_PCI 7
/* A bus's stable key, lowercase ASCII, for an app to keep: "unknown", "usb", "bluetooth", "builtin",
 * "hdmi", "virtual", "thunderbolt", "pci"; and its text to show: "unknown", "USB", "Bluetooth",
 * "built-in", "HDMI", "virtual", "Thunderbolt", "PCI". NULL for no such bus. */
IOQ_API const char* ioq_bus_name(int32_t bus);
IOQ_API const char* ioq_bus_label(int32_t bus);

/* One device of the last enumeration. Every field 4 bytes wide (no padding). */
typedef struct ioq_device {
    char name[256];          /* NUL terminated */
    char id[256];            /* stable: WASAPI endpoint id, Core Audio UID; ALSA, CARD=<the card's id>,DEV=<n>
                                or a plugin's name ("default", "pipewire"); else the name */
    int32_t capture;         /* 1 an input, 0 an output */
    int32_t is_default;      /* the system's default of its kind */
    int32_t bus;             /* IOQ_BUS_* */
    int32_t usb_vid, usb_pid; /* the USB device it is on (or under), 0 when not known */
    int32_t native_bits;     /* 16, 24, 32 (integer), -32 (float) or 0 (unknown) */
    int32_t native_rate;     /* Hz or 0 */
    int32_t native_channels;
    int32_t period_min, period_default; /* the device's periods, frames (0: unknown; not asked of Bluetooth) */
    int32_t shared_rate;     /* the rate a shared stream runs at (the system mixer's), 0 unknown */
    int32_t exclusive_rate;  /* the rate an exclusive stream runs at (the device's own format), 0 unknown */
} ioq_device;

/* Version (IOQ_API_VERSION), miniaudio's version, the structs' sizes for a binding's layout check. */
IOQ_API int32_t ioq_api_version(void);
IOQ_API const char* ioq_miniaudio_version(void);
IOQ_API int32_t ioq_sizeof(int32_t which); /* 0 ioq_device, 1 ioq_stream_config, 2 ioq_block, 3 ioq_stream_status, 4 ioq_event,
                                              5 ioq_callbacks; 0 for any other */

/* Starts the service thread and the audio system (IOQ_BACKEND_*). Opens no device. IOQ_OK,
 * IOQ_ERR_NO_CONTEXT, or IOQ_ERR_BAD_ARG (no such backend). Again while initialised: IOQ_OK (the
 * backend stays). Before it, the calls below answer IOQ_ERR_NOT_INITIALISED (NULL, 0: none). */
IOQ_API int32_t ioq_init(int32_t backend);
/* Closes every stream (every ioq_stream* is invalid after it), stops the service thread. */
IOQ_API void ioq_shutdown(void);
IOQ_API int32_t ioq_backend(void); /* -1 when not initialised */

/* A fresh device list (on the service thread; returns when it is there). Returns its generation,
 * bumped when the list changed (it carries over ioq_shutdown and ioq_init). */
IOQ_API uint32_t ioq_enumerate(void);
IOQ_API int32_t ioq_device_count(int32_t capture);
IOQ_API int32_t ioq_device_get(int32_t capture, int32_t i, ioq_device* out); /* IOQ_OK, IOQ_ERR_BAD_ARG, IOQ_ERR_NOT_INITIALISED */
/* 1: the system's default output changed since the last call (a stream on "" follows it itself).
 * Windows and macOS: Linux has no watch of the default (ALSA has none), so there it stays 0. */
IOQ_API int32_t ioq_default_changed(void);
/* 1: a device came or went since the last call (Windows and macOS, as above; enumerate again to see
 * which) */
IOQ_API int32_t ioq_devices_changed(void);

/* ---------------------------------------------------------------- streams */

typedef struct ioq_stream_config {
    int32_t capture;          /* 1 an input, 0 an output */
    char device[256];         /* a device's id or exact name; "" the system's default: when that changes to
                                 another device, the stream is opened again on it (IOQ_EV_REOPEN a 4),
                                 also when it is on no device then (it failed, or was lost); Windows
                                 and macOS (see ioq_default_changed) */
    int32_t period;           /* frames: exclusive, the device buffer asked (0: the device's smallest);
                                 shared, the period asked (the system may round it) */
    int32_t exclusive;        /* 1: exclusive mode asked (Windows); the policy may refuse it: excl_result says why */
    int32_t channels;         /* 0: 2 */
    int32_t rate;             /* 0: the device's own */
    int32_t shared_queue;     /* an output in shared mode: periods kept queued at most (WASAPI; 0 the whole buffer) */
    int32_t fade_in_ms;       /* a linear fade in on every open and reopen, 0 none */
    int32_t reopen_on_storm;  /* 1: more than 3 glitches within 1 s open the stream again (at most every 3 s) */
    int32_t keep_running;     /* 1: when the device fails or goes away, the callback keeps being called in
                                 real time without it (state IOQ_STREAM_FAILED) until the stream is closed */
    char learned_device[256]; /* the device learned is for: its id (status.device_id); "" none */
    int32_t learned;          /* the policy's memory for learned_device, from an earlier stream
                                 (status.learned): frames, -1 shared only, 0 nothing. Whichever device
                                 the stream opens on (a stream on "" moves with the default), it starts
                                 with what was learned on that device: this, or what the stream itself
                                 learned there before, else nothing */
    int32_t whole_buffers;    /* 1: a callback per device buffer (miniaudio's noFixedSizedCallback), 0 fixed periods */
    int32_t null_device;      /* 1: a null device (no sound, real timing: an app without a device), whatever the backend */
    int32_t paused;           /* 1: opened, not started: ioq_stream_start starts it (the app sets up what the
                                 callback needs from what opened: its rate, its buffer); every reopen
                                 after that starts it, and keep_running's null device waits for it too */
} ioq_stream_config;

/* One buffer, given to the callback. */
typedef struct ioq_block {
    int64_t host_ns;          /* the callback's start, ioq_clock_ns */
    int64_t frame;            /* the stream's frames before this buffer (0 at each open) */
    int64_t dev_pos, dev_us;  /* output: the device plays frame dev_pos at dev_us (IAudioClock every 8th
                                 callback, Core Audio's presentation time); input: the device position
                                 and capture time of this buffer's first frame (from the device's packet
                                 that holds it). dev_us 0: not known (and always on Linux) */
    int32_t frames;
    int32_t channels;
    int32_t rate;
    int32_t flags;            /* IOQ_BLOCK_* */
    int32_t session;          /* bumped at every open of the stream (frames restart at 0) */
    int32_t reserved;
} ioq_block;

#define IOQ_BLOCK_DISCONTINUITY 1 /* input: the system flagged a gap before a packet that begins in this buffer
                                     (never the session's first packet: nothing is before it) */
#define IOQ_BLOCK_TIME_ERROR 2    /* input: the time of a packet that begins in this buffer is unreliable */
#define IOQ_BLOCK_NO_DEVICE 4     /* the device failed: the callback runs on the library's clock (keep_running) */

/* An output fills `data` (interleaved float, frames x channels); an input reads it. */
typedef void (*ioq_fn)(void* user, float* data, const ioq_block* b);
/* An output's samples after the library's own last stage (the exclusive volume, the fade), before
 * the conversion to the device's format: exactly what the device gets. */
typedef void (*ioq_post_fn)(void* user, const float* data, const ioq_block* b);
/* An input's buffers as the device hands them over (its packets), before they are split into
 * callbacks: their size, IOQ_BLOCK_* flags, device position and capture time (0: not reported).
 * Windows and macOS; Linux (ALSA) reports none: it is never called there. */
typedef void (*ioq_packet_fn)(void* user, int32_t frames, int32_t flags, int64_t dev_pos, int64_t dev_us);

typedef struct ioq_callbacks {
    ioq_fn fn;            /* required */
    ioq_post_fn post;     /* may be NULL */
    ioq_packet_fn packet; /* may be NULL */
    void* user;
} ioq_callbacks;

typedef struct ioq_stream ioq_stream;

/* Opens and starts a stream (on the service thread; returns when it runs or failed). NULL only for
 * a bad argument, no context, IOQ_MAX_STREAMS open already, or no memory; a stream whose device
 * failed is returned in state FAILED (see ioq_stream_status), and with keep_running its callback
 * runs anyway. */
IOQ_API ioq_stream* ioq_stream_open(const ioq_stream_config* c, const ioq_callbacks* cb);
/* Stops and closes it; no callback runs after this returns. */
IOQ_API void ioq_stream_close(ioq_stream* s);
/* Starts a stream opened paused (on the service thread). IOQ_OK (also when it runs already, or runs
 * keep_running's null device), else the error it failed with: its device did not open (the
 * status' error) or did not start (IOQ_ERR_OPEN, os_result: why). */
IOQ_API int32_t ioq_stream_start(ioq_stream* s);
/* 1: an output reads where the device plays (dev_pos / dev_us) at every callback, not every 8th. */
IOQ_API void ioq_stream_measure(ioq_stream* s, int32_t on);

/* stream states */
#define IOQ_STREAM_RUNNING 1
#define IOQ_STREAM_LOST 2   /* was running, stopped by itself (unplugged); closed (keep_running: FAILED) */
#define IOQ_STREAM_FAILED 3 /* could not be opened, or lost with keep_running: the callback runs without a device */
#define IOQ_STREAM_OPENED 4 /* opened paused, not started yet (ioq_stream_start): no callback runs */

/* why exclusive mode was not used (ioq_stream_status.excl_result) */
#define IOQ_EXCL_NONE 0           /* not asked, or exclusive */
#define IOQ_EXCL_NO_VOLUME -1000  /* its system volume could not be read (exclusive would bypass it) */
#define IOQ_EXCL_POLICY -1001     /* the Bluetooth policy: it glitched at every exclusive buffer tried */
#define IOQ_EXCL_NA -1002         /* this system has no exclusive mode */
#define IOQ_EXCL_BUSY -1003       /* another program holds the device (WASAPI: AUDCLNT_E_DEVICE_IN_USE) */
/* any other value: miniaudio's ma_result of the failed exclusive attempt */

/* the policy's note (ioq_stream_status.note): why the buffer is what it is */
#define IOQ_NOTE_NONE 0
#define IOQ_NOTE_BT_FLOOR 1  /* a Bluetooth output: the buffer at least the device's default period */
#define IOQ_NOTE_BT_RAISED 2 /* a Bluetooth output: the buffer raised after glitches */
#define IOQ_NOTE_BT_SHARED 3 /* a Bluetooth output: exclusive glitched up to `tried` frames, playing shared */

/* real-time scheduling of a thread (ioq_stream_status.rt) */
#define IOQ_RT_MMCSS 1         /* the thread is in MMCSS "Pro Audio" (Windows) */
#define IOQ_RT_CRITICAL 2      /* ... at AVRT_PRIORITY_CRITICAL */
#define IOQ_RT_TIME_CRITICAL 4 /* THREAD_PRIORITY_TIME_CRITICAL */
#define IOQ_RT_HAL 8           /* macOS: Core Audio's real-time IO thread */

/* Every field 4 bytes wide (no padding). */
typedef struct ioq_stream_status {
    int32_t state, error, os_result; /* IOQ_STREAM_*, IOQ_ERR_*, miniaudio's code of a failure (ma_result: the
                                        system's own is miniaudio's to map; 0 for this library's own errors) */
    int32_t capture;
    char device_id[256], device_name[256]; /* what opened, as the fields below to stream_latency_us,
                                              and bus; LOST: the device lost. FAILED: "" and 0 (the
                                              timing: keep_running's null device's) */
    int32_t rate, channels, bits, exclusive; /* bits: the device's format, 16, 24, 32, -32 (float) */
    int32_t period;          /* frames per wake-up (exclusive: the device buffer) */
    int32_t buffer;          /* the device buffer, frames */
    int32_t stream_latency;  /* frames the system reports on top (WASAPI stream latency; Core Audio's
                                device + stream latency + safety offset) */
    int32_t period_min, period_default;
    int32_t bus;             /* IOQ_BUS_* of the open device */
    int32_t excl_result;     /* IOQ_EXCL_* */
    int32_t learned;         /* the policy's memory for this device now: frames, -1 shared only, 0 nothing */
    int32_t note, tried;     /* IOQ_NOTE_*, the last exclusive buffer that glitched (frames) */
    float volume;            /* the output volume this library applies: an exclusive output's system volume, 1 else */
    int32_t clock;           /* 1: the output reports where it plays (dev_pos / dev_us) */
    int32_t rt;              /* IOQ_RT_* of the device thread */
    uint32_t callbacks, glitches, late, slow, stalls, failures; /* failures: devices lost while running */
    uint32_t recoveries;     /* times it opened again by itself (each an IOQ_EV_REOPEN) */
    uint32_t discontinuities; /* input: packets the system flagged (IOQ_BLOCK_DISCONTINUITY) */
    uint32_t nominal_us, max_gap_us, recent_gap_us, burst, burst_max; /* burst timing (ioq_timing) */
    float ahead;             /* output: frames from what plays to a callback's first frame (smoothed; 0 unknown) */
    int32_t session;
    int32_t stream_latency_us; /* stream_latency as the system reports it, us (WASAPI: GetStreamLatency to 1 us) */
    uint32_t reserved[3];
} ioq_stream_status;

IOQ_API int32_t ioq_stream_status_get(ioq_stream* s, ioq_stream_status* out); /* IOQ_OK, IOQ_ERR_BAD_ARG, IOQ_ERR_NOT_INITIALISED */

/* ---------------------------------------------------------------- events */

#define IOQ_EV_LATE 1     /* a wake-up later than 1.5 periods + 1 ms after the one before. a: interval us, b: period us */
#define IOQ_EV_SLOW 2     /* a callback took more than 7/8 of the period. a: its us, b: period us */
#define IOQ_EV_STALL 3    /* no wake-up for 200 ms */
#define IOQ_EV_FAILED 4   /* the device failed, would not open, or went away. a: miniaudio's ma_result (0: the
                             error is this library's own), b: IOQ_ERR_* */
#define IOQ_EV_REOPEN 5   /* opened again by itself, logged once it opened (after its IOQ_EV_OPEN; an open
                             that fails logs IOQ_EV_FAILED instead). a: 1 a glitch storm, 2 the policy, 3 at
                             once after its device failed (keep_running), 4 the system's default moved (a
                             stream on ""); b: the policy's learned frames */
#define IOQ_EV_OPEN 6     /* a: buffer frames, b: 1 exclusive, c: rate */
#define IOQ_EV_RT 7       /* a: IOQ_RT_* of the device thread */
#define IOQ_EV_POLICY 8   /* the Bluetooth policy stepped. a: new frames (-1: shared), b: the frames that glitched */

typedef struct ioq_event {
    uint32_t seq;   /* 1, 2, 3, ... */
    int32_t type;   /* IOQ_EV_* */
    int32_t stream; /* the stream's number (ioq_stream_number) */
    int32_t capture;
    int64_t t_us;   /* ioq_clock_us when it happened (a device thread's event: when that thread saw it);
                       seq orders the log as it was drained, so t_us can go back across streams */
    int32_t a, b, c;
    int32_t reserved;
} ioq_event;

/* Up to max events newer than after_seq, oldest first; returns how many. The last 512 are kept.
 * The numbering goes on across ioq_shutdown and ioq_init (a cursor stays valid; the log starts
 * empty), as do the streams' numbers. */
IOQ_API int32_t ioq_events(uint32_t after_seq, ioq_event* out, int32_t max);
IOQ_API uint32_t ioq_events_lost(void);
IOQ_API int32_t ioq_stream_number(ioq_stream* s);

/* ---------------------------------------------------------------- platform */

/* macOS: AVAuthorizationStatus for audio input (0 undetermined, 1 restricted, 2 denied, 3 authorized),
 * -1 elsewhere; ioq_mic_request shows the system prompt (the answer lands in ioq_mic_status). */
IOQ_API int32_t ioq_mic_status(void);
IOQ_API void ioq_mic_request(void);
/* Windows: other programs' active sessions on that output (id or name; "" the default); -1 unknown. */
IOQ_API int32_t ioq_output_sessions_active(const char* device);
/* The service thread's and the process's real-time setup (Windows): IOQ_RT_* of the service
 * thread; 1 while timeBeginPeriod(1) is held (while a stream has a device open, its own or a null
 * one); 1 when the process asked not to be throttled. */
IOQ_API void ioq_rt_info(int32_t* service_rt, int32_t* timer_1ms, int32_t* power_throttling_off);
/* CPU time of the calling thread (us, wraps), for measurements of a callback's thread. Windows
 * counts it in the scheduler's ticks (15.6 ms): differences over seconds, not over a callback. */
IOQ_API uint32_t ioq_thread_cpu_us(void);

/* ---------------------------------------------------------------- the policy, as functions (tests, apps) */

/* WASAPI's IAudioClient3 rule: the smallest engine period min + k * fundamental at least `asked`
 * (or the largest there is, at most max; min when fundamental <= 0). */
IOQ_API int32_t ioq_shared_period(int32_t asked, int32_t fundamental, int32_t min, int32_t max);
/* The exclusive buffer to open with: asked (0: the device's smallest), at least 16 and the device's
 * smallest; a Bluetooth device's at least its default period and what it learned. */
IOQ_API int32_t ioq_exclusive_period(int32_t asked, int32_t period_min, int32_t period_default, int32_t bus, int32_t learned);
/* The bus a device's identifiers name (any case): a device instance id, a devnode's enumerator, the
 * device interface path of a kernel streaming filter, joined in one text. Bluetooth by its bus
 * drivers (BTHENUM: A2DP, BTHHFENUM: hands-free, BTHLE*: LE Audio, BlueALSA), USB ("USB\", "\USB#",
 * USB as the enumerator), built-in (HDAUDIO, INTELAUDIO); else IOQ_BUS_UNKNOWN. */
IOQ_API int32_t ioq_bus_from_text(const char* text);

#ifdef __cplusplus
}
#endif

#endif
