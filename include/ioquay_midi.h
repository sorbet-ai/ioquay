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
 * the device name (WinMM's indices shift on hot-plug), or the MIDI 2.0 endpoint's id; Linux,
 * "client name: port name". A name taken already gets "#2", "#3", ... in enumeration order, the
 * first that is no other input's name or id: no two inputs share an id, on every system. Each id keeps its slot number (ioq_midi_device.slot) while the
 * library stays initialised. An open input stays with its port (WinMM: its device interface; ALSA:
 * its client and port): when one of two same-named devices goes, the other keeps the id it was
 * opened under while open, though the system now enumerates it under the first's. There is no
 * hot-plug notification: ioq_midi_refresh re-enumerates and bumps the generation when the set
 * changed. An open input that disappears is closed and stays listed with present 0 and error
 * IOQ_ERR_MIDI_GONE; when it comes back it is listed again (present 1), closed, still with that
 * error, until the caller opens it again (or closes it, which forgets the error).
 *
 * Times are ioq_clock_us: when the system received the message where it says (CoreMIDI: the
 * packet's time stamp; Windows MIDI Services: the message's), else when the driver handed it over
 * (WinMM: its callback; ALSA: the sequencer thread's read). Every function is safe to call from any
 * thread, except from inside a sink (a sink must not call ioq_midi_*, ioq_midi_current aside: it runs with the delivery lock
 * held).
 */
#ifndef IOQ_MIDI_H
#define IOQ_MIDI_H

#include "ioquay.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Bumped whenever a struct or a function below changes. */
#define IOQ_MIDI_API_VERSION 3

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
    int32_t os_error;   /* the system's code of the last failure (MMRESULT, Windows MIDI Services' HRESULT,
                           OSStatus, ALSA's), 0 none */
    int32_t protocol;   /* 1: MIDI 1.0, 2: MIDI 2.0 UMP */
    char link[256];     /* the physical device: inputs with the same non-empty link are views of one device,
                           and the MIDI 2.0 one (protocol 2), when there is one, carries what every other
                           one does: open it alone (Windows: a MIDI 2.0 endpoint, all its groups, and the
                           WinMM ports Windows MIDI Services makes for it, one per group, by the service's
                           own association; macOS: the sources of one entity). "": none */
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
 * Windows: Windows MIDI Services where it runs; Linux: the sequencer client) under the app's name
 * (63 bytes at most, cut at a character; the first init's name stays for the process on macOS,
 * whose client lives that long), and enumerates once. Opens nothing. Idempotent: IOQ_OK when already initialised, or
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
 * counters and monitor as the device with that id. Both inject functions require an id of 1 to 255 bytes.
 * An id that is no system input makes (or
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
 * when it is full newer events are dropped. Reassigning a slot discards queued events of its old
 * owner. Both kinds of drops are counted in ioq_midi_events_lost. */
IOQ_API int32_t ioq_midi_events(ioq_midi_event* out, int32_t max);
IOQ_API uint32_t ioq_midi_events_lost(void);

#ifdef __cplusplus
}
#endif

#endif
