/* SPDX-FileCopyrightText: 2026 Sorbet AI
 * SPDX-License-Identifier: Apache-2.0
 *
 * Prints every MIDI message from every input, as Universal MIDI Packets.
 *   midi_monitor [seconds]   listens to the system's inputs
 *   midi_monitor --demo      no hardware: feeds a note through a virtual input */
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "ioquay_midi.h"
#include "ioquay_util.h"

/* On the MIDI driver's thread. Printing here is fine for a monitor; a synth would hand the words to
 * its audio thread through a lock-free queue instead. */
static int32_t on_ump(void* user, const uint32_t* words, int32_t n) {
    (void)user;
    int32_t slot = 0;
    int64_t t_us = 0;
    ioq_midi_current(&slot, &t_us);
    printf("slot %d at %" PRId64 " us:", slot, t_us);
    for (int32_t i = 0; i < n; i++) printf(" %08" PRIX32, words[i]);
    printf("\n");
    fflush(stdout);
    return n;
}

int main(int argc, char** argv) {
    int demo = argc > 1 && strcmp(argv[1], "--demo") == 0;
    double seconds = !demo && argc > 1 ? atof(argv[1]) : 10.0;

    /* No MIDI 1.0 sink: MIDI 1.0 inputs reach the UMP sink as MIDI 1.0 in UMP (type 2). */
    ioq_midi_set_sinks(NULL, on_ump, NULL);

    if (demo) {
        const uint8_t note[] = {0x90, 60, 100, 0x80, 60, 0};
        int32_t made = ioq_midi_inject("demo keyboard", note, (int32_t)sizeof note);
        printf("%d messages\n", made);
        ioq_midi_set_sinks(NULL, NULL, NULL);
        ioq_midi_shutdown();
        return made == 2 ? 0 : 1;
    }

    int32_t r = ioq_midi_init("ioquay example");
    if (r != IOQ_OK) {
        fprintf(stderr, "no MIDI system: %s\n", ioq_error_name(r));
        return 1;
    }
    /* The list first (opening refreshes it), one input per device: entries with the same link are
       views of one device, and its MIDI 2.0 entry, when it has one, carries every other's (a MIDI
       2.0 endpoint and its MIDI 1.0 ports, one per group): that one is kept, else the first. */
    static ioq_midi_device list[IOQ_MIDI_MAX];
    int n = 0;
    for (int i = 0; i < ioq_midi_count() && n < IOQ_MIDI_MAX; i++) {
        if (ioq_midi_get(i, &list[n]) != IOQ_OK) continue;
        int seen = -1;
        for (int j = 0; j < n && list[n].link[0] && seen < 0; j++)
            if (strcmp(list[j].link, list[n].link) == 0) seen = j;
        if (seen < 0) n++;
        else if (list[n].protocol == 2 && list[seen].protocol != 2) list[seen] = list[n];
    }
    for (int i = 0; i < n; i++) {
        r = ioq_midi_open(list[i].id);
        if (r == IOQ_OK) printf("listening to %s (%s)\n", list[i].name, list[i].protocol == 2 ? "MIDI 2.0" : "MIDI 1.0");
        else printf("could not open %s: %s\n", list[i].name, ioq_error_name(r));
    }
    int64_t until = ioq_clock_us() + (int64_t)(seconds * 1e6);
    while (ioq_clock_us() < until) ioq_sleep_ms(100);
    ioq_midi_set_sinks(NULL, NULL, NULL);
    ioq_midi_shutdown();
    return 0;
}
