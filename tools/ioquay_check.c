/* SPDX-FileCopyrightText: 2026 Sorbet AI
 * SPDX-License-Identifier: Apache-2.0
 *
 * ioquay_check: ioquay's self-test, and the system's device list (nothing is opened).
 *   ioquay_check --selftest     the self-test on the null and fake backends; exit status: failures
 *   ioquay_check --midi         the MIDI self-test (injected and virtual inputs; the system's listed, none opened)
 *   ioquay_check --list         the system's inputs and outputs: bus, USB IDs, periods, rates
 */
#include "ioquay.h"
#include "ioquay_midi.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char* bus_name(int b) {
    static const char* n[] = {"unknown", "usb", "bluetooth", "builtin", "hdmi", "virtual", "thunderbolt", "pci"};
    return b >= 0 && b < 8 ? n[b] : "?";
}

int main(int argc, char** argv) {
    if (argc >= 2 && strcmp(argv[1], "--selftest") == 0) {
        static char report[1 << 16];
        const int fails = ioq_selftest(report, (int)sizeof(report));
        fputs(report, stdout);
        return fails;
    }
    if (argc >= 2 && strcmp(argv[1], "--midi") == 0) {
        static char report[1 << 16];
        const int fails = ioq_midi_selftest(report, (int)sizeof(report));
        fputs(report, stdout);
        return fails;
    }
    if (argc >= 2 && strcmp(argv[1], "--list") == 0) {
        if (ioq_init(IOQ_BACKEND_SYSTEM) != IOQ_OK) {
            fprintf(stderr, "no audio system\n");
            return 2;
        }
        for (int cap = 1; cap >= 0; cap--) {
            printf("%s:\n", cap ? "inputs" : "outputs");
            for (int i = 0; i < ioq_device_count(cap); i++) {
                ioq_device d;
                if (ioq_device_get(cap, i, &d) != IOQ_OK) continue;
                printf("  %s%s  [%s", d.is_default ? "* " : "  ", d.name, bus_name(d.bus));
                if (d.usb_vid) printf(" %04x:%04x", d.usb_vid, d.usb_pid);
                printf("]  periods %d/%d  shared %d Hz, exclusive %d Hz, native %d bit %d Hz %d ch\n    %s\n", d.period_min, d.period_default, d.shared_rate,
                       d.exclusive_rate, d.native_bits, d.native_rate, d.native_channels, d.id);
            }
        }
        ioq_shutdown();
        return 0;
    }
    fprintf(stderr, "usage: ioquay_check --selftest | --midi | --list\n");
    return 2;
}
