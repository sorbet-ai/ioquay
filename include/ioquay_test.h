/* SPDX-FileCopyrightText: 2026 Sorbet AI
 * SPDX-License-Identifier: Apache-2.0
 *
 * ioquay's test build: what tests drive, and the self-tests. Only the ioquay_testing_* targets
 * have these functions (they are ioquay built with IOQ_TESTING); the library an app ships has none
 * of them. The structs of ioquay.h and ioquay_midi.h are the same in both builds.
 *
 *   - fake endpoints: an output on a null device described as a device of a chosen bus, waking on a
 *     grid, so a Bluetooth radio's late wake-ups and the policy's steps are the same on any machine;
 *   - a test system volume on a null or fake output, applied as an exclusive output's;
 *   - late buffers on null devices, a known sine as the null input;
 *   - MIDI sinks that record what they get, and a MIDI 2.0 source of the system to send into;
 *   - the self-tests (ioquay_check --selftest, --midi).
 */
#ifndef IOQ_TEST_H
#define IOQ_TEST_H

#include "ioquay.h"
#include "ioquay_midi.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---------------------------------------------------------------- streams */

/* A stream's test setup (ioq_test_stream_open). All zeros: none. */
typedef struct ioq_test_stream {
    /* 1: an output on a fake endpoint: a null device whose id is the config's `device` ("":
       "fake-endpoint"), on `bus` (IOQ_BUS_*), smallest period 3 ms, default 10 ms, exclusive
       allowed (the policy applies); wake_us > 0: it wakes at most that often (its buffers' times on
       a grid of that step, as a Bluetooth radio's bursts), so a shorter period comes late, as
       WASAPI sees it, on the schedule's own clock (the same glitches and policy steps on any
       machine) */
    int32_t fake, bus, wake_us;
    /* 1: a null or fake output applies `volume` (linear) as an exclusive output's system volume */
    int32_t volume_on;
    float volume;
} ioq_test_stream;

/* ioq_stream_open with a test setup (t NULL: none). */
IOQ_API ioq_stream* ioq_test_stream_open(const ioq_stream_config* c, const ioq_callbacks* cb, const ioq_test_stream* t);
/* A null or fake output's test system volume, as ioq_test_stream.volume_on and .volume (on the
 * service thread, then ramped over the next buffer). */
IOQ_API void ioq_test_stream_volume(ioq_stream* s, int32_t on, float volume);
/* The system's default output as fake endpoints see it: a fake output opened on "" is this id
 * ("fake-endpoint" at ioq_init; "": there is none, the open fails IOQ_ERR_NOT_FOUND), and a call is
 * the default changing to it, as the system's watch reports it: a stream on "" follows it (on the
 * service thread; returns once it is set). */
IOQ_API void ioq_test_default_output(const char* id);
/* The stream's device fails, as when it is unplugged (its stopped notification); storm 1: a glitch
 * storm asked for a reopen just before. (On the service thread; the stream's upkeep sees it next.) */
IOQ_API void ioq_test_stream_fail(ioq_stream* s, int32_t storm);

/* Null devices (IOQ_BACKEND_NULL): every every_n-th buffer of an input (and, with output 1, of an
 * output) comes late_us late (rounded to milliseconds): the device thread sleeps before the
 * buffer's first callback, so the whole buffer (the callbacks a wake-up delivers at once) is late,
 * as when a real device wakes late. late_us or every_n 0: off. */
IOQ_API void ioq_test_late_buffers(int32_t late_us, int32_t every_n, int32_t output);
/* The null input gives a sine of hz at amplitude on every channel instead of silence. hz 0: silence. */
IOQ_API void ioq_test_input(float hz, float amplitude);
/* The service thread's passes since ioq_init (each time it woke): it sleeps while no stream runs. */
IOQ_API uint32_t ioq_test_service_passes(void);

/* The self-test: the timing, the policy, the event log and sessions on null devices and fake
 * endpoints. Writes a report (lines) into report; returns the failures. Not while the app uses the
 * library. */
IOQ_API int32_t ioq_selftest(char* report, int32_t report_size);

/* ---------------------------------------------------------------- MIDI */

/* Sinks that record what they get (up to 64 KB each; ioq_test_midi_sink takes a call all or none,
 * as a board's receiver does: 0 when it does not fit; the ump one drops the rest). The _read
 * functions take up to max recorded bytes / words (oldest first) and return how many. */
IOQ_API int32_t ioq_test_midi_sink(void* user, const uint8_t* packets, int32_t n);
IOQ_API int32_t ioq_test_midi_sink_read(uint8_t* out, int32_t max);
IOQ_API int32_t ioq_test_ump_sink(void* user, const uint32_t* words, int32_t n);
IOQ_API int32_t ioq_test_ump_sink_read(uint32_t* out, int32_t max);
/* A fake system's MIDI inputs instead of the system's (n < 0: the system's again): ioq_midi_refresh
 * lists them by their ids (as a system that names its own, CoreMIDI's or an endpoint's; id "": as
 * WinMM's and ALSA's, the id made from the name, "#2" and all) and keys (the port behind the id: an
 * open input stays with its port); opening one opens nothing. Works without ioq_midi_init. */
typedef struct ioq_test_midi_port {
    char id[256], name[256], key[256];
} ioq_test_midi_port;
IOQ_API void ioq_test_midi_system(const ioq_test_midi_port* ports, int32_t n);
/* A MIDI 2.0 source of the system that this process sends into: macOS, a CoreMIDI virtual source
 * of protocol 2.0; Windows, Windows MIDI Services' diagnostic loopback (A sends, B is listed as the
 * input). ioq_test_ump_source writes the id of the input that receives it (open that) and returns
 * IOQ_OK, or an error when the system has none; ioq_test_ump_send sends whole UMP words through it. */
IOQ_API int32_t ioq_test_ump_source(char* id_out, int32_t max);
IOQ_API int32_t ioq_test_ump_send(const uint32_t* words, int32_t n);

/* The MIDI self-test: the parser, injection through the sinks and the monitor, a sink swap while
 * another thread injects, listing the system's inputs (enumeration only: nothing is opened).
 * Returns the failures; the report as ioq_selftest's. */
IOQ_API int32_t ioq_midi_selftest(char* report, int32_t report_size);

#ifdef __cplusplus
}
#endif

#endif
