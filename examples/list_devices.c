/* SPDX-FileCopyrightText: 2026 Sorbet AI
 * SPDX-License-Identifier: Apache-2.0
 *
 * Lists this computer's audio outputs and inputs: how each is connected, its native format and
 * periods. Opens nothing.   list_devices [--null] */
#include <stdio.h>
#include <string.h>
#include "ioquay.h"

int main(int argc, char** argv) {
    int null = argc > 1 && strcmp(argv[1], "--null") == 0;
    int32_t r = ioq_init(null ? IOQ_BACKEND_NULL : IOQ_BACKEND_SYSTEM);
    if (r != IOQ_OK) {
        fprintf(stderr, "no audio system: %s\n", ioq_error_name(r));
        return 1;
    }
    ioq_enumerate();
    for (int capture = 0; capture <= 1; capture++) {
        int n = ioq_device_count(capture);
        printf("%s: %d\n", capture ? "inputs" : "outputs", n);
        for (int i = 0; i < n; i++) {
            ioq_device d;
            if (ioq_device_get(capture, i, &d) != IOQ_OK) continue;
            printf("  %s%s (%s) %d Hz, %d ch, period %d..%d frames\n", d.is_default ? "* " : "  ", d.name,
                   ioq_bus_label(d.bus), d.native_rate, d.native_channels, d.period_min, d.period_default);
        }
    }
    ioq_shutdown();
    return 0;
}
