/* SPDX-FileCopyrightText: 2026 Sorbet AI
 * SPDX-License-Identifier: Apache-2.0
 *
 * Plays a quiet 440 Hz tone on the default output, then prints what the stream got.
 *   tone [--null] [seconds]   --null: a null device (silent, real timing), for a machine without audio */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "ioquay.h"
#include "ioquay_util.h"

typedef struct { double phase; } tone_state;

/* On the device's real-time thread: fill the buffer, nothing else (no locks, no allocation). */
static void fill(void* user, float* data, const ioq_block* b) {
    tone_state* t = (tone_state*)user;
    double step = 2.0 * 3.141592653589793 * 440.0 / b->rate;
    for (int32_t i = 0; i < b->frames; i++) {
        float v = 0.1f * (float)sin(t->phase);
        t->phase += step;
        for (int32_t c = 0; c < b->channels; c++) data[i * b->channels + c] = v;
    }
    t->phase = fmod(t->phase, 2.0 * 3.141592653589793);
}

int main(int argc, char** argv) {
    int null = argc > 1 && strcmp(argv[1], "--null") == 0;
    double seconds = argc > 1 + null ? atof(argv[1 + null]) : 1.0;
    int32_t r = ioq_init(null ? IOQ_BACKEND_NULL : IOQ_BACKEND_SYSTEM);
    if (r != IOQ_OK) {
        fprintf(stderr, "no audio system: %s\n", ioq_error_name(r));
        return 1;
    }

    ioq_stream_config c;
    memset(&c, 0, sizeof c); /* the default output, shared, its own rate, 2 channels */
    c.fade_in_ms = 20;
    c.null_device = null;
    tone_state t = {0};
    ioq_callbacks cb = {fill, NULL, NULL, &t};
    ioq_stream* s = ioq_stream_open(&c, &cb);
    if (!s) { /* (a bad argument, no memory, or IOQ_MAX_STREAMS open already) */
        fprintf(stderr, "no stream\n");
        ioq_shutdown();
        return 1;
    }
    ioq_stream_status st;
    ioq_stream_status_get(s, &st);
    if (st.state != IOQ_STREAM_RUNNING) {
        fprintf(stderr, "the output did not open: %s (miniaudio's code %d)\n", ioq_error_name(st.error), st.os_result);
        ioq_stream_close(s);
        ioq_shutdown();
        return 1;
    }
    printf("playing on %s: %d Hz, %d ch, period %d frames\n", st.device_name[0] ? st.device_name : "(null device)",
           st.rate, st.channels, st.period);

    int64_t until = ioq_clock_us() + (int64_t)(seconds * 1e6);
    while (ioq_clock_us() < until) ioq_sleep_ms(50);

    ioq_stream_status_get(s, &st);
    printf("%u callbacks, %u glitches (late %u, slow %u, stalls %u)\n", st.callbacks, st.glitches, st.late, st.slow,
           st.stalls);
    ioq_stream_close(s);
    ioq_shutdown();
    return st.callbacks > 0 ? 0 : 1;
}
