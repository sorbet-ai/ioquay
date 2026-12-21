/* SPDX-FileCopyrightText: 2026 Sorbet AI
 * SPDX-License-Identifier: Apache-2.0
 *
 * ioq_selftest: the timing, the ring, the event queue and the policy on a simulated clock, then
 * sessions on the null and fake backends (no real device is ever opened); ioq_midi_selftest, the MIDI
 * layer's (selftest_midi.c). */
#include "ioquay_test.h"
#include "ioquay_util.h"
#include "midi_internal.h"
#include "packets.h"
#include "platform.h"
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
    ioq_ring r;
    check(ioq_ring_init(&r, 100) == 0 && r.cap == 128, "ring: a power of two at least the size");
    float in[2 * 200], out[2 * 200];
    for (int i = 0; i < 400; i++) in[i] = (float)i;
    check(ioq_ring_write(&r, in, 100) == 100 && ioq_ring_fill(&r) == 100, "ring: writes and fills");
    check(ioq_ring_read(&r, out, 60) == 60 && out[119] == 119.0f, "ring: reads in order");
    check(ioq_ring_write(&r, in, 200) == 88, "ring: a full ring takes what fits");
    ioq_ring_skip(&r, 1000);
    check(ioq_ring_fill(&r) == 0, "ring: skip empties");
    ioq_ring_free(&r);
    check(ioq_ring_init(&r, IOQ_RING_MAX + 1) == -1 && r.buf == NULL, "ring: more than 2^30 frames refused (it looped forever)");
    check(ioq_ring_init(&r, 0) == 0 && r.cap == 64, "ring: the smallest is 64 frames");
    ioq_ring_free(&r);
}

static void test_evq(void) {
    static ioq_evq q;
    memset(&q, 0, sizeof(q));
    for (int i = 0; i < IOQ_EVQ + 5; i++) ioq_evq_push(&q, i, (uint32_t)i, i, 0, 0);
    ioq_evq_item it;
    int n = 0, inorder = 1;
    while (ioq_evq_pop(&q, &it)) {
        if (it.type != n) inorder = 0;
        n++;
    }
    check(n == IOQ_EVQ && inorder && q.lost == 5, "event queue: holds 64 in order, counts the rest lost");
}

/* ten 1 ms packets in one read (WASAPI shared), the 4th after a gap; blocks of 256 frames */
static void test_packets(void) {
    ioq_pktq q;
    ioq_pktq_reset(&q);
    for (int i = 0; i < 10; i++) ioq_pktq_push(&q, 48, i == 3 ? IOQ_BLOCK_DISCONTINUITY : 0, 1000 + 48 * i, 5000 + 1000 * i);
    int64_t pos, us;
    const int32_t f0 = ioq_pktq_take(&q, 0, 256, 48000, &pos, &us);
    check(f0 == IOQ_BLOCK_DISCONTINUITY && pos == 1000 && us == 5000, "packets: a block's position and time are its first frame's; a gap in it is flagged");
    const int32_t f1 = ioq_pktq_take(&q, 256, 256, 48000, &pos, &us);
    /* frame 256 is the 16th of packet 5 (frames 240..287) */
    check(f1 == 0 && pos == 1000 + 256 && us == 10000 + 16 * 1000000 / 48000, "packets: a block that starts inside a packet: its frame's position, the time to the frame, no flag again");
    ioq_pktq_push(&q, 48, IOQ_BLOCK_DISCONTINUITY, 1480, 15000); /* frames 480..527 */
    const int32_t f2 = ioq_pktq_take(&q, 512, 256, 48000, &pos, &us);
    check(f2 == IOQ_BLOCK_DISCONTINUITY && pos == 1480 + 32 && us == 15000 + 32 * 1000000 / 48000,
          "packets: a packet that began in the block before and holds this one's first frame: its flag given once, here");
    const int32_t f3 = ioq_pktq_take(&q, 768, 256, 48000, &pos, &us);
    check(f3 == 0 && pos == 0 && us == 0, "packets: a block no packet holds: position and time not known");
}

/* texts cut to a buffer: never inside a character (UTF-8) */
static void test_copy(void) {
    char a[3], b[4], c[8];
    ioq_p_copy(a, "a\xc3\xa9", sizeof(a));        /* a, e acute (2 bytes): only a fits */
    ioq_p_copy(b, "a\xc3\xa9", sizeof(b));        /* both fit */
    ioq_p_copy(c, "\xe2\x82\xac\xe2\x82\xac\xe2\x82\xac", sizeof(c)); /* three euro signs (3 bytes each): two fit */
    check(strcmp(a, "a") == 0 && strcmp(b, "a\xc3\xa9") == 0 && strcmp(c, "\xe2\x82\xac\xe2\x82\xac") == 0, "text: cut at a character's start, never inside one");
}

static int fake_card_id(int card, char* out, int size) {
    if (card != 1) return 0;
    snprintf(out, (size_t)size, "%s", "Device");
    return 1;
}

/* Linux's device ids: a card by its own id, not by its index (which follows the plug order) */
static void test_alsa_ids(void) {
    char a[64], b[64], c[64];
    ioq_p_alsa_stable_id(":1,0", fake_card_id, a, (int)sizeof(a));
    ioq_p_alsa_stable_id("default", fake_card_id, b, (int)sizeof(b));
    ioq_p_alsa_stable_id(":7,3", fake_card_id, c, (int)sizeof(c));
    check(strcmp(a, "CARD=Device,DEV=0") == 0 && strcmp(b, "default") == 0 && strcmp(c, ":7,3") == 0,
          "ids: an ALSA card by its id (CARD=Device,DEV=0), not its index; other ids as they are");
}

