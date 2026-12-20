/* SPDX-FileCopyrightText: 2026 Sorbet AI
 * SPDX-License-Identifier: Apache-2.0
 *
 * ioquay's MIDI input: every MIDI or MPE controller the system sees, its messages on the MIDI
 * driver's own thread to the app's sinks. No mapping on that path.
 *
 *   Windows  WinMM: midiInOpen with CALLBACK_FUNCTION; the callback runs on WinMM's thread.
 *            MIDI 2.0: Windows MIDI Services (midi_wms.cpp): its UMP-native endpoints, the
 *            service's callback thread delivering.
 *   macOS    CoreMIDI: one client and two input ports (MIDI 1.0 bytes; MIDI 2.0 UMP, protocol 2.0),
 *            created on a thread of this library that runs a CFRunLoop (so the source list stays
 *            current without the caller's run loop); the read procs run on CoreMIDI's own
 *            high-priority thread. A source whose protocol is MIDI 2.0 (kMIDIPropertyProtocolID) is
 *            connected to the UMP port, every other one to the byte port.
 *   Linux    the ALSA sequencer: one client with an input port, subscribed to the readable ports
 *            opened; its events on a thread of this library.
 *
 * Two sinks (ioq_midi_set_sinks), under one delivery lock:
 *   midi1  MIDI 1.0 inputs' channel messages as 4-byte USB-MIDI event packets: byte 0 = cable << 4 |
 *          CIN (cable 0; CIN 0x8..0xE from the status nibble), then the status and data bytes,
 *          padded with 0 (program change and channel pressure have one data byte);
 *   ump    MIDI 2.0 inputs' Universal MIDI Packets, 32-bit words, whole packets as the system gives
 *          them, untouched; and MIDI 1.0 inputs' messages as MIDI 1.0 in UMP (type 2, group 0)
 *          when no midi1 sink is set.
 * Only channel messages pass a MIDI 1.0 input: system common and real-time (clock F8, active
 * sensing FE, ...) are dropped, and so is SysEx (with every data byte inside it). Running status is
 * expanded; real-time bytes between a status and its data do not disturb it. A note-on with
 * velocity 0 passes unchanged. Inside a sink, ioq_midi_current says which input and when.
 *
 * Devices are kept by a stable id: macOS, the source's kMIDIPropertyUniqueID in decimal; Windows,
 * the device name, with "#2", "#3", ... appended for duplicates in enumeration order (WinMM's
 * indices shift on hot-plug), or the MIDI 2.0 endpoint's id; Linux, "client name: port name". Each
 * id keeps its slot number (ioq_midi_device.slot) while the library stays initialised. There is no
 * hot-plug notification: ioq_midi_refresh re-enumerates and bumps the generation when the set
 * changed. An open input that disappears is closed and stays listed with present 0 and error
 * IOQ_ERR_MIDI_GONE; when it comes back it is listed again (present 1), closed, still with that
 * error, until the caller opens it again (or closes it, which forgets the error).
 *
 * Times are ioq_clock_us. Every function is safe to call from any thread, except from inside a
 * sink (a sink must not call ioq_midi_*, ioq_midi_current aside: it runs with the delivery lock
 * held).
 */
#ifndef IOQ_MIDI_H
#define IOQ_MIDI_H

#include "ioquay.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Bumped whenever a struct or a function below changes. */
#define IOQ_MIDI_API_VERSION 2

/* errors (besides IOQ_OK, IOQ_ERR_NOT_FOUND, IOQ_ERR_BAD_ARG, IOQ_ERR_NOT_INITIALISED of ioquay.h) */
#define IOQ_ERR_MIDI_IN_USE -20 /* Windows: another program has that input open (MMSYSERR_ALLOCATED) */
#define IOQ_ERR_MIDI_OPEN -21   /* the system would not open or start it: os_error has its code */
#define IOQ_ERR_MIDI_GONE -22   /* it was open and disappeared (unplugged) */
#define IOQ_ERR_MIDI_SYSTEM -23 /* the MIDI system could not be set up (a client or port could not be made) */
#define IOQ_ERR_MIDI_FULL -24   /* no free slot (64 ids at most) */

#define IOQ_MIDI_MAX 64    /* devices (ids) the library keeps at once */
#define IOQ_MIDI_RING 4096 /* monitor events kept until read */

