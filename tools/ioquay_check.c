/* SPDX-FileCopyrightText: 2026 Sorbet AI
 * SPDX-License-Identifier: Apache-2.0
 *
 * ioquay_check: ioquay's self-tests (it is built on the test build), the system's device list
 * (nothing is opened), and the check that a shipped library has nothing of the test build.
 *   ioquay_check --selftest     the self-test on the null and fake backends; exit status: failures
 *   ioquay_check --midi         the MIDI self-test (injected and virtual inputs; the system's listed, none opened)
 *   ioquay_check --list         the system's inputs and outputs: bus, USB IDs, periods, rates
 *   ioquay_check --shipped LIB  the shared library LIB exports ioquay's API and none of ioquay_test.h
 */
#include "ioquay_test.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if defined(_WIN32)
#include <windows.h>
#else
#include <dlfcn.h>
#endif

/* ioquay_test.h's functions: none may be in a shipped library */
static const char* const test_api[] = {"ioq_test_stream_open", "ioq_test_stream_volume", "ioq_test_late_buffers", "ioq_test_input", "ioq_selftest",
                                       "ioq_test_midi_sink", "ioq_test_midi_sink_read", "ioq_test_ump_sink", "ioq_test_ump_sink_read",
                                       "ioq_test_ump_source", "ioq_test_ump_send", "ioq_midi_selftest", "ioq_test_default_output", "ioq_test_stream_fail", "ioq_test_midi_system"};

static int shipped(const char* path) {
#if defined(_WIN32)
    HMODULE lib = LoadLibraryA(path);
#define SYM(n) ((void*)GetProcAddress(lib, n))
#else
    void* lib = dlopen(path, RTLD_NOW | RTLD_LOCAL);
#define SYM(n) dlsym(lib, n)
#endif
    if (!lib) {
        fprintf(stderr, "%s: could not be loaded\n", path);
        return 2;
    }
    int fails = 0;
    if (!SYM("ioq_init") || !SYM("ioq_stream_open") || !SYM("ioq_midi_init")) {
        printf("FAIL  ioquay's API is not exported\n");
        fails++;
    }
    for (size_t i = 0; i < sizeof(test_api) / sizeof(test_api[0]); i++) {
        if (SYM(test_api[i])) {
            printf("FAIL  %s is in the shipped library\n", test_api[i]);
            fails++;
        }
    }
    printf("%s: %s\n", path, fails ? "has test functions or misses its API" : "ioquay's API, nothing of the test build");
    return fails;
}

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
    if (argc >= 3 && strcmp(argv[1], "--shipped") == 0) return shipped(argv[2]);
    fprintf(stderr, "usage: ioquay_check --selftest | --midi | --list | --shipped LIB\n");
    return 2;
}