static void test_timing(void) {
    ioq_timing t;
    memset(&t, 0, sizeof(t));
    t.preroll = 1;
    uint32_t now = 1000;
    /* a preroll burst (3 periods at once), then a 10 ms device that delivers ten 1 ms packets */
    ioq_timing_cb(&t, 480, now);
    ioq_timing_cb(&t, 480, now + 100);
    ioq_timing_cb(&t, 480, now + 200);
    for (int b = 1; b <= 50; b++)
        for (int k = 0; k < 10; k++) ioq_timing_cb(&t, 48, now + (uint32_t)b * 10000u + (uint32_t)k * 50u);
    check(t.st_nominal_us >= 9900 && t.st_nominal_us <= 10100, "timing: the burst interval, not the packets'");
    check(t.st_burst == 480, "timing: the burst size");
    check(t.bursts == 49, "timing: the preroll counts for nothing");
    ioq_timing_cb(&t, 48, now + 51u * 10000u + 25000u); /* a late one */
    check(t.max_gap_us >= 34000, "timing: the largest interval");
}

static void test_policy(void) {
    ioq_policy p;
    memset(&p, 0, sizeof(p));
    ioq_policy_device(&p, "wired", IOQ_BUS_USB);
    check(ioq_policy_frames(&p, 256, 144, 480) == 256, "policy: a wired device plays the buffer asked");
    check(ioq_policy_frames(&p, 0, 144, 480) == 144, "policy: 0 asks the device's smallest");
    check(ioq_policy_frames(&p, 64, 144, 480) == 144, "policy: at least the device's smallest");
    check(ioq_policy_glitch(&p, 0, 256) == IOQ_POLICY_NONE && ioq_policy_glitch(&p, 1, 256) == IOQ_POLICY_NONE, "policy: a wired device's glitches change nothing");
    ioq_policy_device(&p, "bt", IOQ_BUS_BLUETOOTH);
    check(ioq_policy_frames(&p, 128, 144, 480) == 480, "policy: Bluetooth starts at the default period");
    check(ioq_policy_note(&p, 1) == IOQ_NOTE_BT_FLOOR && ioq_policy_note(&p, 0) == IOQ_NOTE_NONE, "policy: Bluetooth's note");
    const int64_t s = 1000000000ll;
    check(ioq_policy_glitch(&p, 1 * s, 480) == IOQ_POLICY_NONE, "policy: one glitch is not enough");
    check(ioq_policy_glitch(&p, 40 * s, 480) == IOQ_POLICY_NONE, "policy: two glitches 39 s apart are not either");
    check(ioq_policy_glitch(&p, 45 * s, 480) == IOQ_POLICY_STEP_UP && p.learned == 960, "policy: two in 30 s double the buffer");
    check(ioq_policy_frames(&p, 128, 144, 480) == 960 && ioq_policy_note(&p, 1) == IOQ_NOTE_BT_RAISED, "policy: the raised buffer");
    ioq_policy_glitch(&p, 50 * s, 960);
    check(ioq_policy_glitch(&p, 51 * s, 960) == IOQ_POLICY_SHARED && ioq_policy_shared_only(&p) && p.tried == 960,
          "policy: past twice the default period it plays shared");
    check(ioq_policy_note(&p, 1) == IOQ_NOTE_BT_SHARED, "policy: and says so");
    ioq_policy_device(&p, "bt", IOQ_BUS_BLUETOOTH);
    check(ioq_policy_shared_only(&p), "policy: the same device keeps what it learned");
    ioq_policy_device(&p, "bt2", IOQ_BUS_BLUETOOTH);
    check(!ioq_policy_shared_only(&p) && ioq_policy_frames(&p, 128, 144, 480) == 480, "policy: another device starts with nothing");
    ioq_policy_device(&p, "bt", IOQ_BUS_BLUETOOTH);
    check(ioq_policy_shared_only(&p), "policy: back on a device, what it learned there (A, B, A)");
    {
        char id[16];
        for (int i = 0; i < IOQ_POLICY_DEVICES + 1; i++) {
            snprintf(id, sizeof(id), "bt-%d", i);
            ioq_policy_device(&p, id, IOQ_BUS_BLUETOOTH);
            p.learned = 960 + i;
        }
        ioq_policy_device(&p, "bt-1", IOQ_BUS_BLUETOOTH);
        const int recent = p.learned;
        ioq_policy_device(&p, "bt", IOQ_BUS_BLUETOOTH);
        check(recent == 961 && p.learned == 0, "policy: the last IOQ_POLICY_DEVICES devices kept, the oldest gone");
    }
    memset(&p, 0, sizeof(p));
    ioq_policy_learned(&p, "bt2", 960);
    ioq_policy_device(&p, "bt2", IOQ_BUS_BLUETOOTH);
    check(!ioq_policy_shared_only(&p) && ioq_policy_frames(&p, 128, 144, 480) == 960, "policy: a device takes what the app kept for it");
    memset(&p, 0, sizeof(p));
    ioq_policy_learned(&p, "bt2", 960);
    ioq_policy_device(&p, "bt", IOQ_BUS_BLUETOOTH);
    check(ioq_policy_frames(&p, 128, 144, 480) == 480, "policy: the app's memory is its device's alone: another device first starts with nothing");
    ioq_policy_device(&p, "bt2", IOQ_BUS_BLUETOOTH);
    check(ioq_policy_frames(&p, 128, 144, 480) == 960, "policy: and its device, opened later, takes it");
    check(ioq_exclusive_period(128, 144, 480, IOQ_BUS_BLUETOOTH, -1) == 480 && ioq_exclusive_period(0, 0, 0, IOQ_BUS_USB, 0) == 16,
          "policy: ioq_exclusive_period");
    /* IAudioClient3: the smallest min + k * fundamental at least the period asked */
    check(ioq_shared_period(128, 48, 48, 480) == 144, "shared period: 128 asked, 1 ms steps: 144");
    check(ioq_shared_period(128, 32, 128, 480) == 128, "shared period: the minimum when it is enough");
    check(ioq_shared_period(1000, 48, 48, 480) == 480, "shared period: the largest there is");
    check(ioq_shared_period(128, 0, 96, 480) == 96, "shared period: no fundamental, the minimum");
    check(ioq_shared_period(INT32_MAX, 100, INT32_MAX - 50, INT32_MAX) == INT32_MAX - 50 && ioq_shared_period(2000000000, 1, 0, INT32_MAX) == 2000000000 &&
              ioq_shared_period(1000, 48, 480, 96) == 480,
          "shared period: near INT32_MAX, no overflow; a million steps at once; a max below the minimum");
    check(ioq_bus_from_text("BTHENUM|{2}.\\\\?\\bthenum#{0000110b-0000-1000-8000-00805f9b34fb}_localmfg&0002#7&1a2b3c4d&0&001122334455_c00000000#{6994ad04-93ef-11d0-a3cc-00a0c9223196}\\src") == IOQ_BUS_BLUETOOTH &&
          ioq_bus_from_text("|{2}.\\\\?\\bthhfenum#bthhfpaudio#8&2b8a0b4&0&97#{6994ad04-93ef-11d0-a3cc-00a0c9223196}\\singlelinewaveout") == IOQ_BUS_BLUETOOTH &&
          ioq_bus_from_text("BTHLEDevice|") == IOQ_BUS_BLUETOOTH &&
          ioq_bus_from_text("USB|{2}.\\\\?\\usb#vid_1235&pid_8211&mi_00#9&1c2b3d4&0&0000#{6994ad04-93ef-11d0-a3cc-00a0c9223196}\\speaker") == IOQ_BUS_USB &&
          ioq_bus_from_text("HDAUDIO|{2}.\\\\?\\hdaudio#func_01&ven_10ec&dev_0257#4&2fd1ab66&0&0001#{6994ad04-93ef-11d0-a3cc-00a0c9223196}\\elineoutwave") == IOQ_BUS_BUILTIN &&
          ioq_bus_from_text("USB\\VID_F055&PID_57C0\\5&1") == IOQ_BUS_USB &&
          ioq_bus_from_text("bluealsa:DEV=00:11:22:33:44:55") == IOQ_BUS_BLUETOOTH &&
          ioq_bus_from_text("|") == IOQ_BUS_UNKNOWN,
          "bus: Bluetooth (A2DP, hands-free, LE, BlueALSA), USB and built-in told apart by their bus drivers' names");
    check(strcmp(ioq_bus_name(IOQ_BUS_UNKNOWN), "unknown") == 0 && strcmp(ioq_bus_name(IOQ_BUS_BLUETOOTH), "bluetooth") == 0 &&
              strcmp(ioq_bus_name(IOQ_BUS_PCI), "pci") == 0 && strcmp(ioq_bus_label(IOQ_BUS_BUILTIN), "built-in") == 0 &&
              strcmp(ioq_bus_label(IOQ_BUS_USB), "USB") == 0 && !ioq_bus_name(8) && !ioq_bus_label(-1),
          "bus: its key and its text (ioq_bus_name, ioq_bus_label); none for no such bus");
    check(strcmp(ioq_error_name(IOQ_OK), "IOQ_OK") == 0 && strcmp(ioq_error_name(IOQ_ERR_NOT_FOUND), "IOQ_ERR_NOT_FOUND") == 0 &&
              strcmp(ioq_error_name(IOQ_ERR_NOT_INITIALISED), "IOQ_ERR_NOT_INITIALISED") == 0 &&
              strcmp(ioq_error_name(IOQ_ERR_MIDI_GONE), "IOQ_ERR_MIDI_GONE") == 0 && strcmp(ioq_error_name(IOQ_ERR_MIDI_FULL), "IOQ_ERR_MIDI_FULL") == 0 &&
              !ioq_error_name(-4) && !ioq_error_name(1),
          "errors: each one's name, the audio's and MIDI's (ioq_error_name); none for no such error");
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

static void out_fn(void* user, float* data, const ioq_block* b) {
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
    ioq_inc(&p->fn_calls);
}

static void out_post(void* user, const float* data, const ioq_block* b) {
    out_probe* p = (out_probe*)user;
    if (!p->got_first && b->frames >= 32) {
        memcpy(p->first_post, data, sizeof(float) * 64);
        p->got_first = 1;
    } else if (p->got_first && b->frames * b->channels <= (int)(sizeof(p->last_fn) / sizeof(float))) {
        for (int i = 0; i < b->frames * b->channels; i++)
            if (data[i] != p->last_fn[i] * p->expect_gain) {
                ioq_inc(&p->mismatch);
                break;
            }
    }
    ioq_inc(&p->post_calls);
}

typedef struct {
    double phase;
    volatile uint32_t calls, bad;
} in_probe;

static void in_fn(void* user, float* data, const ioq_block* b) {
    in_probe* p = (in_probe*)user;
    const double step = 2 * 3.14159265358979323846 * 1000.0 / b->rate;
    for (int i = 0; i < b->frames; i++) {
        const float v = (float)(0.5 * sin(p->phase));
        p->phase += step;
        if (p->phase > 6.283185307179586) p->phase -= 6.283185307179586;
        if (fabsf(data[i * b->channels] - v) > 1e-6f) p->bad++;
    }
    ioq_inc(&p->calls);
}

static ioq_stream_config out_config(int period, int exclusive) {
    ioq_stream_config c;
    memset(&c, 0, sizeof(c));
    c.period = period;
    c.exclusive = exclusive;
    c.whole_buffers = 1;
    return c;
}

/* before ioq_init: every call says so; an unknown backend is refused */
static void test_uninitialised(void) {
    ioq_device d;
    ioq_stream_status st;
    check(ioq_init(2) == IOQ_ERR_BAD_ARG && ioq_init(-1) == IOQ_ERR_BAD_ARG && ioq_backend() == -1, "init: an unknown backend is refused (no audio opened)");
    check(ioq_device_get(0, 0, &d) == IOQ_ERR_NOT_INITIALISED && ioq_stream_status_get((ioq_stream*)&d, &st) == IOQ_ERR_NOT_INITIALISED &&
              ioq_stream_start((ioq_stream*)&d) == IOQ_ERR_NOT_INITIALISED && ioq_device_count(0) == 0 && ioq_enumerate() == 0,
          "before ioq_init: IOQ_ERR_NOT_INITIALISED, no devices");
}

/* the service thread's passes in ms */
static uint32_t passes_in(int ms) {
    const uint32_t p0 = ioq_test_service_passes();
    ioq_sleep_ms(ms);
    return ioq_test_service_passes() - p0;
}

static void test_null_session(void) {
    check(ioq_init(IOQ_BACKEND_NULL) == IOQ_OK && ioq_backend() == IOQ_BACKEND_NULL, "null: init");
    {
        char what[160];
        const uint32_t idle = passes_in(300);
        snprintf(what, sizeof(what), "service: asleep while no stream runs (%u passes in 300 ms)", idle);
        check(idle <= 2, what);
    }
    check(ioq_enumerate() > 0 && ioq_device_count(0) >= 1 && ioq_device_count(1) >= 1, "null: its devices are listed");
    ioq_device d;
    check(ioq_device_get(0, 0, &d) == IOQ_OK && d.name[0] && d.id[0] && !d.capture, "null: an output's name and id");
    check(ioq_device_get(1, 0, &d) == IOQ_OK && d.capture, "null: an input");

    /* an output at unity: the post hook gets exactly what fn wrote */
    out_probe* p = (out_probe*)calloc(1, sizeof(out_probe));
    p->expect_gain = 1.0f;
    ioq_stream_config c = out_config(256, 0);
    ioq_callbacks cb = {out_fn, out_post, NULL, p};
    ioq_stream* s = ioq_stream_open(&c, &cb);
    ioq_stream_status st;
    check(s && ioq_stream_status_get(s, &st) == IOQ_OK && st.state == IOQ_STREAM_RUNNING && st.rate == 48000 && st.channels == 2,
          "null: an output runs, 48 kHz stereo");
    ioq_sleep_ms(300);
    ioq_stream_status_get(s, &st);
    check(st.callbacks >= 10 && p->post_calls >= 10, "null: its callbacks come in real time");
    check(p->mismatch == 0, "null: the post hook gets fn's samples bit for bit");
    {
        char what[160];
        const uint32_t busy = passes_in(100);
        snprintf(what, sizeof(what), "service: awake for a running stream's upkeep (every 5 ms: %u passes in 100 ms)", busy);
        check(busy >= 4, what); /* (Windows without a 1 ms timer: 15.6 ms) */
    }
    check(st.glitches == 0, "null: no glitches counted from the null backend's timing");
    ioq_event ev[64];
    const int ne = ioq_events(0, ev, 64);
    int open_ev = 0;
    for (int i = 0; i < ne; i++)
        if (ev[i].type == IOQ_EV_OPEN && ev[i].stream == ioq_stream_number(s)) open_ev = 1;
    check(open_ev, "null: the open is in the event log");
    ioq_stream_close(s);
    free(p);

    /* an output asked exclusive, with a test system volume: the volume applied, nothing else */
    p = (out_probe*)calloc(1, sizeof(out_probe));
    p->expect_gain = 0.5f;
    c = out_config(256, 1);
    ioq_test_stream t;
    memset(&t, 0, sizeof(t));
    t.volume_on = 1;
    t.volume = 0.5f;
    cb.user = p;
    s = ioq_test_stream_open(&c, &cb, &t);
    ioq_sleep_ms(200);
    ioq_stream_status_get(s, &st);
    check(st.volume == 0.5f && p->mismatch == 0 && p->post_calls > 3, "null: an exclusive output's system volume, exactly");
    ioq_stream_close(s);
    free(p);

    /* opened paused: no callback until it is started */
    p = (out_probe*)calloc(1, sizeof(out_probe));
    p->expect_gain = 1.0f;
    c = out_config(256, 0);
    c.paused = 1;
    cb.user = p;
    s = ioq_stream_open(&c, &cb);
    ioq_sleep_ms(100);
    const uint32_t before = p->fn_calls;
    ioq_stream_status_get(s, &st);
    const int rate_known = st.rate == 48000 && st.period == 256 && st.state == IOQ_STREAM_OPENED;
    const int32_t started = ioq_stream_start(s);
    ioq_sleep_ms(100);
    ioq_stream_status_get(s, &st);
    check(before == 0 && rate_known && started == IOQ_OK && p->fn_calls > 3 && st.state == IOQ_STREAM_RUNNING,
          "null: a stream opened paused: OPENED, its rate and period known, no callback until started, then RUNNING");
    ioq_stream_close(s);
    free(p);

    /* a fade in of 10 ms: the first frames ramp from 1/480 */
    p = (out_probe*)calloc(1, sizeof(out_probe));
    p->expect_gain = 1.0f;
    c = out_config(256, 0);
    c.fade_in_ms = 10;
    cb.user = p;
    s = ioq_stream_open(&c, &cb);
    ioq_sleep_ms(200);
    {
        /* frame 0 of the first block: the sine's sample 0 is 0; frame 10: 0.25 sin(10 step) * 11/480 */
        const double step = 2 * 3.14159265358979323846 * 440.0 / 48000;
        const float want = (float)(0.25 * sin(10 * step)) * (11.0f / 480.0f);
        check(p->got_first && fabsf(p->first_post[20] - want) < 1e-7f, "null: the fade in ramps the first frames");
    }
    ioq_stream_close(s);
    free(p);

    /* an input with the test sine */
    ioq_test_input(1000.0f, 0.5f);
    in_probe* q = (in_probe*)calloc(1, sizeof(in_probe));
    ioq_stream_config ic = out_config(256, 0);
    ic.capture = 1;
    ioq_callbacks icb = {in_fn, NULL, NULL, q};
    s = ioq_stream_open(&ic, &icb);
    ioq_sleep_ms(200);
    ioq_stream_status_get(s, &st);
    check(st.state == IOQ_STREAM_RUNNING && st.capture == 1 && q->calls > 3 && q->bad == 0, "null: an input delivers the test sine");
    ioq_stream_close(s);
    free(q);
    ioq_test_input(0, 0);

    /* late buffers: every 4th of an output 40 ms late, the whole buffer (its first callback sleeps
       before its time is taken): an interval between buffers 40 ms longer than the device's (30 ms
       checked: a sleep may end a timer tick early) */
    p = (out_probe*)calloc(1, sizeof(out_probe));
    p->expect_gain = 1.0f;
    c = out_config(64, 0);
    cb.user = p;
    s = ioq_stream_open(&c, &cb);
    ioq_sleep_ms(300);
    ioq_stream_status_get(s, &st);
    const uint32_t gap0 = st.max_gap_us;
    ioq_test_late_buffers(40000, 4, 1);
    ioq_sleep_ms(400);
    ioq_test_late_buffers(0, 0, 0);
    ioq_stream_status_get(s, &st);
    {
        char what[160];
        snprintf(what, sizeof(what), "null: late buffers: an interval %.1f ms (%.1f ms before, every %.1f ms)", st.max_gap_us / 1000.0, gap0 / 1000.0,
                 st.nominal_us / 1000.0);
        check(st.max_gap_us >= st.nominal_us + 30000, what);
    }
    ioq_stream_close(s);
    free(p);

    /* a device that is not there */
    p = (out_probe*)calloc(1, sizeof(out_probe));
    c = out_config(256, 0);
    snprintf(c.device, sizeof(c.device), "%s", "no such device");
    cb.user = p;
    s = ioq_stream_open(&c, &cb);
    ioq_stream_status_get(s, &st);
    check(s && st.state == IOQ_STREAM_FAILED && st.error == IOQ_ERR_NOT_FOUND, "null: a device that is not there fails");
    ioq_stream_close(s);
    c.paused = 1;
    s = ioq_stream_open(&c, &cb);
    check(ioq_stream_start(s) == IOQ_ERR_NOT_FOUND, "null: starting a stream whose device did not open: its error");
    ioq_stream_close(s);
    c.paused = 0;
    c.keep_running = 1;
    s = ioq_stream_open(&c, &cb);
    ioq_sleep_ms(150);
    ioq_stream_status_get(s, &st);
    check(st.state == IOQ_STREAM_FAILED && p->fn_calls > 3 && (p->flags & IOQ_BLOCK_NO_DEVICE), "null: keep_running runs the callback without it");
    ioq_stream_close(s);
    c.rate = 44100;
    c.period = 128;
    s = ioq_stream_open(&c, &cb);
    ioq_sleep_ms(50);
    ioq_stream_status_get(s, &st);
    check(st.state == IOQ_STREAM_FAILED && st.rate == 44100 && st.period == 128 && st.buffer >= 128 && st.channels == 2,
          "null: keep_running without a device ever opened: the rate and period asked, in the status");
    ioq_stream_close(s);
    c.rate = 0;
    c.period = 256;

    /* a device that fails just after a glitch storm asked for a reopen: reopened once (the failure's
       reopen ends the storm's request), not twice */
    {
        c = out_config(256, 0);
        c.keep_running = 1;
        s = ioq_stream_open(&c, &cb);
        ioq_sleep_ms(50);
        ioq_test_stream_fail(s, 1);
        ioq_sleep_ms(150);
        ioq_stream_status_get(s, &st);
        int back = 0, storm = 0;
        static ioq_event all[512];
        const int n = ioq_events(0, all, 512);
        for (int i = 0; i < n; i++) {
            if (all[i].stream != ioq_stream_number(s) || all[i].type != IOQ_EV_REOPEN) continue;
            if (all[i].a == 3) back++;
            if (all[i].a == 1) storm++;
        }
        char what[200];
        snprintf(what, sizeof(what), "null: a failure right after a storm's request: reopened once (recoveries %u, %d at once, %d for the storm)", st.recoveries, back, storm);
        check(st.state == IOQ_STREAM_RUNNING && st.recoveries == 1 && back == 1 && storm == 0, what);
        ioq_stream_close(s);
        c = out_config(256, 0);
        snprintf(c.device, sizeof(c.device), "%s", "no such device");
        c.keep_running = 1;
    }

    /* opened paused and keep_running on a device that is not there: no callback until started */
    p->fn_calls = 0;
    c.paused = 1;
    s = ioq_stream_open(&c, &cb);
    ioq_sleep_ms(100);
    const uint32_t idle = p->fn_calls;
    const int32_t started2 = ioq_stream_start(s);
    ioq_sleep_ms(100);
    check(idle == 0 && started2 == IOQ_OK && p->fn_calls > 3, "null: paused and keep_running without its device: no callback until started");
    ioq_stream_close(s);
    free(p);
    const uint32_t gen = ioq_enumerate();
    check(ioq_enumerate() == gen, "null: the device list's generation moves only when the list changes");
    ioq_event last;
    uint32_t seq = 0;
    while (ioq_events(seq, &last, 1) == 1) seq = last.seq;
    ioq_shutdown();
    check(ioq_backend() == -1, "null: shut down");
    /* again: an event cursor and the generation carry over */
    ioq_init(IOQ_BACKEND_NULL);
    p = (out_probe*)calloc(1, sizeof(out_probe));
    c = out_config(256, 0);
    cb.user = p;
    s = ioq_stream_open(&c, &cb);
    ioq_event e1;
    const int got = ioq_events(seq, &e1, 1);
    static ioq_event all[512];
    const int n_all = ioq_events(0, all, 512);
    int only_new = n_all >= 1;
    for (int i = 0; i < n_all; i++) only_new = only_new && all[i].seq > seq && all[i].type != 0;
    check(got == 1 && e1.seq == seq + 1 && only_new && ioq_enumerate() == gen && ioq_stream_number(s) > 1,
          "null: after a shutdown and an init, an event cursor still works (from 0: only this init's events), the generation and the stream numbers go on");
    ioq_stream_close(s);
    free(p);
    ioq_shutdown();
}

static int wait_for(ioq_stream* s, int (*ok)(const ioq_stream_status*), int ms) {
    ioq_stream_status st;
    for (int t = 0; t < ms; t += 20) {
        ioq_stream_status_get(s, &st);
        if (ok(&st)) return 1;
        ioq_sleep_ms(20);
    }
    return 0;
}

/* the stream's first policy step: to `to` frames (-1 shared) from `from` */
static int first_policy(int stream, int to, int from) {
    static ioq_event ev[512];
    const int n = ioq_events(0, ev, 512);
    for (int i = 0; i < n; i++)
        if (ev[i].stream == stream && ev[i].type == IOQ_EV_POLICY) return ev[i].a == to && ev[i].b == from;
    return 0;
}

static int raised(const ioq_stream_status* st) { return st->exclusive && st->period == 960 && st->recoveries >= 1; }
static int went_shared(const ioq_stream_status* st) { return !st->exclusive && st->learned == -1; }

static void test_fake_session(void) {
    /* a Bluetooth endpoint that wakes every 20 ms: an exclusive 128 frames starts at its default
       period (480), glitches on the grid, doubles to 960 (20 ms) and plays clean there */
    check(ioq_init(IOQ_BACKEND_NULL) == IOQ_OK, "fake: init");
    out_probe* p = (out_probe*)calloc(1, sizeof(out_probe));
    p->expect_gain = 1.0f;
    ioq_stream_config c = out_config(128, 1);
    c.whole_buffers = 0;
    ioq_test_stream t;
    memset(&t, 0, sizeof(t));
    t.fake = 1;
    t.bus = IOQ_BUS_BLUETOOTH;
    t.wake_us = 20000;
    ioq_callbacks cb = {out_fn, out_post, NULL, p};
    ioq_stream* s = ioq_test_stream_open(&c, &cb, &t);
    ioq_stream_status st;
    check(wait_for(s, raised, 3000), "fake: its glitches double the buffer (960 frames)");
    ioq_stream_status_get(s, &st);
    check(first_policy(ioq_stream_number(s), 960, 480) && st.bus == IOQ_BUS_BLUETOOTH && strcmp(st.device_id, "fake-endpoint") == 0,
          "fake: Bluetooth exclusive started at the default period (480 frames: the first step's)");
    ioq_stream_status_get(s, &st);
    const uint32_t g0 = st.glitches;
    ioq_sleep_ms(300);
    ioq_stream_status_get(s, &st);
    check(st.glitches == g0 && st.learned == 960 && st.note == IOQ_NOTE_BT_RAISED, "fake: and plays clean at 20 ms");
    ioq_stream_close(s);

    /* the same, opened paused and started: the policy's reopen starts it again */
    c.paused = 1;
    s = ioq_test_stream_open(&c, &cb, &t);
    check(ioq_stream_start(s) == IOQ_OK && wait_for(s, raised, 3000), "fake: opened paused and started, the policy reopens it");
    ioq_stream_status_get(s, &st);
    const uint32_t cb0 = st.callbacks;
    ioq_sleep_ms(200);
    ioq_stream_status_get(s, &st);
    check(st.callbacks > cb0 + 3, "fake: and it runs after the reopen");
    ioq_stream_close(s);
    c.paused = 0;

    /* every 40 ms: past twice the default period, shared */
    t.wake_us = 40000;
    c.learned = 960; /* (what the app kept from the first stream, on its device) */
    snprintf(c.learned_device, sizeof(c.learned_device), "fake-endpoint");
    s = ioq_test_stream_open(&c, &cb, &t);
    check(wait_for(s, went_shared, 3000), "fake: glitching at 960, it plays shared");
    check(first_policy(ioq_stream_number(s), -1, 960), "fake: the app's memory opened it at 960");
    ioq_stream_status_get(s, &st);
    check(st.excl_result == IOQ_EXCL_POLICY && st.note == IOQ_NOTE_BT_SHARED && st.tried == 960 && st.period == 480,
          "fake: and says why (shared at the default period)");
    static ioq_event ev[512];
    int ne = ioq_events(0, ev, 512);
    int pol = 0, re = 0;
    for (int i = 0; i < ne; i++) {
        if (ev[i].type == IOQ_EV_POLICY && ev[i].a == -1 && ev[i].b == 960) pol = 1;
        if (ev[i].type == IOQ_EV_REOPEN && ev[i].a == 2) re = 1;
    }
    check(pol && re, "fake: the policy's step and the reopen are in the event log");
    /* the default moves to another Bluetooth device: it starts with nothing learned (exclusive at
       its default period, 480, its first step from there), neither this one's shared-only nor the
       app's 960 */
    ioq_test_default_output("fake-bt2");
    ioq_sleep_ms(300);
    {
        int moved = 0, step_a = 0, step_b = 0;
        ne = ioq_events(0, ev, 512);
        for (int i = 0; i < ne && !step_b; i++) {
            if (ev[i].stream != ioq_stream_number(s)) continue;
            if (ev[i].type == IOQ_EV_REOPEN && ev[i].a == 4) moved = 1;
            if (moved && ev[i].type == IOQ_EV_POLICY) step_a = ev[i].a, step_b = ev[i].b;
        }
        char what[200];
        snprintf(what, sizeof(what), "policy: what it learned stays with its device (the new default's first step: %d to %d frames)", step_b, step_a);
        check(moved && step_b == 480 && step_a == 960, what);
    }
    /* and back: what it learned there (shared only), at once, no step again */
    {
        ne = ioq_events(0, ev, 512);
        const uint32_t seq0 = ne > 0 ? ev[ne - 1].seq : 0;
        ioq_test_default_output("fake-endpoint");
        ioq_sleep_ms(300);
        ioq_stream_status_get(s, &st);
        int steps = 0;
        ne = ioq_events(seq0, ev, 512);
        for (int i = 0; i < ne; i++)
            if (ev[i].stream == ioq_stream_number(s) && ev[i].type == IOQ_EV_POLICY) steps++;
        check(strcmp(st.device_id, "fake-endpoint") == 0 && !st.exclusive && st.learned == -1 && st.excl_result == IOQ_EXCL_POLICY && steps == 0,
              "policy: back on the first device (A, B, A), what it learned there: shared at once");
    }
    ioq_stream_close(s);
    ioq_test_default_output("fake-endpoint");

    /* the app's memory is for another device than the default the stream opens on: the default
       starts with nothing (its first step from its default period, 480), and the remembered
       device, once the default moves to it, opens at the app's 960 and plays clean there */
    t.wake_us = 20000;
    snprintf(c.learned_device, sizeof(c.learned_device), "fake-bt2");
    s = ioq_test_stream_open(&c, &cb, &t);
    check(wait_for(s, raised, 3000) && first_policy(ioq_stream_number(s), 960, 480),
          "policy: the app's memory is for its device alone (another one opened first steps from 480)");
    {
        ne = ioq_events(0, ev, 512);
        const uint32_t seq0 = ne > 0 ? ev[ne - 1].seq : 0;
        ioq_test_default_output("fake-bt2");
        ioq_sleep_ms(300);
        ioq_stream_status_get(s, &st);
        int steps = 0;
        ne = ioq_events(seq0, ev, 512);
        for (int i = 0; i < ne; i++)
            if (ev[i].stream == ioq_stream_number(s) && ev[i].type == IOQ_EV_POLICY) steps++;
        check(strcmp(st.device_id, "fake-bt2") == 0 && st.exclusive && st.period == 960 && steps == 0,
              "policy: and the default moved to that device, it opens at the app's 960, no step");
    }
    ioq_stream_close(s);
    ioq_test_default_output("fake-endpoint");
    c.learned_device[0] = 0;

    /* a USB endpoint on the same grid: the buffer asked, glitches counted, no step */
    t.bus = IOQ_BUS_USB;
    t.wake_us = 20000;
    c.learned = 0;
    s = ioq_test_stream_open(&c, &cb, &t);
    ioq_sleep_ms(400);
    ioq_stream_status_get(s, &st);
    check(st.exclusive && st.period == 144 && st.late > 3 && st.recoveries == 0, "fake: a USB endpoint keeps its buffer and counts its late wake-ups");
    ioq_stream_close(s);
    c.reopen_on_storm = 1;
    s = ioq_test_stream_open(&c, &cb, &t);
    ioq_sleep_ms(400);
    ioq_stream_status_get(s, &st);
    check(st.recoveries >= 1, "fake: a storm of them opens the stream again");
    ioq_stream_close(s);

    /* a stream on "": the default moves to another device, the stream follows it (opened again on
       it); the same default again changes nothing */
    c = out_config(256, 0);
    memset(&t, 0, sizeof(t));
    t.fake = 1;
    t.bus = IOQ_BUS_USB;
    s = ioq_test_stream_open(&c, &cb, &t);
    ioq_sleep_ms(50);
    ioq_stream_status_get(s, &st);
    const int on_first = st.state == IOQ_STREAM_RUNNING && strcmp(st.device_id, "fake-endpoint") == 0;
    const int32_t session0 = st.session;
    ioq_test_default_output("fake-second");
    ioq_sleep_ms(100);
    ioq_stream_status_get(s, &st);
    const int32_t session1 = st.session;
    int followed = 0;
    {
        const int n = ioq_events(0, ev, 512);
        for (int i = 0; i < n; i++)
            if (ev[i].stream == ioq_stream_number(s) && ev[i].type == IOQ_EV_REOPEN && ev[i].a == 4) followed++;
    }
    check(on_first && st.state == IOQ_STREAM_RUNNING && strcmp(st.device_id, "fake-second") == 0 && session1 == session0 + 1 && followed == 1,
          "default: a stream on \"\" follows the default to another device (opened again on it, IOQ_EV_REOPEN a 4)");
    ioq_test_default_output("fake-second");
    ioq_sleep_ms(100);
    ioq_stream_status_get(s, &st);
    check(st.session == session1 && strcmp(st.device_id, "fake-second") == 0, "default: the same default again: nothing reopens");
    ioq_stream_close(s);
    ioq_test_default_output("fake-endpoint");

    /* keep_running on "": its device fails and does not open again (no default output): FAILED on
       no device, nothing reopened; a default comes: it opens there, once */
    c = out_config(256, 0);
    c.keep_running = 1;
    s = ioq_test_stream_open(&c, &cb, &t);
    ioq_sleep_ms(50);
    ioq_test_default_output("");
    ioq_test_stream_fail(s, 0);
    ioq_sleep_ms(100);
    ioq_stream_status_get(s, &st);
    {
        const int n = ioq_events(0, ev, 512);
        int reopens = 0;
        for (int i = 0; i < n; i++) reopens += ev[i].stream == ioq_stream_number(s) && ev[i].type == IOQ_EV_REOPEN;
        check(st.state == IOQ_STREAM_FAILED && st.error == IOQ_ERR_LOST && !st.device_id[0] && !st.device_name[0] && st.bus == IOQ_BUS_UNKNOWN &&
                  st.recoveries == 0 && reopens == 0 && st.rate == 48000,
              "default: a failed reopen: FAILED on no device (\"\", the null device's timing), no reopen counted or logged");
    }
    ioq_test_default_output("fake-second");
    ioq_sleep_ms(100);
    ioq_stream_status_get(s, &st);
    {
        const int n = ioq_events(0, ev, 512);
        int moved = 0;
        for (int i = 0; i < n; i++) moved += ev[i].stream == ioq_stream_number(s) && ev[i].type == IOQ_EV_REOPEN && ev[i].a == 4;
        check(st.state == IOQ_STREAM_RUNNING && strcmp(st.device_id, "fake-second") == 0 && st.recoveries == 1 && moved == 1,
              "default: then a default comes: opened there (IOQ_EV_REOPEN a 4, one recovery)");
    }
    ioq_stream_close(s);

    /* without keep_running: a stream on "" that did not open, or was lost, opens on the next default */
    c.keep_running = 0;
    ioq_test_default_output("");
    s = ioq_test_stream_open(&c, &cb, &t);
    ioq_stream_status_get(s, &st);
    const int none = st.state == IOQ_STREAM_FAILED && st.error == IOQ_ERR_NOT_FOUND;
    ioq_test_default_output("fake-endpoint");
    ioq_sleep_ms(50);
    ioq_stream_status_get(s, &st);
    const int came = st.state == IOQ_STREAM_RUNNING && strcmp(st.device_id, "fake-endpoint") == 0;
    ioq_test_stream_fail(s, 0);
    ioq_sleep_ms(50);
    ioq_stream_status_get(s, &st);
    const int lost = st.state == IOQ_STREAM_LOST && strcmp(st.device_id, "fake-endpoint") == 0;
    ioq_test_default_output("fake-second");
    ioq_sleep_ms(50);
    ioq_stream_status_get(s, &st);
    check(none && came && lost && st.state == IOQ_STREAM_RUNNING && strcmp(st.device_id, "fake-second") == 0,
          "default: without keep_running, a stream on \"\" that did not open, then one that was lost, opens on the next default");
    ioq_stream_close(s);
    ioq_test_default_output("fake-endpoint");

    /* a null device under any backend: no device, real timing, the test volume */
    c = out_config(256, 0);
    c.null_device = 1;
    memset(&t, 0, sizeof(t));
    t.volume_on = 1;
    t.volume = 0.25f;
    p->expect_gain = 0.25f;
    p->got_first = 0;
    p->mismatch = 0;
    s = ioq_test_stream_open(&c, &cb, &t);
    ioq_sleep_ms(200);
    ioq_stream_status_get(s, &st);
    check(st.state == IOQ_STREAM_RUNNING && st.period == 256 && st.volume == 0.25f && p->mismatch == 0 && strcmp(st.device_id, "null") == 0,
          "null device: runs on its own, the period asked, the test volume exactly");
    ioq_stream_close(s);
    ioq_shutdown();
    free(p);
}

#ifdef _WIN32
/* the 1 ms timer (the system backend, a null device: no device is opened) follows a running device:
 * a stream opened paused holds it from its start, not its open */
static int timer_held(void) {
    int32_t t = -1;
    ioq_rt_info(NULL, &t, NULL);
    return t;
}
static void silent_fn(void* user, float* data, const ioq_block* b) {
    (void)user;
    memset(data, 0, sizeof(float) * (size_t)b->frames * (size_t)b->channels);
}
static void test_timer_session(void) {
    if (ioq_init(IOQ_BACKEND_SYSTEM) != IOQ_OK) {
        check(0, "system: init (for the timer)");
        return;
    }
    ioq_callbacks cb = {silent_fn, NULL, NULL, NULL};
    ioq_stream_config c = out_config(256, 0);
    c.null_device = 1;
    c.paused = 1;
    ioq_stream* s = ioq_stream_open(&c, &cb);
    ioq_stream_status st;
    int opened = 0;
    for (int i = 0; i < 100 && !opened; i++) {
        ioq_sleep_ms(10);
        ioq_stream_status_get(s, &st);
        opened = st.state == IOQ_STREAM_OPENED;
    }
    const int paused = timer_held();
    ioq_stream_start(s);
    int ran = 0;
    for (int i = 0; i < 100 && !ran; i++) {
        ioq_sleep_ms(10);
        ran = timer_held() == 1;
    }
    ioq_stream_close(s);
    check(opened && paused == 0 && ran && timer_held() == 0, "timer: a paused stream holds no 1 ms timer, a started one does, a closed one lets it go");
    ioq_shutdown();
}
#endif

IOQ_API int32_t ioq_selftest(char* report, int32_t report_size) {
    g_rep = report;
    g_cap = report_size;
    g_len = 0;
    g_fail = 0;
    if (g_rep && g_cap > 0) g_rep[0] = 0;
    say("ioquay self-test (API %d, miniaudio %s)", ioq_api_version(), ioq_miniaudio_version());
    if (ioq_backend() != -1) {
        check(0, "the library is in use: not run");
        return g_fail;
    }
    test_ring();
    test_evq();
    test_packets();
    test_alsa_ids();
    test_copy();
    test_timing();
    test_policy();
    test_uninitialised();
    test_null_session();
    test_fake_session();
#ifdef _WIN32
    test_timer_session();
#endif
    say("%d failure%s", g_fail, g_fail == 1 ? "" : "s");
    return g_fail;
}

IOQ_API int32_t ioq_midi_selftest(char* report, int32_t report_size) {
    g_rep = report;
    g_cap = report_size;
    g_len = 0;
    g_fail = 0;
    if (g_rep && g_cap > 0) g_rep[0] = 0;
    say("ioquay MIDI self-test (API %d)", ioq_midi_api_version());
    ioq_selftest_midi(say, check);
    say("%d failure%s", g_fail, g_fail == 1 ? "" : "s");
    return g_fail;
}