/* One input of the list. 808 bytes, no implicit padding. */
typedef struct ioq_midi_device {
    char name[256];     /* NUL terminated (Windows: WinMM's name, at most 31 characters) */
    char id[256];       /* stable id (see above) */
    int32_t open;       /* 1: open and started (a virtual device: always) */
    int32_t error;      /* IOQ_OK, or what happened last: IOQ_ERR_MIDI_IN_USE, _OPEN, _GONE */
    uint32_t messages;  /* messages it produced since its slot was made (wraps) */
    int32_t slot;       /* stable while the library is initialised */
    int64_t last_us;    /* ioq_clock_us of its last message, 0: none yet */
    int32_t present;    /* 1: the system lists it now (virtual: 1) */
    int32_t is_virtual; /* 1: made by ioq_midi_inject, no system port */
    int32_t os_error;   /* the system's code of the last failure (MMRESULT, OSStatus, ALSA's), 0 none */
    int32_t protocol;   /* 1: MIDI 1.0, 2: MIDI 2.0 UMP */
    char link[256];     /* the physical device: two inputs with the same non-empty link are two views of one
                           port (Windows: a MIDI 2.0 endpoint and the WinMM port Windows MIDI Services makes
                           for it, by the service's own association; macOS: the source's entity). "": none */
} ioq_midi_device;

/* One message that went to a sink (or would have: the monitor records them with no sink set too).
 * 16 bytes. */
typedef struct ioq_midi_event {
    int64_t t_us;     /* ioq_clock_us when the driver (or ioq_midi_inject) delivered it */
    int32_t device;   /* the device's slot */
    uint8_t len;      /* 2 or 3; 4: a UMP packet (MIDI 2.0 input): its first word's status and two data bytes */
    uint8_t bytes[3]; /* status, data (unused bytes 0) */
} ioq_midi_event;

IOQ_API int32_t ioq_midi_api_version(void);
IOQ_API int32_t ioq_midi_sizeof_device(void);
IOQ_API int32_t ioq_midi_sizeof_event(void);

/* Sets up the system's MIDI (macOS: the client, its input ports and their run-loop thread;
 * Windows: Windows MIDI Services where it runs; Linux: the sequencer client) under the app's name,
 * and enumerates once. Opens nothing. Idempotent: IOQ_OK when already initialised, or
 * IOQ_ERR_MIDI_SYSTEM. Independent of ioq_init (the audio). */
IOQ_API int32_t ioq_midi_init(const char* client_name);

/* Closes every input, clears the sinks, forgets every device (virtual ones too), empties the
 * monitor. */
IOQ_API void ioq_midi_shutdown(void);

/* Re-enumerates the system's inputs now (a few system calls, nothing is opened). Closes an open
 * input that disappeared (error IOQ_ERR_MIDI_GONE). Returns the list generation, bumped whenever
 * the listed devices (ids, names, present) changed. Without ioq_midi_init: only the virtual
 * devices, the generation unchanged. */
IOQ_API uint32_t ioq_midi_refresh(void);

/* The list of the last refresh: the system's inputs in enumeration order, then inputs gone while
 * open, then virtual devices. */
IOQ_API int32_t ioq_midi_count(void);
IOQ_API int32_t ioq_midi_get(int32_t i, ioq_midi_device* out); /* IOQ_OK or IOQ_ERR_BAD_ARG */

/* Opens and starts that input (it refreshes first, so a WinMM index is current). IOQ_OK (also when
 * it is open already), IOQ_ERR_NOT_FOUND, IOQ_ERR_MIDI_IN_USE, IOQ_ERR_MIDI_OPEN, or
 * IOQ_ERR_NOT_INITIALISED. */
IOQ_API int32_t ioq_midi_open(const char* id);
/* Stops and closes it; no message of it reaches a sink after this returns. A virtual device, or one
 * that is gone, is forgotten. IOQ_OK or IOQ_ERR_NOT_FOUND. */
IOQ_API int32_t ioq_midi_close(const char* id);
IOQ_API void ioq_midi_close_all(void);

/* The sinks, called on the driver's thread, one call per batch the driver delivered (WinMM: one
 * message; CoreMIDI: up to a packet list). midi1 takes all n bytes or none, as sv_midi_write does: 0
 * for n > 0 is "not taken" (the receiver's room is full, e.g. the board's unsent MIDI). The packets
 * are then written again every millisecond while it drains, for up to IOQ_MIDI_SINK_WAIT_MS (the
 * input waits meanwhile, the delivery lock let go of between tries); only past that are they lost
 * (ioq_midi_sink_lost counts them), never a part of a batch. ump's return value is ignored.
 * Either may be NULL: then the messages are counted and monitored (and a MIDI 1.0 input's go to
 * ump as type 2 when only midi1 is NULL). ioq_midi_set_sinks returns only when no call to the
 * previous sinks is still running (it takes the delivery lock, which every sink call holds), so
 * the caller can destroy the previous user right after. Works without ioq_midi_init. */
