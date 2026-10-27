/* SPDX-FileCopyrightText: 2026 Sorbet AI
 * SPDX-License-Identifier: Apache-2.0
 *
 * nio_selftest: the timing, the ring, the event queue and the policy on a simulated clock, then
 * sessions on the null and fake backends (no real device is ever opened); nio_midi_selftest, the MIDI
 * layer's (selftest_midi.c). */
#include "nio.h"
#include "nio_midi.h"
#include "nio_util.h"
#include "midi_internal.h"
#include "policy.h"

#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static char* g_rep;
static int g_cap, g_len, g_fail;

static void say(const char* fmt, ...) {
    char line[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    int n = (int)strlen(line);
    while (n > 0 && line[n - 1] == '\n') line[--n] = 0;
    if (g_rep && g_len + n + 2 < g_cap) {
        memcpy(g_rep + g_len, line, (size_t)n);
        g_len += n;
        g_rep[g_len++] = '\n';
        g_rep[g_len] = 0;
    }
}

static void check(int ok, const char* what) {
    if (!ok) g_fail++;
    say("%s %s", ok ? "ok  " : "FAIL", what);
}

/* ---------------------------------------------------------------- pure parts */

static void test_ring(void) {
    nio_ring r;
    check(nio_ring_init(&r, 100) == 0 && r.cap == 128, "ring: a power of two at least the size");
    float in[2 * 200], out[2 * 200];
    for (int i = 0; i < 400; i++) in[i] = (float)i;
    check(nio_ring_write(&r, in, 100) == 100 && nio_ring_fill(&r) == 100, "ring: writes and fills");
    check(nio_ring_read(&r, out, 60) == 60 && out[119] == 119.0f, "ring: reads in order");
    check(nio_ring_write(&r, in, 200) == 88, "ring: a full ring takes what fits");
    nio_ring_skip(&r, 1000);
    check(nio_ring_fill(&r) == 0, "ring: skip empties");
    nio_ring_free(&r);
}

static void test_evq(void) {
    static nio_evq q;
    memset(&q, 0, sizeof(q));
    for (int i = 0; i < NIO_EVQ + 5; i++) nio_evq_push(&q, i, (uint32_t)i, i, 0, 0);
    nio_evq_item it;
    int n = 0, inorder = 1;
    while (nio_evq_pop(&q, &it)) {
        if (it.type != n) inorder = 0;
        n++;
    }
    check(n == NIO_EVQ && inorder && q.lost == 5, "event queue: holds 64 in order, counts the rest lost");
}

static void test_timing(void) {
    nio_timing t;
    memset(&t, 0, sizeof(t));
    t.preroll = 1;
    uint32_t now = 1000;
    /* a preroll burst (3 periods at once), then a 10 ms device that delivers ten 1 ms packets */
    nio_timing_cb(&t, 480, now);
    nio_timing_cb(&t, 480, now + 100);
    nio_timing_cb(&t, 480, now + 200);
    for (int b = 1; b <= 50; b++)
        for (int k = 0; k < 10; k++) nio_timing_cb(&t, 48, now + (uint32_t)b * 10000u + (uint32_t)k * 50u);
    check(t.st_nominal_us >= 9900 && t.st_nominal_us <= 10100, "timing: the burst interval, not the packets'");
    check(t.st_burst == 480, "timing: the burst size");
    check(t.bursts == 49, "timing: the preroll counts for nothing");
    nio_timing_cb(&t, 48, now + 51u * 10000u + 25000u); /* a late one */
    check(t.max_gap_us >= 34000, "timing: the largest interval");
}

static void test_policy(void) {
    nio_policy p;
    memset(&p, 0, sizeof(p));
    nio_policy_device(&p, "wired", NIO_BUS_USB, 0);
    check(nio_policy_frames(&p, 256, 144, 480) == 256, "policy: a wired device plays the buffer asked");
    check(nio_policy_frames(&p, 0, 144, 480) == 144, "policy: 0 asks the device's smallest");
    check(nio_policy_frames(&p, 64, 144, 480) == 144, "policy: at least the device's smallest");
    check(nio_policy_glitch(&p, 0, 256) == NIO_POLICY_NONE && nio_policy_glitch(&p, 1, 256) == NIO_POLICY_NONE, "policy: a wired device's glitches change nothing");
    nio_policy_device(&p, "bt", NIO_BUS_BLUETOOTH, 0);
    check(nio_policy_frames(&p, 128, 144, 480) == 480, "policy: Bluetooth starts at the default period");
    check(nio_policy_note(&p, 1) == NIO_NOTE_BT_FLOOR && nio_policy_note(&p, 0) == NIO_NOTE_NONE, "policy: Bluetooth's note");
    const int64_t s = 1000000000ll;
    check(nio_policy_glitch(&p, 1 * s, 480) == NIO_POLICY_NONE, "policy: one glitch is not enough");
    check(nio_policy_glitch(&p, 40 * s, 480) == NIO_POLICY_NONE, "policy: two glitches 39 s apart are not either");
    check(nio_policy_glitch(&p, 45 * s, 480) == NIO_POLICY_STEP_UP && p.learned == 960, "policy: two in 30 s double the buffer");
    check(nio_policy_frames(&p, 128, 144, 480) == 960 && nio_policy_note(&p, 1) == NIO_NOTE_BT_RAISED, "policy: the raised buffer");
    nio_policy_glitch(&p, 50 * s, 960);
    check(nio_policy_glitch(&p, 51 * s, 960) == NIO_POLICY_SHARED && nio_policy_shared_only(&p) && p.tried == 960,
          "policy: past twice the default period it plays shared");
    check(nio_policy_note(&p, 1) == NIO_NOTE_BT_SHARED, "policy: and says so");
    nio_policy_device(&p, "bt", NIO_BUS_BLUETOOTH, 0);
    check(nio_policy_shared_only(&p), "policy: the same device keeps what it learned");
    nio_policy_device(&p, "bt2", NIO_BUS_BLUETOOTH, 960);
    check(!nio_policy_shared_only(&p) && nio_policy_frames(&p, 128, 144, 480) == 960, "policy: another device takes what the app kept for it");
    check(nio_exclusive_period(128, 144, 480, NIO_BUS_BLUETOOTH, -1) == 480 && nio_exclusive_period(0, 0, 0, NIO_BUS_USB, 0) == 16,
          "policy: nio_exclusive_period");
    /* IAudioClient3: the smallest min + k * fundamental at least the period asked */
    check(nio_shared_period(128, 48, 48, 480) == 144, "shared period: 128 asked, 1 ms steps: 144");
    check(nio_shared_period(128, 32, 128, 480) == 128, "shared period: the minimum when it is enough");
    check(nio_shared_period(1000, 48, 48, 480) == 480, "shared period: the largest there is");
    check(nio_shared_period(128, 0, 96, 480) == 96, "shared period: no fundamental, the minimum");
    check(nio_bus_from_text("BTHENUM|{2}.\\\\?\\bthenum#{0000110b-0000-1000-8000-00805f9b34fb}_localmfg&0002#7&1a2b3c4d&0&001122334455_c00000000#{6994ad04-93ef-11d0-a3cc-00a0c9223196}\\src") == NIO_BUS_BLUETOOTH &&
          nio_bus_from_text("|{2}.\\\\?\\bthhfenum#bthhfpaudio#8&2b8a0b4&0&97#{6994ad04-93ef-11d0-a3cc-00a0c9223196}\\singlelinewaveout") == NIO_BUS_BLUETOOTH &&
          nio_bus_from_text("BTHLEDevice|") == NIO_BUS_BLUETOOTH &&
          nio_bus_from_text("USB|{2}.\\\\?\\usb#vid_1235&pid_8211&mi_00#9&1c2b3d4&0&0000#{6994ad04-93ef-11d0-a3cc-00a0c9223196}\\speaker") == NIO_BUS_USB &&
          nio_bus_from_text("HDAUDIO|{2}.\\\\?\\hdaudio#func_01&ven_10ec&dev_0257#4&2fd1ab66&0&0001#{6994ad04-93ef-11d0-a3cc-00a0c9223196}\\elineoutwave") == NIO_BUS_BUILTIN &&
          nio_bus_from_text("USB\\VID_F055&PID_57C0\\5&1") == NIO_BUS_USB &&
          nio_bus_from_text("bluealsa:DEV=00:11:22:33:44:55") == NIO_BUS_BLUETOOTH &&
          nio_bus_from_text("|") == NIO_BUS_UNKNOWN,
          "bus: Bluetooth (A2DP, hands-free, LE, BlueALSA), USB and built-in told apart by their bus drivers' names");
}

/* ---------------------------------------------------------------- sessions */

typedef struct {
    double phase;
    int64_t frames;
    int32_t sessions, bad_post, channels;
    float last_fn[2 * 4096];
    volatile uint32_t post_calls, fn_calls, mismatch, fade_ok, flags;
    float first_post[64];
    int32_t got_first;
    float expect_gain;
} out_probe;

static void out_fn(void* user, float* data, const nio_block* b) {
    out_probe* p = (out_probe*)user;
    const double step = 2 * 3.14159265358979323846 * 440.0 / b->rate;
    for (int i = 0; i < b->frames; i++) {
        const float v = (float)(0.25 * sin(p->phase));
        p->phase += step;
        for (int c = 0; c < b->channels; c++) data[i * b->channels + c] = v;
    }
    if (b->frames * b->channels <= (int)(sizeof(p->last_fn) / sizeof(float))) memcpy(p->last_fn, data, sizeof(float) * (size_t)(b->frames * b->channels));
    p->channels = b->channels;
    p->flags |= (uint32_t)b->flags;
    nio_inc(&p->fn_calls);
}

static void out_post(void* user, const float* data, const nio_block* b) {
    out_probe* p = (out_probe*)user;
    if (!p->got_first && b->frames >= 32) {
        memcpy(p->first_post, data, sizeof(float) * 64);
        p->got_first = 1;
    } else if (p->got_first && b->frames * b->channels <= (int)(sizeof(p->last_fn) / sizeof(float))) {
        for (int i = 0; i < b->frames * b->channels; i++)
            if (data[i] != p->last_fn[i] * p->expect_gain) {
                nio_inc(&p->mismatch);
                break;
            }
    }
    nio_inc(&p->post_calls);
}

typedef struct {
    double phase;
    volatile uint32_t calls, bad;
} in_probe;

static void in_fn(void* user, float* data, const nio_block* b) {
    in_probe* p = (in_probe*)user;
    const double step = 2 * 3.14159265358979323846 * 1000.0 / b->rate;
    for (int i = 0; i < b->frames; i++) {
        const float v = (float)(0.5 * sin(p->phase));
        p->phase += step;
        if (p->phase > 6.283185307179586) p->phase -= 6.283185307179586;
        if (fabsf(data[i * b->channels] - v) > 1e-6f) p->bad++;
    }
    nio_inc(&p->calls);
}

static nio_stream_config out_config(int period, int exclusive) {
    nio_stream_config c;
    memset(&c, 0, sizeof(c));
    c.period = period;
    c.exclusive = exclusive;
    c.whole_buffers = 1;
    return c;
}

static void test_null_session(void) {
    check(nio_init(NIO_BACKEND_NULL) == NIO_OK && nio_backend() == NIO_BACKEND_NULL, "null: init");
    check(nio_enumerate() > 0 && nio_device_count(0) >= 1 && nio_device_count(1) >= 1, "null: its devices are listed");
    nio_device d;
    check(nio_device_get(0, 0, &d) == NIO_OK && d.name[0] && d.id[0] && !d.capture, "null: an output's name and id");
    check(nio_device_get(1, 0, &d) == NIO_OK && d.capture, "null: an input");

    /* an output at unity: the post hook gets exactly what fn wrote */
    out_probe* p = (out_probe*)calloc(1, sizeof(out_probe));
    p->expect_gain = 1.0f;
    nio_stream_config c = out_config(256, 0);
    nio_callbacks cb = {out_fn, out_post, NULL, p};
    nio_stream* s = nio_stream_open(&c, &cb);
    nio_stream_status st;
    check(s && nio_stream_status_get(s, &st) == NIO_OK && st.state == NIO_STREAM_RUNNING && st.rate == 48000 && st.channels == 2,
          "null: an output runs, 48 kHz stereo");
    nio_sleep_ms(300);
    nio_stream_status_get(s, &st);
    check(st.callbacks >= 10 && p->post_calls >= 10, "null: its callbacks come in real time");
    check(p->mismatch == 0, "null: the post hook gets fn's samples bit for bit");
    check(st.glitches == 0, "null: no glitches counted from the null backend's timing");
    nio_event ev[64];
    const int ne = nio_events(0, ev, 64);
    int open_ev = 0;
    for (int i = 0; i < ne; i++)
        if (ev[i].type == NIO_EV_OPEN && ev[i].stream == nio_stream_number(s)) open_ev = 1;
    check(open_ev, "null: the open is in the event log");
    nio_stream_close(s);
    free(p);

    /* an output asked exclusive, with a test system volume: the volume applied, nothing else */
    p = (out_probe*)calloc(1, sizeof(out_probe));
    p->expect_gain = 0.5f;
    c = out_config(256, 1);
    c.test_volume_on = 1;
    c.test_volume = 0.5f;
    cb.user = p;
    s = nio_stream_open(&c, &cb);
    nio_sleep_ms(200);
    nio_stream_status_get(s, &st);
    check(st.volume == 0.5f && p->mismatch == 0 && p->post_calls > 3, "null: an exclusive output's system volume, exactly");
    nio_stream_close(s);
    free(p);

    /* opened paused: no callback until it is started */
    p = (out_probe*)calloc(1, sizeof(out_probe));
    p->expect_gain = 1.0f;
    c = out_config(256, 0);
    c.paused = 1;
    cb.user = p;
    s = nio_stream_open(&c, &cb);
    nio_sleep_ms(100);
    const uint32_t before = p->fn_calls;
    nio_stream_status_get(s, &st);
    const int rate_known = st.rate == 48000 && st.period == 256;
    const int32_t started = nio_stream_start(s);
    nio_sleep_ms(100);
    check(before == 0 && rate_known && started == NIO_OK && p->fn_calls > 3, "null: a stream opened paused: its rate and period known, no callback until started");
    nio_stream_close(s);
    free(p);

    /* a fade in of 10 ms: the first frames ramp from 1/480 */
    p = (out_probe*)calloc(1, sizeof(out_probe));
    p->expect_gain = 1.0f;
    c = out_config(256, 0);
    c.fade_in_ms = 10;
    cb.user = p;
    s = nio_stream_open(&c, &cb);
    nio_sleep_ms(200);
    {
        /* frame 0 of the first block: the sine's sample 0 is 0; frame 10: 0.25 sin(10 step) * 11/480 */
        const double step = 2 * 3.14159265358979323846 * 440.0 / 48000;
        const float want = (float)(0.25 * sin(10 * step)) * (11.0f / 480.0f);
        check(p->got_first && fabsf(p->first_post[20] - want) < 1e-7f, "null: the fade in ramps the first frames");
    }
    nio_stream_close(s);
    free(p);

    /* an input with the test sine */
    nio_test_input(1000.0f, 0.5f);
    in_probe* q = (in_probe*)calloc(1, sizeof(in_probe));
    nio_stream_config ic = out_config(256, 0);
    ic.capture = 1;
    nio_callbacks icb = {in_fn, NULL, NULL, q};
    s = nio_stream_open(&ic, &icb);
    nio_sleep_ms(200);
    nio_stream_status_get(s, &st);
    check(st.state == NIO_STREAM_RUNNING && st.capture == 1 && q->calls > 3 && q->bad == 0, "null: an input delivers the test sine");
    nio_stream_close(s);
    free(q);
    nio_test_input(0, 0);

    /* a device that is not there */
    p = (out_probe*)calloc(1, sizeof(out_probe));
    c = out_config(256, 0);
    snprintf(c.device, sizeof(c.device), "%s", "no such device");
    cb.user = p;
    s = nio_stream_open(&c, &cb);
    nio_stream_status_get(s, &st);
    check(s && st.state == NIO_STREAM_FAILED && st.error == NIO_ERR_NOT_FOUND, "null: a device that is not there fails");
    nio_stream_close(s);
    c.keep_running = 1;
    s = nio_stream_open(&c, &cb);
    nio_sleep_ms(150);
    nio_stream_status_get(s, &st);
    check(st.state == NIO_STREAM_FAILED && p->fn_calls > 3 && (p->flags & NIO_BLOCK_NO_DEVICE), "null: keep_running runs the callback without it");
    nio_stream_close(s);
    free(p);
    nio_shutdown();
    check(nio_backend() == -1, "null: shut down");
}

static int wait_for(nio_stream* s, int (*ok)(const nio_stream_status*), int ms) {
    nio_stream_status st;
    for (int t = 0; t < ms; t += 20) {
        nio_stream_status_get(s, &st);
        if (ok(&st)) return 1;
        nio_sleep_ms(20);
    }
    return 0;
}

/* the stream's first policy step: to `to` frames (-1 shared) from `from` */
static int first_policy(int stream, int to, int from) {
    static nio_event ev[512];
    const int n = nio_events(0, ev, 512);
    for (int i = 0; i < n; i++)
        if (ev[i].stream == stream && ev[i].type == NIO_EV_POLICY) return ev[i].a == to && ev[i].b == from;
    return 0;
}

static int raised(const nio_stream_status* st) { return st->exclusive && st->period == 960 && st->recoveries >= 1; }
static int went_shared(const nio_stream_status* st) { return !st->exclusive && st->learned == -1; }

static void test_fake_session(void) {
    /* a Bluetooth endpoint that wakes every 20 ms: an exclusive 128 frames starts at its default
       period (480), glitches on the grid, doubles to 960 (20 ms) and plays clean there */
    check(nio_init(NIO_BACKEND_NULL) == NIO_OK, "fake: init");
    out_probe* p = (out_probe*)calloc(1, sizeof(out_probe));
    p->expect_gain = 1.0f;
    nio_stream_config c = out_config(128, 1);
    c.whole_buffers = 0;
    c.fake = 1;
    c.fake_bus = NIO_BUS_BLUETOOTH;
    c.fake_wake_us = 20000;
    nio_callbacks cb = {out_fn, out_post, NULL, p};
    nio_stream* s = nio_stream_open(&c, &cb);
    nio_stream_status st;
    check(wait_for(s, raised, 3000), "fake: its glitches double the buffer (960 frames)");
    nio_stream_status_get(s, &st);
    check(first_policy(nio_stream_number(s), 960, 480) && st.bus == NIO_BUS_BLUETOOTH && strcmp(st.device_id, "fake-endpoint") == 0,
          "fake: Bluetooth exclusive started at the default period (480 frames: the first step's)");
    nio_stream_status_get(s, &st);
    const uint32_t g0 = st.glitches;
    nio_sleep_ms(300);
    nio_stream_status_get(s, &st);
    check(st.glitches == g0 && st.learned == 960 && st.note == NIO_NOTE_BT_RAISED, "fake: and plays clean at 20 ms");
    nio_stream_close(s);

    /* every 40 ms: past twice the default period, shared */
    c.fake_wake_us = 40000;
    c.learned = 960; /* (what the app kept from the first stream) */
    s = nio_stream_open(&c, &cb);
    check(wait_for(s, went_shared, 3000), "fake: glitching at 960, it plays shared");
    check(first_policy(nio_stream_number(s), -1, 960), "fake: the app's memory opened it at 960");
    nio_stream_status_get(s, &st);
    check(st.excl_result == NIO_EXCL_POLICY && st.note == NIO_NOTE_BT_SHARED && st.tried == 960 && st.period == 480,
          "fake: and says why (shared at the default period)");
    nio_event ev[512];
    const int ne = nio_events(0, ev, 512);
    int pol = 0, re = 0;
    for (int i = 0; i < ne; i++) {
        if (ev[i].type == NIO_EV_POLICY && ev[i].a == -1 && ev[i].b == 960) pol = 1;
        if (ev[i].type == NIO_EV_REOPEN && ev[i].a == 2) re = 1;
    }
    check(pol && re, "fake: the policy's step and the reopen are in the event log");
    nio_stream_close(s);

    /* a USB endpoint on the same grid: the buffer asked, glitches counted, no step */
    c.fake_bus = NIO_BUS_USB;
    c.fake_wake_us = 20000;
    c.learned = 0;
    s = nio_stream_open(&c, &cb);
    nio_sleep_ms(400);
    nio_stream_status_get(s, &st);
    check(st.exclusive && st.period == 144 && st.late > 3 && st.recoveries == 0, "fake: a USB endpoint keeps its buffer and counts its late wake-ups");
    nio_stream_close(s);
    c.reopen_on_storm = 1;
    s = nio_stream_open(&c, &cb);
    nio_sleep_ms(400);
    nio_stream_status_get(s, &st);
    check(st.recoveries >= 1, "fake: a storm of them opens the stream again");
    nio_stream_close(s);

    /* a null device under any backend: no device, real timing, the test volume */
    c = out_config(256, 0);
    c.null_device = 1;
    c.test_volume_on = 1;
    c.test_volume = 0.25f;
    p->expect_gain = 0.25f;
    p->got_first = 0;
    p->mismatch = 0;
    s = nio_stream_open(&c, &cb);
    nio_sleep_ms(200);
    nio_stream_status_get(s, &st);
    check(st.state == NIO_STREAM_RUNNING && st.period == 256 && st.volume == 0.25f && p->mismatch == 0 && strcmp(st.device_id, "null") == 0,
          "null device: runs on its own, the period asked, the test volume exactly");
    nio_stream_close(s);
    nio_shutdown();
    free(p);
}

NIO_API int32_t nio_selftest(char* report, int32_t report_size) {
    g_rep = report;
    g_cap = report_size;
    g_len = 0;
    g_fail = 0;
    if (g_rep && g_cap > 0) g_rep[0] = 0;
    say("native-io self-test (API %d, miniaudio %s)", nio_api_version(), nio_miniaudio_version());
    if (nio_backend() != -1) {
        check(0, "the library is in use: not run");
        return g_fail;
    }
    test_ring();
    test_evq();
    test_timing();
    test_policy();
    test_null_session();
    test_fake_session();
    say("%d failure%s", g_fail, g_fail == 1 ? "" : "s");
    return g_fail;
}

NIO_API int32_t nio_midi_selftest(char* report, int32_t report_size) {
    g_rep = report;
    g_cap = report_size;
    g_len = 0;
    g_fail = 0;
    if (g_rep && g_cap > 0) g_rep[0] = 0;
    say("native-io MIDI self-test (API %d)", nio_midi_api_version());
    nio_selftest_midi(say, check);
    say("%d failure%s", g_fail, g_fail == 1 ? "" : "s");
    return g_fail;
}
