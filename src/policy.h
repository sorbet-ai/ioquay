/* SPDX-FileCopyrightText: 2026 Sorbet AI
 * SPDX-License-Identifier: Apache-2.0
 *
 * The period, exclusive and Bluetooth policy of a stream's device.
 *   A wired or USB device plays the exclusive buffer asked for (at least 16 frames and its smallest
 *   period; the device aligns it).
 *   A Bluetooth device delivers its wake-ups in the radio's bursts (about 20 ms apart), which a small
 *   exclusive buffer can't ride. Its buffer starts at the device's default period at least;
 *   IOQ_POLICY_GLITCHES glitches within IOQ_POLICY_WINDOW_NS double it; past twice the default period
 *   (shared mode's own buffering: a period queued by the app and one in the mixer) shared mode plays
 *   as soon and through the mixer, so it plays shared, and says so. What it learned is reported per
 *   device for the app to keep, and passed back, with the device's id, when a stream opens (0:
 *   measure again).
 *   A stream keeps what it learned per device (the last IOQ_POLICY_DEVICES), so one on the default
 *   that moves away and back takes it up again.
 */
#ifndef IOQ_POLICY_H
#define IOQ_POLICY_H

#include <stdint.h>

#define IOQ_POLICY_GLITCHES 2
#define IOQ_POLICY_WINDOW_NS 30000000000ll /* 30 s */
#define IOQ_POLICY_DEVICES 8

#define IOQ_POLICY_NONE 0
#define IOQ_POLICY_STEP_UP 1
#define IOQ_POLICY_SHARED 2

typedef struct ioq_policy {
    char id[256];
    int bus;
    int learned, ceiling, tried;
    int64_t t[IOQ_POLICY_GLITCHES];
    int n;
    struct {
        char id[256];
        int learned;
    } kept[IOQ_POLICY_DEVICES]; /* the Bluetooth devices left (and the app's), what was learned on each */
    int kept_n;
} ioq_policy;

/* What an earlier stream learned on device id (frames, -1 shared only, 0 nothing; id "" none): a
 * new policy's memory, as if it had learned it there itself. */
void ioq_policy_learned(ioq_policy* p, const char* id, int learned);
/* A stream about to open on a device: the same device again keeps what was learned; another one
 * takes what was learned on it before (ioq_policy_learned, or by this policy), else nothing. */
void ioq_policy_device(ioq_policy* p, const char* id, int bus);
/* The exclusive buffer to open with (frames): asked (0: the device's smallest), its smallest and
 * default periods. */
int ioq_policy_frames(ioq_policy* p, int asked, int dev_min, int dev_default);
int ioq_policy_shared_only(const ioq_policy* p);
/* A glitch of the device at t (ns) in an exclusive stream of frames: IOQ_POLICY_* */
int ioq_policy_glitch(ioq_policy* p, int64_t t_ns, int frames);
/* IOQ_NOTE_*: why the buffer is what it is (exclusive asked) */
int ioq_policy_note(const ioq_policy* p, int exclusive_wanted);

#endif