typedef int32_t (*ioq_midi1_fn)(void* user, const uint8_t* packets, int32_t n); /* n bytes, a multiple of 4 */
typedef int32_t (*ioq_ump_fn)(void* user, const uint32_t* words, int32_t n);    /* n words of whole packets */
IOQ_API void ioq_midi_set_sinks(ioq_midi1_fn midi1, ioq_ump_fn ump, void* user);
#define IOQ_MIDI_SINK_WAIT_MS 500
/* Packets the midi1 sink never took in IOQ_MIDI_SINK_WAIT_MS, since the start. */
IOQ_API uint32_t ioq_midi_sink_lost(void);
/* Inside a sink call: the input's slot and the delivery's time (ioq_clock_us). 0 elsewhere. */
IOQ_API int32_t ioq_midi_current(int32_t* slot, int64_t* t_us);

/* Feeds raw MIDI bytes (any mix: running status, real-time, SysEx) through the same parser, sinks,
 * counters and monitor as the device with that id. An id that is no system input makes (or
 * reuses) a virtual device of that id: listed with is_virtual 1, always open, needing no system
 * port and no ioq_midi_init (tests, a fake controller). Returns the channel messages produced, or
 * IOQ_ERR_BAD_ARG / IOQ_ERR_MIDI_FULL. Bytes to a closed system input are dropped (0). */
IOQ_API int32_t ioq_midi_inject(const char* id, const uint8_t* bytes, int32_t n);
/* Feeds UMP words, untouched, to the ump sink as the MIDI 2.0 input with that id; an id that is no
 * system input makes a virtual MIDI 2.0 device (protocol 2). Returns the packets counted, or
 * IOQ_ERR_BAD_ARG (also when the words do not end on a whole packet) / IOQ_ERR_MIDI_FULL. */
IOQ_API int32_t ioq_midi_inject_ump(const char* id, const uint32_t* words, int32_t n);
/* Windows: what Windows MIDI Services said (empty: it is there), so the app can tell why there is
 * no MIDI 2.0; other systems: "". */
IOQ_API int32_t ioq_midi2_status(char* out, int32_t max);

/* Takes up to max monitor events, oldest first; returns how many. The ring keeps IOQ_MIDI_RING;
 * when it is full newer events are dropped (counted in ioq_midi_events_lost) until it is read. */
IOQ_API int32_t ioq_midi_events(ioq_midi_event* out, int32_t max);
IOQ_API uint32_t ioq_midi_events_lost(void);

/* Tests: sinks that record what they get (up to 64 KB each; ioq_midi_test_sink takes a call all or
 * none, as sv_midi_write: 0 when it does not fit, the ump one drops the rest); their addresses
 * are the symbols' (dart:ffi: lib.lookup('ioq_midi_test_sink').address). The _read functions take
 * up to max recorded bytes / words (oldest first) and return how many. */
IOQ_API int32_t ioq_midi_test_sink(void* user, const uint8_t* packets, int32_t n);
IOQ_API int32_t ioq_midi_test_sink_read(uint8_t* out, int32_t max);
IOQ_API int32_t ioq_midi_test_ump_sink(void* user, const uint32_t* words, int32_t n);
IOQ_API int32_t ioq_midi_test_ump_sink_read(uint32_t* out, int32_t max);
/* Tests, MIDI 2.0: a MIDI 2.0 source of the system that this process sends into: macOS, a CoreMIDI
 * virtual source of protocol 2.0; Windows, Windows MIDI Services' diagnostic loopback (A sends, B
 * is listed as the input). ioq_midi_test_ump_source writes the id of the input that receives it
 * (open that) and returns IOQ_OK, or an error when the system has none; ioq_midi_test_ump_send
 * sends whole UMP words through it. */
IOQ_API int32_t ioq_midi_test_ump_source(char* id_out, int32_t max);
IOQ_API int32_t ioq_midi_test_ump_send(const uint32_t* words, int32_t n);

/* The MIDI self-test: the parser, injection through the sinks and the monitor, a sink swap while
 * another thread injects, listing the system's inputs (enumeration only: nothing is opened).
 * Returns the failures; the report as ioq_selftest's. */
IOQ_API int32_t ioq_midi_selftest(char* report, int32_t report_size);

#ifdef __cplusplus
}
#endif

#endif
