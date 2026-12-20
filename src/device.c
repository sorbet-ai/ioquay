/* SPDX-FileCopyrightText: 2026 Sorbet AI
 * SPDX-License-Identifier: Apache-2.0
 *
 * ioquay's devices and streams (ioquay.h), on miniaudio.
 *
 * Threads:
 *   service thread (this file)  owns the miniaudio contexts and every device: opens and closes
 *       streams for the callers (who wait), enumerates, notices stalls and lost devices, reopens a
 *       stream after a glitch storm or a policy step, polls an exclusive output's system volume,
 *       drains the callbacks' event queues into the event log. COM (multithreaded) lives here;
 *       MMCSS "Pro Audio" at normal priority (Windows).
 *   device threads              each stream's callback: the caller's fn, then this library's last
 *       stages (the exclusive volume, the fade), the post hook, the glitch accounting. They never
 *       lock, allocate or log: atomics and lock-free queues only, and the one system call they make
 *       (raising their MMCSS priority) happens once per thread.
 * Real time (Windows): miniaudio's device threads run at THREAD_PRIORITY_TIME_CRITICAL (the
 * context's threadPriority) and register with MMCSS "Pro Audio" (wasapi.usage); the first callback
 * on each thread raises that task to AVRT_PRIORITY_CRITICAL. timeBeginPeriod(1) is held while a
 * stream is open; the process opts out of power throttling. Exclusive mode is event driven with one
 * device period per buffer (WASAPI double-buffers it). macOS: Core Audio's HAL IO thread is real
 * time already.
 *
 * The test build (IOQ_TESTING: the ioquay_testing_* targets) adds what tests drive, ioquay_test.h:
 * fake endpoints, a test volume, late buffers and a known input on null devices. Its parts here are
 * the #ifdef IOQ_TESTING blocks; the library an app ships has none of them.
 */
#include "ioquay.h"
#include "ioquay_midi.h"
#include "ioquay_util.h"
#include "packets.h"
#include "platform.h"
#include "policy.h"
#ifdef IOQ_TESTING
#include "ioquay_test.h"
#endif

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MA_NO_DECODING
#define MA_NO_ENCODING
#define MA_NO_RESOURCE_MANAGER
#define MA_NO_NODE_GRAPH
#define MA_NO_ENGINE
#define MA_NO_GENERATION
#define MA_ENABLE_ONLY_SPECIFIC_BACKENDS
#define MA_ENABLE_WASAPI
#define MA_ENABLE_COREAUDIO
#define MA_ENABLE_ALSA
#define MA_ENABLE_NULL
/* the sorbet-ai/miniaudio patches (README-sorbet.md there) */
#define MA_WASAPI_EXCLUSIVE_CAPTURE_PREFER_S24
#define MA_WASAPI_SHARED_QUEUE
#define MA_WASAPI_SHARED_PERIOD_AT_LEAST
struct ma_device;
static void cap_packet_hook(struct ma_device* d, uint32_t frames, uint32_t flags, uint64_t pos, uint64_t t);
static void play_time_hook(struct ma_device* d, uint32_t frames, uint64_t t);
#define MA_CAPTURE_PACKET_HOOK(d, n, f, pos, t) cap_packet_hook((struct ma_device*)(d), (uint32_t)(n), (uint32_t)(f), (uint64_t)(pos), (uint64_t)(t))
#define MA_PLAYBACK_TIME_HOOK(d, n, t) play_time_hook((struct ma_device*)(d), (uint32_t)(n), (uint64_t)(t))
#define MINIAUDIO_IMPLEMENTATION
#include "miniaudio.h"

/* The structs' layout of IOQ_API_VERSION (and IOQ_MIDI_API_VERSION): a change here is a version
 * bump (ioq_sizeof gives a binding the same numbers) */
_Static_assert(sizeof(ioq_device) == 560, "ioq_device: 560 bytes");
_Static_assert(sizeof(ioq_stream_config) == 308, "ioq_stream_config: 308 bytes");
_Static_assert(sizeof(ioq_block) == 56, "ioq_block: 56 bytes");
_Static_assert(sizeof(ioq_stream_status) == 672, "ioq_stream_status: 672 bytes");
_Static_assert(sizeof(ioq_event) == 40, "ioq_event: 40 bytes");
_Static_assert(sizeof(ioq_callbacks) == 4 * sizeof(void*), "ioq_callbacks: four pointers");
_Static_assert(sizeof(ioq_midi_device) == 808, "ioq_midi_device: 808 bytes");
_Static_assert(sizeof(ioq_midi_event) == 16, "ioq_midi_event: 16 bytes");

#define IOQ_MAXDEV 64
#define IOQ_MAXSTREAMS 16
#define IOQ_EVLOG 512
#ifdef IOQ_TESTING
#define IOQ_SCRATCH 16384
#define IOQ_FAKE_ID "fake-endpoint"
#endif

#define RE_STORM 1
#define RE_POLICY 2
#define RE_BACK 3
#define RE_DEFAULT 4

struct ioq_stream {
    int number;
    ioq_stream_config cfg;
    ioq_callbacks cb;

    /* service thread */
    ma_device dev;
    int dev_open, on_null; /* on_null: the device failed, the null backend's device runs the callback (keep_running) */
    int started;           /* the device runs (a stream opened paused waits for ioq_stream_start) */
    ioq_policy pol;
    void* evol;    /* an exclusive output's endpoint volume */
    void* wclock;  /* the output's IAudioClock */
    uint32_t wd_count;
    int64_t wd_us, stall_us;
    int timer;

    /* published (under G.lock) */
    ioq_stream_status st;

    /* shared with the device thread */
    volatile uint32_t closing, lost_evt, want_reopen, measure;
    volatile uint32_t callbacks, glitches, late, slow, stalls, failures, recoveries, discont;
    volatile uint32_t vol_bits;   /* float: the volume the callback applies */
    volatile uint32_t tid, rt;
    volatile uint32_t learned_pub, note_pub, tried_pub; /* the policy, as the device thread left it */
    volatile uint32_t ahead_bits; /* float */
    ioq_evq evq;
    ma_spinlock glock; /* the policy and the storm window: the device thread's glitches and the service thread's stalls */

    /* device thread */
    ioq_timing tm;
    int64_t frames;
    int32_t session;
    float vol_cur;
    uint32_t fade_total, fade_done;
    int64_t storm[4];
    uint32_t storm_n;
    int64_t last_reopen_ns;
    ioq_pktq pkts;           /* input: the packets the device handed over, for the blocks they hold */
    int64_t play_pos, play_host_us; /* macOS output: the frame that starts the render in progress, when
                                       it is presented (the hook, same thread) */
    uint32_t clock_n;
    double ahead_s;
    uint32_t ahead_n;
    int period, rate, channels, exclusive; /* what opened */

#ifdef IOQ_TESTING
    ioq_test_stream test;          /* its test setup (ioq_test_stream_open; fake: an output only) */
    uint32_t late_n;               /* device thread: its buffers, for ioq_test_late_buffers */
    uint64_t grid_k, grid_last_ns; /* device thread: the fake endpoint's schedule */
    double tin_phase;              /* device thread: ioq_test_input's sine */
    float* scratch;
#endif
};

static struct {
    int inited;
    int32_t backend;
    ma_context ctx, ctx_null;
    int ctx_null_ok;
    ma_mutex lock; /* the published lists, statuses, the event log */
    ma_mutex call; /* one caller's request at a time */
    ioq_thread thread;
    volatile uint32_t quit, ready; /* ready: 1 running, 2 the audio system did not start */

    /* a request for the service thread: wake when there is one (or quit), done when it ran (and
       once when the thread is ready) */
    void (*req_fn)(void*);
    void* req_arg;
    volatile uint32_t req_pending;
    void *wake, *done;

    ioq_stream* streams[IOQ_MAXSTREAMS];
    int next_number;

    ioq_device caps[IOQ_MAXDEV], plays[IOQ_MAXDEV];
    int ncap, nplay;
    uint32_t devices_gen;

    ioq_event evlog[IOQ_EVLOG];
    uint32_t ev_seq, ev_lost;
    int64_t ev_last_t;

    /* the system's changes (platform.h's watch): the default output's, the default input's, the
       devices'; what the service thread followed, what the app was told (ioq_default_changed,
       ioq_devices_changed) */
    volatile uint32_t watch_gens[3];
    uint32_t followed[2];
    volatile uint32_t told_default, told_devices;
    void* watch;
    int32_t rt_service, power_off; /* (set before ready) */
    volatile uint32_t timer_1ms;    /* (the service thread's, read by ioq_rt_info) */

#ifdef IOQ_TESTING
    volatile uint32_t late_us, late_every, late_out; /* ioq_test_late_buffers */
    volatile uint32_t tin_hz_bits, tin_amp_bits;     /* ioq_test_input */
    char test_default[256];                          /* the fake default output (service thread) */
#endif
} G;

static void copy_str(char* dst, const char* src, size_t cap) {
    size_t n = src ? strlen(src) : 0;
    if (n >= cap) n = cap - 1;
    if (n) memcpy(dst, src, n);
    dst[n] = 0;
}

/* ======================================================================== the service thread's work */

static void run_on_service(void (*fn)(void*), void* arg) {
    ma_mutex_lock(&G.call);
    G.req_fn = fn;
    G.req_arg = arg;
    ioq_st(&G.req_pending, 1);
    ioq_p_signal_set(G.wake);
    ioq_p_signal_wait(G.done, -1);
    ma_mutex_unlock(&G.call);
}

/* ======================================================================== events */

/* the callbacks' 32-bit microsecond stamps, extended against the 64-bit clock (they are at most
 * seconds old when drained) */
static int64_t ev_time(uint32_t t32) {
    int64_t now = ioq_clock_us();
    return now - (int64_t)(uint32_t)((uint32_t)now - t32);
}

static void log_event(ioq_stream* s, int32_t type, int64_t t_us, int32_t a, int32_t b, int32_t c) {
    ma_mutex_lock(&G.lock);
    if (t_us < G.ev_last_t) t_us = G.ev_last_t; /* the queues are drained one after the other: keep the log in order */
    G.ev_last_t = t_us;
    ioq_event* e = &G.evlog[G.ev_seq % IOQ_EVLOG];
    memset(e, 0, sizeof(*e));
    e->seq = ++G.ev_seq;
    e->type = type;
    e->stream = s ? s->number : 0;
    e->capture = s ? s->cfg.capture : 0;
    e->t_us = t_us;
    e->a = a;
    e->b = b;
    e->c = c;
    ma_mutex_unlock(&G.lock);
}

static void drain(ioq_stream* s) {
    ioq_evq_item it;
    while (ioq_evq_pop(&s->evq, &it)) log_event(s, it.type, ev_time(it.t_us), it.a, it.b, it.c);
}

/* ======================================================================== callbacks */

static void* mmcss_handle(ma_device* d) {
#if defined(_WIN32)
    return d->pContext->backend == ma_backend_wasapi ? d->wasapi.hAvrtHandle : NULL;
#else
    (void)d;
    return NULL;
#endif
}

/* once per device thread: its real-time priority (one system call, then never again) */
static void rt_once(ioq_stream* s, ma_device* d) {
    uint32_t t = ioq_p_thread_id();
    if (t == ioq_ld(&s->tid)) return;
    ioq_st(&s->tid, t);
    uint32_t f = d->pContext->backend != ma_backend_null ? (uint32_t)ioq_p_rt_device_thread(mmcss_handle(d)) : 0u;
    ioq_st(&s->rt, f);
    ioq_evq_push(&s->evq, IOQ_EV_RT, ioq_now_us32(), (int32_t)f, 0, 0);
}

#ifdef IOQ_TESTING
/* ioq_test_late_buffers (a null device's thread, before a callback): every every_n-th buffer late.
 * A callback that follows the one before within IOQ_BURST_US is inside the same buffer (as the burst
 * timing counts it): only a buffer's first callback sleeps, before its time is taken. */
static void test_late_buffer(ioq_stream* s, ma_device* d) {
    const uint32_t us = ioq_ld(&G.late_us), every = ioq_ld(&G.late_every);
    if (!us || !every || d->pContext->backend != ma_backend_null) return;
    if (!s->cfg.capture && !ioq_ld(&G.late_out)) return;
    if (s->tm.have && ioq_now_us32() - s->tm.end_us <= IOQ_BURST_US) return;
    if (++s->late_n % every) return;
    ioq_sleep_ms((int)((us + 500) / 1000));
}
#endif

/* a glitch (device thread): counted, noted, and when they keep coming the stream asks to be
 * opened again; an exclusive Bluetooth stream's policy may step its buffer */
static void post_event(ioq_stream* s, int service, int32_t type, int32_t a, int32_t b) {
    if (service) log_event(s, type, ioq_clock_us(), a, b, 0);
    else ioq_evq_push(&s->evq, type, ioq_now_us32(), a, b, 0);
}

/* service: 1 when the service thread calls (a stall), which logs directly (the queue has one
 * producer). The spinlock guards only the policy and the storm window: nothing that can block (the
 * service thread's log_event takes a mutex) runs while the device thread may spin on it. */
static void glitch_from(ioq_stream* s, int service, int32_t type, int64_t t_ns, int32_t a, int32_t b, int policy) {
    ioq_inc(&s->glitches);
    if (type == IOQ_EV_LATE) ioq_inc(&s->late);
    if (type == IOQ_EV_SLOW) ioq_inc(&s->slow);
    post_event(s, service, type, a, b);
    ma_spinlock_lock(&s->glock);
    int stepped = 0, learned = 0;
    if (policy && s->exclusive && !ioq_ld(&s->want_reopen)) {
        const int act = ioq_policy_glitch(&s->pol, t_ns, s->period);
        ioq_st(&s->learned_pub, (uint32_t)s->pol.learned);
        ioq_st(&s->tried_pub, (uint32_t)s->pol.tried);
        if (act != IOQ_POLICY_NONE) {
            learned = s->pol.learned;
            ioq_st(&s->want_reopen, RE_POLICY);
            stepped = 1;
        }
    }
    if (!stepped && s->cfg.reopen_on_storm) {
        /* (on the real clock: a fake endpoint's schedule restarts at every open) */
        const int64_t now = ioq_clock_ns();
        s->storm[s->storm_n++ % 4] = now;
        const int storm = s->storm_n >= 4 && now - s->storm[s->storm_n % 4] < 1000000000ll;
        if (storm && (s->last_reopen_ns == 0 || now - s->last_reopen_ns > 3000000000ll)) {
            s->last_reopen_ns = now;
            ioq_st(&s->want_reopen, RE_STORM);
        }
    }
    ma_spinlock_unlock(&s->glock);
    /* (the reopen is logged after it: the service thread drains the queue once the device thread
       is joined) */
    if (stepped) post_event(s, service, IOQ_EV_POLICY, learned, s->period);
}

static void glitch(ioq_stream* s, int32_t type, int64_t t_ns, int32_t a, int32_t b, int policy) { glitch_from(s, 0, type, t_ns, a, b, policy); }

#ifdef IOQ_TESTING
/* the fake endpoint: when this buffer would come on a radio waking every wake_us */
static void fake_grid(ioq_stream* s, uint32_t n) {
    const double wake_ns = s->test.wake_us * 1e3;
    const uint64_t period_ns = (uint64_t)(1e9 * n / s->rate);
    uint64_t at = (uint64_t)(1e9 * (double)(s->grid_k * n) / s->rate);
    if (wake_ns > 0) at = (uint64_t)(ceil((double)at / wake_ns) * wake_ns);
    if (s->grid_k > 0 && at - s->grid_last_ns > period_ns + period_ns / 2 + 1000000ull)
        glitch(s, IOQ_EV_LATE, (int64_t)at, (int32_t)((at - s->grid_last_ns) / 1000), (int32_t)(period_ns / 1000), 1);
    s->grid_last_ns = at;
    s->grid_k++;
}

/* ioq_test_input: a known sine as a null input (its device gives silence); else x */
static float* test_input(ioq_stream* s, ma_device* d, float* x, ma_uint32 n) {
    const float hz = ioq_ldf(&G.tin_hz_bits);
    const int ch = (int)d->capture.channels;
    if (!x || hz <= 0 || d->pContext->backend != ma_backend_null || !s->scratch || n * (uint32_t)ch > IOQ_SCRATCH * 2) return x;
    const float a = ioq_ldf(&G.tin_amp_bits);
    const double step = 2.0 * 3.14159265358979323846 * hz / (double)d->sampleRate;
    for (ma_uint32 i = 0; i < n; i++) {
        const float v = (float)(a * sin(s->tin_phase));
        for (int c = 0; c < ch; c++) s->scratch[(size_t)i * ch + c] = v;
        s->tin_phase += step;
        if (s->tin_phase > 6.283185307179586) s->tin_phase -= 6.283185307179586;
    }
    return s->scratch;
}
#endif

/* the wake-up's timing (device thread): bursts, late wake-ups, slow callbacks */
static void account(ioq_stream* s, ma_device* d, uint32_t n, int64_t t0_ns) {
    const uint32_t now32 = (uint32_t)(t0_ns / 1000);
    const uint32_t gap = ioq_timing_cb(&s->tm, n, now32);
    if (d->pContext->backend == ma_backend_null) {
#ifdef IOQ_TESTING
        if (s->test.fake && !s->on_null) fake_grid(s, n);
#endif
        return; /* (the null backend's timing is the test machine's: no glitches counted from it) */
    }
    const double period_us = s->rate > 0 ? 1e6 * s->period / s->rate : 0;
    if (period_us <= 0) return;
    if (gap && s->tm.bursts > 1 && gap > 1.5 * period_us + 1000)
        glitch(s, IOQ_EV_LATE, t0_ns, (int32_t)gap, (int32_t)period_us, 1);
    const int64_t took = (ioq_clock_ns() - t0_ns) / 1000;
    if (took > period_us * 7 / 8) glitch(s, IOQ_EV_SLOW, t0_ns, (int32_t)took, (int32_t)period_us, 0);
}

static ioq_stream* stream_of(struct ma_device* dv) {
    ma_device* d = (ma_device*)dv;
    return d ? (ioq_stream*)d->pUserData : NULL;
}

/* the capture thread: every buffer the input device hands over, before its callbacks */
static void cap_packet_hook(struct ma_device* dv, uint32_t n, uint32_t flags, uint64_t pos, uint64_t t) {
    ioq_stream* s = stream_of(dv);
    if (!s || !s->cfg.capture) return;
    int32_t f = 0;
#if defined(_WIN32)
    if (flags & 1u) f |= IOQ_BLOCK_DISCONTINUITY; /* AUDCLNT_BUFFERFLAGS_DATA_DISCONTINUITY */
    if (flags & 4u) f |= IOQ_BLOCK_TIME_ERROR;    /* AUDCLNT_BUFFERFLAGS_TIMESTAMP_ERROR */
#else
    (void)flags;
#endif
    /* the first packet of a session is flagged as a matter of course (there is nothing before it) */
    if (s->pkts.next == 0) f &= ~IOQ_BLOCK_DISCONTINUITY;
    if (f & IOQ_BLOCK_DISCONTINUITY) ioq_inc(&s->discont);
    const int64_t us = t && !(f & IOQ_BLOCK_TIME_ERROR) ? (int64_t)ioq_p_device_time_us(t) : 0;
    ioq_pktq_push(&s->pkts, (int32_t)n, f, (int64_t)pos, us);
    if (s->cb.packet) s->cb.packet(s->cb.user, (int32_t)n, f, (int64_t)pos, us);
}

/* the playback thread (Core Audio): when the buffer about to be rendered is presented */
static void play_time_hook(struct ma_device* dv, uint32_t n, uint64_t t) {
    (void)n;
    ioq_stream* s = stream_of(dv);
    if (!s || s->cfg.capture) return;
    /* (the render's callbacks follow: with fixed periods, several of them) */
    s->play_pos = s->frames;
    s->play_host_us = t ? (int64_t)ioq_p_device_time_us(t) : 0;
}

static void capture_cb(ma_device* d, void* out, const void* in, ma_uint32 n) {
    (void)out;
    ioq_stream* s = (ioq_stream*)d->pUserData;
#ifdef IOQ_TESTING
    test_late_buffer(s, d);
#endif
    const int64_t t0 = ioq_clock_ns();
    rt_once(s, d);
    float* x = (float*)in;
#ifdef IOQ_TESTING
    x = test_input(s, d, x, n);
#endif
    const int ch = (int)d->capture.channels;
    ioq_block b;
    memset(&b, 0, sizeof(b));
    b.host_ns = t0;
    b.frame = s->frames;
    b.frames = (int32_t)n;
    b.channels = ch;
    b.rate = (int32_t)d->sampleRate;
    /* the packets count the device's frames: the block in those (miniaudio resamples when the rate
       asked is not the device's) */
    const int64_t dev_rate = d->capture.internalSampleRate ? (int64_t)d->capture.internalSampleRate : (int64_t)d->sampleRate;
    const int64_t first = dev_rate == (int64_t)d->sampleRate ? s->frames : s->frames * dev_rate / d->sampleRate;
    const int32_t dn = dev_rate == (int64_t)d->sampleRate ? (int32_t)n : (int32_t)((s->frames + n) * dev_rate / d->sampleRate - first);
    b.flags = ioq_pktq_take(&s->pkts, first, dn, (int32_t)dev_rate, &b.dev_pos, &b.dev_us) | (s->on_null ? IOQ_BLOCK_NO_DEVICE : 0);
    b.session = s->session;
    if (x) s->cb.fn(s->cb.user, x, &b);
    s->frames += n;
    ioq_inc(&s->callbacks);
    account(s, d, n, t0);
}

/* where the output plays, by its own clock (WASAPI's IAudioClock, Core Audio's presentation time):
 * every callback while measuring, every 8th otherwise; the smoothed distance from what plays to the
 * callback's first frame */
static void where_it_plays(ioq_stream* s, int64_t t0_ns, ioq_block* b) {
    if (!ioq_ld(&s->measure) && (++s->clock_n & 7u) != 0) return;
    int64_t pos = 0, tus = 0;
#if defined(_WIN32)
    if (!(s->wclock && ioq_p_wasapi_clock_read(s->wclock, s->rate, &pos, &tus))) tus = 0;
#elif defined(__APPLE__)
    pos = s->play_pos; /* the render's first frame is presented at its time stamp */
    tus = s->play_host_us;
#endif
    if (!tus) return;
    b->dev_pos = pos;
    b->dev_us = tus;
    const double ahead = (double)(s->frames - pos) - ((double)(t0_ns / 1000 - tus)) * s->rate / 1e6;
    if (ahead >= 0 && ahead < s->rate) {
        s->ahead_s = s->ahead_n ? s->ahead_s + 0.05 * (ahead - s->ahead_s) : ahead;
        s->ahead_n++;
        if (s->ahead_n > 4) ioq_stf(&s->ahead_bits, (float)s->ahead_s);
    }
}

/* the library's last stages of an output: an exclusive output's system volume (the mixer applies
 * it to a shared one only), ramped over the block when it moves, each step from the start so the
 * ramp ends on the target exactly; then the fade in of an open */
static void last_stages(ioq_stream* s, float* o, ma_uint32 n, int ch) {
    const float t = ioq_ldf(&s->vol_bits), from = s->vol_cur;
    if (t != from) {
        const float span = t - from, len = (float)(n ? n : 1);
        for (ma_uint32 i = 0; i < n; i++) {
            const float g = i + 1 == n ? t : from + span * ((float)(i + 1) / len);
            for (int c = 0; c < ch; c++) o[(size_t)i * ch + c] *= g;
        }
        s->vol_cur = t;
    } else if (t != 1.0f) {
        for (size_t i = 0; i < (size_t)n * ch; i++) o[i] *= t;
    }
    for (ma_uint32 i = 0; i < n && s->fade_done < s->fade_total; i++) {
        const float g = (float)(s->fade_done + 1) / (float)s->fade_total;
        for (int c = 0; c < ch; c++) o[(size_t)i * ch + c] *= g;
        s->fade_done++;
    }
}

static void playback_cb(ma_device* d, void* out, const void* in, ma_uint32 n) {
    (void)in;
    ioq_stream* s = (ioq_stream*)d->pUserData;
#ifdef IOQ_TESTING
    test_late_buffer(s, d);
#endif
    const int64_t t0 = ioq_clock_ns();
    rt_once(s, d);
    const int ch = (int)d->playback.channels;
    float* o = (float*)out;
    ioq_block b;
    memset(&b, 0, sizeof(b));
    b.host_ns = t0;
    b.frame = s->frames;
    b.frames = (int32_t)n;
    b.channels = ch;
    b.rate = (int32_t)d->sampleRate;
    b.flags = s->on_null ? IOQ_BLOCK_NO_DEVICE : 0;
    b.session = s->session;
    where_it_plays(s, t0, &b);
    s->cb.fn(s->cb.user, o, &b);
    last_stages(s, o, n, ch);
    if (s->cb.post) s->cb.post(s->cb.user, o, &b);
    s->frames += n;
    ioq_inc(&s->callbacks);
    account(s, d, n, t0);
}

static void notify_cb(const ma_device_notification* nt) {
    ioq_stream* s = (ioq_stream*)nt->pDevice->pUserData;
    if (!s || nt->type != ma_device_notification_type_stopped) return;
    if (!ioq_ld(&s->closing)) ioq_st(&s->lost_evt, 1);
}

/* ======================================================================== devices */

static int32_t bits_of(ma_format f) {
    switch (f) {
        case ma_format_s16: return 16;
        case ma_format_s24: return 24;
        case ma_format_s32: return 32;
        case ma_format_f32: return -32;
        default: return 0;
    }
}

/* the device's own sample format: the best integer one it lists, else float; the shared and the
 * exclusive formats' rates */
static void native_format(const ma_device_info* info, ioq_device* d) {
    int32_t b = 0, r = 0, c = 0;
    for (ma_uint32 i = 0; i < info->nativeDataFormatCount; i++) {
        const int32_t fb = bits_of(info->nativeDataFormats[i].format);
        const int better = (fb > 0 && (b <= 0 || fb > b)) || (fb < 0 && b == 0);
        if (better) {
            b = fb;
            r = (int32_t)info->nativeDataFormats[i].sampleRate;
            c = (int32_t)info->nativeDataFormats[i].channels;
        }
        if (info->nativeDataFormats[i].flags & MA_DATA_FORMAT_FLAG_EXCLUSIVE_MODE) {
            if (!d->exclusive_rate) d->exclusive_rate = (int32_t)info->nativeDataFormats[i].sampleRate;
        } else if (!d->shared_rate) {
            d->shared_rate = (int32_t)info->nativeDataFormats[i].sampleRate;
        }
    }
    d->native_bits = b;
    d->native_rate = r;
    d->native_channels = c;
}

/* the system's own id in a miniaudio device id: WASAPI's wide endpoint id, Core Audio's UID, the
 * ALSA name */
static const void* native_id(const ma_device_id* id) {
#if defined(_WIN32)
    return id->wasapi;
#elif defined(__APPLE__)
    return id->coreaudio;
#else
    return id->alsa;
#endif
}

static void id_text(const ma_device_id* id, const char* name, char* out) {
    out[0] = 0;
    if (G.backend == IOQ_BACKEND_SYSTEM) ioq_p_id_text(native_id(id), out, 256);
    if (!out[0]) copy_str(out, name, 256);
}

static int32_t bus_of(const ma_device_id* id, const char* name, int capture, int32_t* vid, int32_t* pid) {
    *vid = *pid = 0;
    return G.backend == IOQ_BACKEND_SYSTEM ? ioq_p_bus(native_id(id), name, capture, vid, pid) : IOQ_BUS_UNKNOWN;
}

/* Windows: the device's minimum and default period (frames), from IAudioClient::GetDevicePeriod on
 * a client that is activated but never initialised (nothing opens, nothing plays) */
static void device_periods(ma_device_type type, const ma_device_id* id, int32_t* dmin, int32_t* ddef) {
    *dmin = *ddef = 0;
#if defined(_WIN32)
    if (G.backend != IOQ_BACKEND_SYSTEM) return;
    ma_IMMDevice* dev = NULL;
    if (ma_context_get_MMDevice__wasapi(&G.ctx, type, id, &dev) != MA_SUCCESS || !dev) return;
    ma_IAudioClient* ac = NULL;
    if (SUCCEEDED(ma_IMMDevice_Activate(dev, &MA_IID_IAudioClient, CLSCTX_ALL, NULL, (void**)&ac)) && ac) {
        MA_REFERENCE_TIME def = 0, mn = 0;
        MA_WAVEFORMATEX* wf = NULL;
        double rate = 48000;
        if (SUCCEEDED(ma_IAudioClient_GetMixFormat(ac, &wf)) && wf) {
            rate = wf->nSamplesPerSec;
            ma_context* cx = &G.ctx;
            ma_CoTaskMemFree(cx, wf);
        }
        if (SUCCEEDED(ma_IAudioClient_GetDevicePeriod(ac, &def, &mn))) {
            *dmin = (int32_t)ceil(mn * rate / 1e7 - 1e-6);
            *ddef = (int32_t)ceil(def * rate / 1e7 - 1e-6);
        }
        ma_IAudioClient_Release(ac);
    }
    ma_IMMDevice_Release(dev);
#else
    (void)type;
    (void)id;
#endif
}

#ifdef IOQ_TESTING
/* a fake endpoint's description: smallest period 3 ms, default 10 ms */
static void fake_endpoint(const ioq_stream* s, ioq_device* d) {
    const ioq_stream_config* c = &s->cfg;
    memset(d, 0, sizeof(*d));
    const int rate = c->rate > 0 ? c->rate : 48000;
    copy_str(d->id, c->device[0] ? c->device : G.test_default, sizeof(d->id));
    copy_str(d->name, d->id, sizeof(d->name));
    d->is_default = 1;
    d->bus = s->test.bus;
    d->period_min = rate * 3 / 1000;
    d->period_default = rate / 100;
    d->native_bits = -32;
    d->native_rate = d->shared_rate = d->exclusive_rate = rate;
    d->native_channels = 2;
}
#endif

static void do_enumerate(void* arg) {
    (void)arg;
    static ioq_device caps[IOQ_MAXDEV], plays[IOQ_MAXDEV];
    int nc = 0, np = 0;
    ma_device_info *pp = NULL, *pc = NULL;
    ma_uint32 cp = 0, cc = 0;
    if (ma_context_get_devices(&G.ctx, &pp, &cp, &pc, &cc) == MA_SUCCESS) {
        for (int k = 0; k < 2; k++) {
            const int capture = k == 0;
            ma_device_info* list = capture ? pc : pp;
            const ma_uint32 n = capture ? cc : cp;
            for (ma_uint32 i = 0; i < n; i++) {
                ioq_device* d = capture ? &caps[nc] : &plays[np];
                if ((capture ? nc : np) >= IOQ_MAXDEV) break;
                memset(d, 0, sizeof(*d));
                copy_str(d->name, list[i].name, sizeof(d->name));
                id_text(&list[i].id, list[i].name, d->id);
                d->capture = capture;
                d->is_default = list[i].isDefault ? 1 : 0;
                d->bus = bus_of(&list[i].id, list[i].name, capture, &d->usb_vid, &d->usb_pid);
                if (d->bus != IOQ_BUS_BLUETOOTH)
                    device_periods(capture ? ma_device_type_capture : ma_device_type_playback, &list[i].id, &d->period_min, &d->period_default);
                ma_device_info full;
                if (ma_context_get_device_info(&G.ctx, capture ? ma_device_type_capture : ma_device_type_playback, &list[i].id, &full) == MA_SUCCESS)
                    native_format(&full, d);
                if (capture) nc++;
                else np++;
            }
        }
    }
    ma_mutex_lock(&G.lock);
    const int same = nc == G.ncap && np == G.nplay && memcmp(G.caps, caps, sizeof(ioq_device) * (size_t)nc) == 0 &&
                     memcmp(G.plays, plays, sizeof(ioq_device) * (size_t)np) == 0;
    if (!same) {
        memcpy(G.caps, caps, sizeof(ioq_device) * (size_t)nc);
        memcpy(G.plays, plays, sizeof(ioq_device) * (size_t)np);
        G.ncap = nc;
        G.nplay = np;
        G.devices_gen++;
    }
    ma_mutex_unlock(&G.lock);
}

/* the device a stream asks for: by id, else by exact name; "" the system's default now. 1 with its
 * entry (*listed 1); "" when no default is listed: 1 with *listed 0 (miniaudio's own default). 0 when
 * there is none. The default is resolved here, once per open: the stream opens that device by its
 * id (miniaudio never follows a default itself) and the service thread follows the default
 * (follow_default). */
static int find_device(int capture, const char* want, ma_device_id* id, ma_device_info* info, int* listed) {
    memset(id, 0, sizeof(*id));
    memset(info, 0, sizeof(*info));
    *listed = 0;
    const int named = want[0] != 0;
    ma_device_info *pp = NULL, *pc = NULL;
    ma_uint32 np = 0, nc = 0;
    if (ma_context_get_devices(&G.ctx, &pp, &np, &pc, &nc) != MA_SUCCESS) return !named;
    const ma_device_info* list = capture ? pc : pp;
    const ma_uint32 n = capture ? nc : np;
    for (int pass = 0; pass < 2; pass++)
        for (ma_uint32 i = 0; i < n; i++) {
            char idt[256];
            id_text(&list[i].id, list[i].name, idt);
            const int match = !named ? pass == 0 && list[i].isDefault : strcmp(pass == 0 ? idt : list[i].name, want) == 0;
            if (match) {
                *id = list[i].id;
                *info = list[i];
                *listed = 1;
                return 1;
            }
        }
    return !named;
}

/* after init: what the device really took (its buffer per wake-up) and what the system adds */
static void device_latency(ma_device* d, int capture, int32_t* period, int32_t* buffer, int32_t* lat, int32_t* lat_us) {
    *lat = *lat_us = 0;
    *period = (int32_t)(capture ? d->capture.internalPeriodSizeInFrames : d->playback.internalPeriodSizeInFrames);
    *buffer = (int32_t)(*period * (capture ? d->capture.internalPeriods : d->playback.internalPeriods));
#if defined(_WIN32)
    if (d->pContext->backend == ma_backend_wasapi) {
        const double rate = d->sampleRate > 0 ? d->sampleRate : 48000;
        ma_IAudioClient* ac = (ma_IAudioClient*)(capture ? d->wasapi.pAudioClientCapture : d->wasapi.pAudioClientPlayback);
        const ma_share_mode sm = capture ? d->capture.shareMode : d->playback.shareMode;
        const ma_uint32 actual = capture ? d->wasapi.actualBufferSizeInFramesCapture : d->wasapi.actualBufferSizeInFramesPlayback;
        const ma_uint32 per = capture ? d->wasapi.periodSizeInFramesCapture : d->wasapi.periodSizeInFramesPlayback;
        *period = (int32_t)(sm == ma_share_mode_exclusive ? actual : (per ? per : actual));
        *buffer = (int32_t)actual;
        MA_REFERENCE_TIME l = 0;
        if (ac && SUCCEEDED(ma_IAudioClient_GetStreamLatency(ac, &l))) {
            *lat = (int32_t)(l * rate / 1e7 + 0.5);
            *lat_us = (int32_t)((l + 5) / 10);
        }
    }
#elif defined(__APPLE__)
    if (d->pContext->backend == ma_backend_coreaudio) {
        const uint32_t obj = capture ? d->coreaudio.deviceObjectIDCapture : d->coreaudio.deviceObjectIDPlayback;
        int32_t b = 0, l = 0;
        if (ioq_p_ca_latency(obj, capture, &b, &l)) {
            if (b) *period = *buffer = b;
            *lat = l;
            *lat_us = d->sampleRate > 0 ? (int32_t)((int64_t)l * 1000000 / d->sampleRate) : 0;
        }
    }
#endif
}

/* ======================================================================== streams */

static void timer_follow(void) {
    if (G.backend != IOQ_BACKEND_SYSTEM) return;
    int any = 0;
    for (int i = 0; i < IOQ_MAXSTREAMS; i++)
        if (G.streams[i] && G.streams[i]->dev_open && !G.streams[i]->on_null) any = 1;
    ioq_st(&G.timer_1ms, (uint32_t)ioq_p_timer_1ms(any));
}

static ma_result init_device(ioq_stream* s, ma_context* ctx, const ma_device_id* id, ma_share_mode mode, int period, int rate) {
    const int capture = s->cfg.capture;
    ma_device_config c = ma_device_config_init(capture ? ma_device_type_capture : ma_device_type_playback);
    if (capture) {
        c.capture.pDeviceID = id;
        c.capture.format = ma_format_f32;
        c.capture.channels = (ma_uint32)(s->cfg.channels > 0 ? s->cfg.channels : 2);
        c.capture.shareMode = mode;
    } else {
        c.playback.pDeviceID = id;
        c.playback.format = ma_format_f32;
        c.playback.channels = (ma_uint32)(s->cfg.channels > 0 ? s->cfg.channels : 2);
        c.playback.shareMode = mode;
    }
    c.sampleRate = (ma_uint32)(rate > 0 ? rate : 0);
    if (ctx->backend == ma_backend_null && c.sampleRate == 0) c.sampleRate = 48000;
    c.periodSizeInFrames = (ma_uint32)(period > 0 ? period : 0);
    if (mode == ma_share_mode_exclusive) c.periods = 1; /* event driven, one period per buffer (WASAPI double-buffers it) */
#if defined(__linux__)
    if (ctx->backend == ma_backend_alsa) c.periods = 2;
#endif
    c.noFixedSizedCallback = s->cfg.whole_buffers ? MA_TRUE : MA_FALSE;
    c.performanceProfile = ma_performance_profile_low_latency;
    c.noPreSilencedOutputBuffer = MA_TRUE;
    c.noClip = MA_TRUE;
    c.dataCallback = capture ? capture_cb : playback_cb;
    c.notificationCallback = notify_cb;
    c.pUserData = s;
    c.wasapi.usage = ma_wasapi_usage_pro_audio;
    c.wasapi.noAutoStreamRouting = MA_TRUE; /* (the service thread follows the default: follow_default) */
    c.wasapi.noAutoConvertSRC = MA_TRUE; /* also lets IAudioClient3 low-latency shared mode in */
    c.wasapi.noDefaultQualitySRC = MA_TRUE;
    c.wasapi.sharedPeriodAtLeast = s->cfg.shared_queue > 0 ? MA_TRUE : MA_FALSE;
    c.wasapi.sharedQueueFrames = 0; /* (set once the period is known: wasapi_output) */
    return ma_device_init(ctx, &c, &s->dev);
}

/* uninitialises the stream's device (service thread): joins its thread, no callback after this */
static void uninit_device(ioq_stream* s) {
    ioq_st(&s->closing, 1);
    ma_device_uninit(&s->dev);
    ioq_st(&s->closing, 0);
    s->dev_open = 0;
}

/* the system handles an open holds besides the device: an exclusive output's volume, its clock */
static void drop_handles(ioq_stream* s) {
    ioq_p_endpoint_volume_close(s->evol);
    s->evol = NULL;
    ioq_p_wasapi_clock_close(s->wclock);
    s->wclock = NULL;
    ma_mutex_lock(&G.lock);
    s->st.clock = 0;
    ma_mutex_unlock(&G.lock);
}

/* starts an opened device (service thread); on failure it is closed, with its handles */
static ma_result start_device(ioq_stream* s) {
    const ma_result r = ma_device_start(&s->dev);
    if (r == MA_SUCCESS) {
        s->started = 1;
        if (!s->on_null) {
            ma_mutex_lock(&G.lock);
            s->st.state = IOQ_STREAM_RUNNING;
            ma_mutex_unlock(&G.lock);
        }
        s->wd_count = ioq_ld(&s->callbacks);
        s->wd_us = s->stall_us = ioq_clock_us();
    } else {
        uninit_device(s);
        drop_handles(s); /* (keep_running's null device must not read the dead device's clock or volume) */
    }
    timer_follow();
    return r;
}

/* what an open found (service thread): the device for the status, why it is not exclusive, and an
 * error of this library's (0: miniaudio's result says why) */
typedef struct {
    char id[256], name[256];
    int32_t bus, dmin, ddef, excl_result, err;
} opening;

#ifdef IOQ_TESTING
/* a fake endpoint: a null device with a fake endpoint's description and the policy */
static ma_result open_fake(ioq_stream* s, opening* o) {
    ioq_device fd;
    fake_endpoint(s, &fd);
    copy_str(o->id, fd.id, sizeof(o->id));
    copy_str(o->name, fd.name, sizeof(o->name));
    o->bus = fd.bus;
    o->dmin = fd.period_min;
    o->ddef = fd.period_default;
    ioq_policy_device(&s->pol, o->id, o->bus, s->cfg.learned);
    const int f = ioq_policy_frames(&s->pol, s->cfg.period, o->dmin, o->ddef);
    s->exclusive = s->cfg.exclusive && !ioq_policy_shared_only(&s->pol);
    if (s->cfg.exclusive && !s->exclusive) o->excl_result = IOQ_EXCL_POLICY;
    return init_device(s, &G.ctx_null, NULL, ma_share_mode_shared, s->exclusive ? f : o->ddef, s->cfg.rate);
}
#endif

/* a null device of the null backend's for the stream, at a period and rate (0: 256 frames, 48 kHz):
 * the null_device config's, and keep_running's without its device */
static ma_result init_null(ioq_stream* s, int period, int rate) {
    return init_device(s, &G.ctx_null, NULL, ma_share_mode_shared, period > 0 ? period : 256, rate);
}

static ma_result open_null_device(ioq_stream* s, opening* o) {
    copy_str(o->id, "null", sizeof(o->id));
    copy_str(o->name, "no audio device", sizeof(o->name));
    return init_null(s, s->cfg.period, s->cfg.rate);
}

/* a device of the system (of the null backend's, under IOQ_BACKEND_NULL): exclusive when asked and
 * the policy and its volume allow, else shared */
static ma_result open_system(ioq_stream* s, opening* o) {
    const int capture = s->cfg.capture;
    ma_device_id id;
    ma_device_info info;
    int listed;
    if (!find_device(capture, s->cfg.device, &id, &info, &listed)) {
        o->err = IOQ_ERR_NOT_FOUND;
        return MA_DOES_NOT_EXIST;
    }
    if (capture && G.backend == IOQ_BACKEND_SYSTEM) {
        /* macOS asks the user before an app may use audio input */
        const int mic = ioq_p_mic_status();
        if (mic == 0 || mic == 1 || mic == 2) {
            if (mic == 0) ioq_p_mic_request();
            o->err = IOQ_ERR_PERMISSION;
            return MA_ACCESS_DENIED;
        }
    }
    const ma_device_id* pid = listed ? &id : NULL; /* NULL: no default is listed, miniaudio's own */
    device_periods(capture ? ma_device_type_capture : ma_device_type_playback, pid, &o->dmin, &o->ddef);
    int want_excl = s->cfg.exclusive && G.backend == IOQ_BACKEND_SYSTEM;
#if !defined(_WIN32)
    if (want_excl) o->excl_result = IOQ_EXCL_NA;
    want_excl = 0;
#endif
    if (want_excl) {
        char k[256];
        int32_t vid, usb_pid;
        id_text(&id, info.name, k);
        ioq_policy_device(&s->pol, k, bus_of(&id, info.name, capture, &vid, &usb_pid), s->cfg.learned);
        if (ioq_policy_shared_only(&s->pol)) {
            o->excl_result = IOQ_EXCL_POLICY;
            want_excl = 0;
        }
    }
#if defined(_WIN32)
    if (want_excl && !capture) {
        /* exclusive bypasses the Windows mixer and its volume: the callback applies the volume, so
           an output whose volume cannot be read plays shared */
        s->evol = ioq_p_endpoint_volume_open(pid ? pid->wasapi : NULL);
        if (!s->evol) {
            o->excl_result = IOQ_EXCL_NO_VOLUME;
            want_excl = 0;
        }
    }
#endif
    ma_result r = MA_ERROR;
    if (want_excl) {
        r = init_device(s, &G.ctx, pid, ma_share_mode_exclusive, ioq_policy_frames(&s->pol, s->cfg.period, o->dmin, o->ddef), s->cfg.rate);
        if (r == MA_SUCCESS) {
            s->exclusive = 1;
        } else {
            o->excl_result = r == MA_BUSY ? IOQ_EXCL_BUSY : r; /* (WASAPI's AUDCLNT_E_DEVICE_IN_USE is MA_BUSY) */
            drop_handles(s);
        }
    }
    if (r != MA_SUCCESS) r = init_device(s, &G.ctx, pid, ma_share_mode_shared, s->cfg.period, s->cfg.rate);
    if (r != MA_SUCCESS) return r;
    /* what opened */
    const ma_device_id* did = capture ? &s->dev.capture.id : &s->dev.playback.id;
    const char* dname = capture ? s->dev.capture.name : s->dev.playback.name;
    int32_t vid, usb_pid;
    id_text(did, dname, o->id);
    copy_str(o->name, dname, sizeof(o->name));
    o->bus = bus_of(did, dname, capture, &vid, &usb_pid);
    return MA_SUCCESS;
}

#if defined(_WIN32)
/* a WASAPI output, after its init (service thread): a shared one's queue limit, and its clock */
static void wasapi_output(ioq_stream* s, int32_t ddef) {
    if (s->dev.pContext->backend != ma_backend_wasapi || s->cfg.capture) return;
    if (s->cfg.shared_queue > 0 && !s->exclusive) {
        /* periods queued at most: IAudioClient3's engine period, else (IAudioClient) at least the
           device's default period, which the engine takes at each pass */
        ma_uint32 per = s->dev.wasapi.periodSizeInFramesPlayback;
        if (!s->dev.wasapi.sharedLowLatencyPlayback && ddef > 0 && per < (ma_uint32)ddef) per = (ma_uint32)ddef;
        s->dev.wasapi.sharedQueueFrames = (ma_uint32)s->cfg.shared_queue * per;
        s->period = (int)per; /* (what the app writes per wake-up) */
    }
    s->wclock = ioq_p_wasapi_clock_open(s->dev.wasapi.pAudioClientPlayback);
}
#endif

/* the device thread's state for a session of a device just opened (service thread; no callback
 * runs yet): frames from 0, the timing, the fade, the volume */
static void begin_session(ioq_stream* s) {
    const int capture = s->cfg.capture;
    memset(&s->tm, 0, sizeof(s->tm));
    s->tm.preroll = !capture;
    s->frames = 0;
    s->session++;
    ioq_pktq_reset(&s->pkts);
    s->play_pos = s->play_host_us = 0;
    s->clock_n = 0;
    s->ahead_s = 0;
    s->ahead_n = 0;
    ioq_stf(&s->ahead_bits, 0);
#ifdef IOQ_TESTING
    s->grid_k = s->grid_last_ns = 0;
#endif
    s->fade_total = s->cfg.fade_in_ms > 0 ? (uint32_t)((int64_t)s->cfg.fade_in_ms * s->rate / 1000) : 0;
    s->fade_done = 0;
    ioq_st(&s->tid, 0);
    ioq_st(&s->rt, 0);
    ioq_st(&s->lost_evt, 0);
    ioq_st(&s->want_reopen, 0); /* (a reopen asked of the device before is done: this is a new one) */
    ioq_st(&s->learned_pub, (uint32_t)s->pol.learned);
    ioq_st(&s->tried_pub, (uint32_t)s->pol.tried);
    float v = 1.0f;
    if (s->evol) {
        const float rv = ioq_p_endpoint_volume_read(s->evol);
        v = rv < 0 ? 0.0f : rv; /* (unreadable: silent rather than loud, as service_stream) */
    }
#ifdef IOQ_TESTING
    if (!s->on_null && !capture && s->dev.pContext->backend == ma_backend_null && s->test.volume_on) v = s->test.volume;
#endif
    ioq_stf(&s->vol_bits, v);
    s->vol_cur = v; /* the first block starts at the volume */
}

/* a device opened (service thread): what it took, published */
static void opened(ioq_stream* s, const opening* o) {
    const int capture = s->cfg.capture;
    s->dev_open = 1;
    s->rate = (int)s->dev.sampleRate;
    s->channels = (int)(capture ? s->dev.capture.channels : s->dev.playback.channels);
    int32_t period = 0, buffer = 0, lat = 0, lat_us = 0;
    device_latency(&s->dev, capture, &period, &buffer, &lat, &lat_us);
    s->period = period;
#if defined(_WIN32)
    wasapi_output(s, o->ddef);
#endif
    begin_session(s);
    ma_mutex_lock(&G.lock);
    ioq_stream_status* st = &s->st;
    st->state = IOQ_STREAM_OPENED; /* (RUNNING once started) */
    st->error = IOQ_OK;
    st->os_result = 0;
    copy_str(st->device_id, o->id, sizeof(st->device_id));
    copy_str(st->device_name, o->name, sizeof(st->device_name));
    st->rate = s->rate;
    st->channels = s->channels;
    st->bits = bits_of(capture ? s->dev.capture.internalFormat : s->dev.playback.internalFormat);
    st->exclusive = s->exclusive;
    st->period = s->period;
    st->buffer = buffer;
    st->stream_latency = lat;
    st->stream_latency_us = lat_us;
    st->period_min = o->dmin;
    st->period_default = o->ddef;
    st->bus = o->bus;
    st->excl_result = o->excl_result;
    st->clock = s->wclock != NULL;
    st->note = ioq_policy_note(&s->pol, s->cfg.exclusive);
    st->session = s->session;
    ma_mutex_unlock(&G.lock);
    log_event(s, IOQ_EV_OPEN, ioq_clock_us(), buffer, s->exclusive, s->rate);
}

static void open_failed(ioq_stream* s, int32_t err, int32_t os_result, int32_t excl_result) {
    drop_handles(s);
    ma_mutex_lock(&G.lock);
    s->st.state = IOQ_STREAM_FAILED;
    s->st.error = err;
    s->st.os_result = os_result;
    s->st.excl_result = excl_result;
    ma_mutex_unlock(&G.lock);
    log_event(s, IOQ_EV_FAILED, ioq_clock_us(), os_result, err, 0);
}

/* opens the stream's device (service thread) and starts it, unless it waits for ioq_stream_start */
static void open_device(ioq_stream* s) {
    opening o;
    memset(&o, 0, sizeof(o));
    s->exclusive = 0;
    s->on_null = 0;
    s->started = 0;
#ifdef IOQ_TESTING
    const int fake = s->test.fake;
#else
    const int fake = 0;
#endif
    ma_result r;
    if ((fake || s->cfg.null_device) && !G.ctx_null_ok) {
        o.err = IOQ_ERR_NO_CONTEXT; /* (never the system's device instead) */
        r = MA_ERROR;
#ifdef IOQ_TESTING
    } else if (fake) {
        r = open_fake(s, &o);
#endif
    } else if (s->cfg.null_device) {
        r = open_null_device(s, &o);
    } else {
        r = open_system(s, &o);
    }
    if (r == MA_SUCCESS) {
        opened(s, &o);
        if (s->cfg.paused) {
            timer_follow();
            return;
        }
        r = start_device(s);
    }
    if (r != MA_SUCCESS) open_failed(s, o.err ? o.err : IOQ_ERR_OPEN, o.err ? 0 : r, o.excl_result);
}

static void close_device(ioq_stream* s) {
    if (s->dev_open) uninit_device(s);
    drop_handles(s);
    drain(s);
    timer_follow();
}

/* without a device: the null backend's device runs the callback in real time (keep_running), at
 * the rate and period the stream had (none opened yet: the ones asked); the status keeps the
 * failure and says the timing; started unless the stream waits for ioq_stream_start */
static void open_null(ioq_stream* s) {
    if (!G.ctx_null_ok) return;
    if (init_null(s, s->period > 0 ? s->period : s->cfg.period, s->rate > 0 ? s->rate : s->cfg.rate) != MA_SUCCESS) return;
    s->dev_open = 1;
    s->on_null = 1;
    s->exclusive = 0;
    s->rate = (int)s->dev.sampleRate;
    s->channels = (int)(s->cfg.capture ? s->dev.capture.channels : s->dev.playback.channels);
    int32_t period = 0, buffer = 0, lat = 0, lat_us = 0;
    device_latency(&s->dev, s->cfg.capture, &period, &buffer, &lat, &lat_us);
    s->period = period;
    begin_session(s);
    ma_mutex_lock(&G.lock);
    ioq_stream_status* st = &s->st;
    st->rate = s->rate;
    st->channels = s->channels;
    st->bits = -32;
    st->exclusive = 0;
    st->period = period;
    st->buffer = buffer;
    st->stream_latency = st->stream_latency_us = 0;
    st->session = s->session;
    ma_mutex_unlock(&G.lock);
    if (s->cfg.paused) return;
    if (start_device(s) != MA_SUCCESS) s->on_null = 0;
}

typedef struct {
    const ioq_stream_config* cfg;
    const ioq_callbacks* cb;
#ifdef IOQ_TESTING
    const ioq_test_stream* test; /* NULL: none */
#endif
    ioq_stream* out;
} open_req;

static void do_open(void* arg) {
    open_req* q = (open_req*)arg;
    int slot = -1;
    for (int i = 0; i < IOQ_MAXSTREAMS && slot < 0; i++)
        if (!G.streams[i]) slot = i;
    if (slot < 0) return;
    ioq_stream* s = (ioq_stream*)calloc(1, sizeof(ioq_stream));
    if (!s) return;
    s->cfg = *q->cfg;
    s->cfg.device[sizeof(s->cfg.device) - 1] = 0;
    s->cb = *q->cb;
    s->number = ++G.next_number;
#ifdef IOQ_TESTING
    if (q->test) s->test = *q->test;
    if (s->cfg.capture) s->test.fake = 0; /* (an output only) */
    s->scratch = (float*)calloc(IOQ_SCRATCH * 2, sizeof(float));
#endif
    ioq_stf(&s->vol_bits, 1.0f);
    s->st.capture = s->cfg.capture;
    ma_mutex_lock(&G.lock);
    G.streams[slot] = s;
    ma_mutex_unlock(&G.lock);
    open_device(s);
    if (!s->dev_open && s->cfg.keep_running) open_null(s);
    q->out = s;
}

static void do_close(void* arg) {
    ioq_stream* s = (ioq_stream*)arg;
    close_device(s);
    ma_mutex_lock(&G.lock);
    for (int i = 0; i < IOQ_MAXSTREAMS; i++)
        if (G.streams[i] == s) G.streams[i] = NULL;
    G.ev_lost += ioq_ld(&s->evq.lost); /* (ioq_events_lost never goes down) */
    ma_mutex_unlock(&G.lock);
#ifdef IOQ_TESTING
    free(s->scratch);
#endif
    free(s);
}

/* one stream's upkeep (service thread) */
static void service_stream(ioq_stream* s) {
    drain(s);
    const int64_t now = ioq_clock_us();
    if (!s->dev_open || !s->started) return;
    const uint32_t cnt = ioq_ld(&s->callbacks);
    if (cnt != s->wd_count) {
        s->wd_count = cnt;
        s->wd_us = s->stall_us = now;
    } else if (!s->on_null && now - s->stall_us >= 200000) {
        /* no wake-up for 200 ms: the stream stalled (again every 200 ms while it lasts) */
        s->stall_us = now;
        ioq_inc(&s->stalls);
        glitch_from(s, 1, IOQ_EV_STALL, now * 1000, (int32_t)(now - s->wd_us), 0, 1);
    }
    uint32_t re = ioq_ld(&s->want_reopen);
    /* (nothing but this thread stops a device: stopped is the device's own doing) */
    const int lost = ioq_ld(&s->lost_evt) || ma_device_get_state(&s->dev) == ma_device_state_stopped;
    if (lost && !s->on_null) {
        ioq_inc(&s->failures);
        log_event(s, IOQ_EV_FAILED, now, 0, IOQ_ERR_LOST, 0);
        close_device(s);
        if (s->cfg.keep_running) {
            /* once more on the system (a format change, the default moved), else without a device */
            open_device(s);
            if (s->dev_open) {
                ioq_inc(&s->recoveries);
                log_event(s, IOQ_EV_REOPEN, ioq_clock_us(), RE_BACK, 0, 0);
                return;
            }
            open_null(s);
            ma_mutex_lock(&G.lock);
            s->st.state = IOQ_STREAM_FAILED;
            s->st.error = IOQ_ERR_LOST;
            ma_mutex_unlock(&G.lock);
        } else {
            ma_mutex_lock(&G.lock);
            s->st.state = IOQ_STREAM_LOST;
            s->st.error = IOQ_ERR_LOST;
            ma_mutex_unlock(&G.lock);
        }
        return;
    }
    if (re && !s->on_null) {
        close_device(s);
        ioq_st(&s->want_reopen, 0);
        ioq_inc(&s->recoveries);
        s->cfg.learned = s->pol.learned; /* (a policy step: the buffer it learned) */
        log_event(s, IOQ_EV_REOPEN, ioq_clock_us(), (int32_t)re, s->pol.learned, 0);
        open_device(s);
        if (!s->dev_open && s->cfg.keep_running) open_null(s);
        return;
    }
    if (s->evol && s->exclusive) {
        const float v = ioq_p_endpoint_volume_read(s->evol);
        ioq_stf(&s->vol_bits, v < 0 ? 0.0f : v); /* (unreadable now: silent rather than loud) */
    }
}

/* the text id of the device a stream on "" would open now ("": none is listed) */
static void default_now(const ioq_stream* s, char* out) {
#ifdef IOQ_TESTING
    if (s->test.fake) {
        copy_str(out, G.test_default, 256);
        return;
    }
#endif
    ma_device_id id;
    ma_device_info info;
    int listed = 0;
    out[0] = 0;
    if (find_device(s->cfg.capture, "", &id, &info, &listed) && listed) id_text(&id, info.name, out);
}

/* a stream on "" when the system's default of its kind changed (service thread): opened again on
 * the new default when it is another device (a keep_running stream without a device tries it too) */
static void follow_default(ioq_stream* s) {
    if (s->cfg.device[0] || s->cfg.null_device || !s->dev_open) return;
    char now[256];
    default_now(s, now);
    if (!now[0]) return;
    ma_mutex_lock(&G.lock);
    const int same = !s->on_null && strcmp(now, s->st.device_id) == 0;
    ma_mutex_unlock(&G.lock);
    if (same) return;
    close_device(s);
    open_device(s);
    if (!s->dev_open && s->cfg.keep_running) open_null(s);
    log_event(s, IOQ_EV_REOPEN, ioq_clock_us(), RE_DEFAULT, 0, 0);
}

static void follow_defaults(void) {
    for (int k = 0; k < 2; k++) {
        const uint32_t g = ioq_ld(&G.watch_gens[k]);
        if (g == G.followed[k]) continue;
        G.followed[k] = g;
        for (int i = 0; i < IOQ_MAXSTREAMS; i++)
            if (G.streams[i] && G.streams[i]->cfg.capture == k) follow_default(G.streams[i]);
    }
}

static void service_main(void* arg) {
    (void)arg;
    const int com = ioq_p_com_init();
    ma_backend backends[1];
#if defined(_WIN32)
    backends[0] = ma_backend_wasapi;
#elif defined(__APPLE__)
    backends[0] = ma_backend_coreaudio;
#else
    backends[0] = ma_backend_alsa;
#endif
    if (G.backend != IOQ_BACKEND_SYSTEM) backends[0] = ma_backend_null;
    if (G.backend == IOQ_BACKEND_SYSTEM) {
        G.rt_service = ioq_p_rt_service_thread();
        G.power_off = ioq_p_power_throttling_off();
    }
    ma_context_config cc = ma_context_config_init();
    cc.threadPriority = ma_thread_priority_realtime;
    if (ma_context_init(backends, 1, &cc, &G.ctx) != MA_SUCCESS) {
        ioq_p_com_done(com);
        ioq_st(&G.ready, 2);
        ioq_p_signal_set(G.done);
        return;
    }
    ma_backend nb[1] = {ma_backend_null};
    G.ctx_null_ok = ma_context_init(nb, 1, &cc, &G.ctx_null) == MA_SUCCESS;
    if (G.backend == IOQ_BACKEND_SYSTEM) G.watch = ioq_p_default_watch_start(G.watch_gens);
    do_enumerate(NULL);
    ioq_st(&G.ready, 1);
    ioq_p_signal_set(G.done);
    while (!ioq_ld(&G.quit)) {
        if (ioq_ld(&G.req_pending)) {
            ioq_st(&G.req_pending, 0);
            G.req_fn(G.req_arg);
            ioq_p_signal_set(G.done);
        }
        follow_defaults();
        for (int i = 0; i < IOQ_MAXSTREAMS; i++)
            if (G.streams[i]) service_stream(G.streams[i]);
        ioq_p_signal_wait(G.wake, 5); /* (the streams' upkeep every 5 ms, a request at once) */
    }
    for (int i = 0; i < IOQ_MAXSTREAMS; i++)
        if (G.streams[i]) do_close(G.streams[i]);
    if (G.watch) ioq_p_default_watch_stop(G.watch);
    G.watch = NULL;
    if (G.ctx_null_ok) ma_context_uninit(&G.ctx_null);
    ma_context_uninit(&G.ctx);
    if (G.backend == IOQ_BACKEND_SYSTEM) ioq_p_timer_1ms(0);
    ioq_p_com_done(com);
}

/* ======================================================================== API */

IOQ_API int32_t ioq_api_version(void) { return IOQ_API_VERSION; }
IOQ_API const char* ioq_miniaudio_version(void) { return MA_VERSION_STRING; }
IOQ_API int32_t ioq_sizeof(int32_t which) {
    switch (which) {
        case 0: return (int32_t)sizeof(ioq_device);
        case 1: return (int32_t)sizeof(ioq_stream_config);
        case 2: return (int32_t)sizeof(ioq_block);
        case 3: return (int32_t)sizeof(ioq_stream_status);
        case 4: return (int32_t)sizeof(ioq_event);
        case 5: return (int32_t)sizeof(ioq_callbacks);
        default: return 0;
    }
}

/* what carries over a shutdown and an init: the event log's numbering (a cursor stays valid), the
 * streams' numbers, the device list and its generation, the events lost */
static struct {
    uint32_t ev_seq, ev_lost, devices_gen;
    int next_number;
    ioq_device caps[IOQ_MAXDEV], plays[IOQ_MAXDEV];
    int ncap, nplay;
    int32_t backend; /* (the list is that backend's) */
} G_kept;

IOQ_API int32_t ioq_init(int32_t backend) {
    if (backend != IOQ_BACKEND_SYSTEM && backend != IOQ_BACKEND_NULL) return IOQ_ERR_BAD_ARG;
    if (G.inited) return IOQ_OK;
    memset(&G, 0, sizeof(G));
    G.ev_seq = G_kept.ev_seq;
    G.ev_lost = G_kept.ev_lost;
    G.devices_gen = G_kept.devices_gen;
    G.next_number = G_kept.next_number;
    if (backend == G_kept.backend) {
        memcpy(G.caps, G_kept.caps, sizeof(G.caps));
        memcpy(G.plays, G_kept.plays, sizeof(G.plays));
        G.ncap = G_kept.ncap;
        G.nplay = G_kept.nplay;
    }
    G.backend = backend;
#ifdef IOQ_TESTING
    copy_str(G.test_default, IOQ_FAKE_ID, sizeof(G.test_default));
#endif
    if (ma_mutex_init(&G.lock) != MA_SUCCESS) return IOQ_ERR_NO_CONTEXT;
    if (ma_mutex_init(&G.call) != MA_SUCCESS) {
        ma_mutex_uninit(&G.lock);
        return IOQ_ERR_NO_CONTEXT;
    }
    G.wake = ioq_p_signal_new();
    G.done = ioq_p_signal_new();
    if (G.wake && G.done) G.thread = ioq_p_thread_start(service_main, NULL);
    if (G.thread) ioq_p_signal_wait(G.done, -1); /* ready, or failed */
    if (!G.thread || ioq_ld(&G.ready) != 1) {
        ioq_p_thread_join(G.thread); /* (it has returned) */
        ioq_p_signal_free(G.wake);
        ioq_p_signal_free(G.done);
        ma_mutex_uninit(&G.call);
        ma_mutex_uninit(&G.lock);
        memset(&G, 0, sizeof(G));
        return IOQ_ERR_NO_CONTEXT;
    }
    G.inited = 1;
    return IOQ_OK;
}

IOQ_API void ioq_shutdown(void) {
    if (!G.inited) return;
    ioq_st(&G.quit, 1);
    ioq_p_signal_set(G.wake);
    ioq_p_thread_join(G.thread);
    ioq_p_signal_free(G.wake);
    ioq_p_signal_free(G.done);
    ma_mutex_uninit(&G.call);
    ma_mutex_uninit(&G.lock);
    G_kept.ev_seq = G.ev_seq;
    G_kept.ev_lost = G.ev_lost;
    G_kept.devices_gen = G.devices_gen;
    G_kept.next_number = G.next_number;
    memcpy(G_kept.caps, G.caps, sizeof(G.caps));
    memcpy(G_kept.plays, G.plays, sizeof(G.plays));
    G_kept.ncap = G.ncap;
    G_kept.nplay = G.nplay;
    G_kept.backend = G.backend;
    G.inited = 0;
}

IOQ_API int32_t ioq_backend(void) { return G.inited ? G.backend : -1; }

IOQ_API uint32_t ioq_enumerate(void) {
    if (!G.inited) return 0;
    run_on_service(do_enumerate, NULL);
    ma_mutex_lock(&G.lock);
    const uint32_t g = G.devices_gen;
    ma_mutex_unlock(&G.lock);
    return g;
}

IOQ_API int32_t ioq_device_count(int32_t capture) {
    if (!G.inited) return 0;
    ma_mutex_lock(&G.lock);
    const int n = capture ? G.ncap : G.nplay;
    ma_mutex_unlock(&G.lock);
    return n;
}

IOQ_API int32_t ioq_device_get(int32_t capture, int32_t i, ioq_device* out) {
    if (!G.inited) return IOQ_ERR_NOT_INITIALISED;
    if (!out) return IOQ_ERR_BAD_ARG;
    ma_mutex_lock(&G.lock);
    const int n = capture ? G.ncap : G.nplay;
    int32_t rc = IOQ_ERR_BAD_ARG;
    if (i >= 0 && i < n) {
        *out = capture ? G.caps[i] : G.plays[i];
        rc = IOQ_OK;
    }
    ma_mutex_unlock(&G.lock);
    return rc;
}

/* 1 when the count moved since what the app was told */
static int32_t told(volatile uint32_t* gen, volatile uint32_t* seen) {
    const uint32_t g = ioq_ld(gen);
    if (!G.inited || g == ioq_ld(seen)) return 0;
    ioq_st(seen, g);
    return 1;
}

IOQ_API int32_t ioq_default_changed(void) { return told(&G.watch_gens[0], &G.told_default); }
IOQ_API int32_t ioq_devices_changed(void) { return told(&G.watch_gens[2], &G.told_devices); }

IOQ_API ioq_stream* ioq_stream_open(const ioq_stream_config* c, const ioq_callbacks* cb) {
    if (!G.inited || !c || !cb || !cb->fn) return NULL;
    open_req q;
    memset(&q, 0, sizeof(q));
    q.cfg = c;
    q.cb = cb;
    run_on_service(do_open, &q);
    return q.out;
}

IOQ_API void ioq_stream_close(ioq_stream* s) {
    if (!G.inited || !s) return;
    run_on_service(do_close, s);
}

typedef struct {
    ioq_stream* s;
    int32_t rc;
} start_req;

static void do_start(void* arg) {
    start_req* q = (start_req*)arg;
    ioq_stream* s = q->s;
    q->rc = IOQ_OK;
    s->cfg.paused = 0; /* started: every reopen from now on starts it too */
    if (!s->dev_open) {
        /* it did not open (and keeps no null device): why */
        ma_mutex_lock(&G.lock);
        q->rc = s->st.error ? s->st.error : IOQ_ERR_OPEN;
        ma_mutex_unlock(&G.lock);
        return;
    }
    if (s->started) return;
    const ma_result r = start_device(s);
    if (r == MA_SUCCESS) return;
    q->rc = IOQ_ERR_OPEN;
    ma_mutex_lock(&G.lock);
    s->st.state = IOQ_STREAM_FAILED;
    s->st.error = IOQ_ERR_OPEN;
    s->st.os_result = r;
    ma_mutex_unlock(&G.lock);
    log_event(s, IOQ_EV_FAILED, ioq_clock_us(), r, IOQ_ERR_OPEN, 0);
    if (s->cfg.keep_running) open_null(s);
}

IOQ_API int32_t ioq_stream_start(ioq_stream* s) {
    if (!G.inited) return IOQ_ERR_NOT_INITIALISED;
    if (!s) return IOQ_ERR_BAD_ARG;
    start_req q = {s, IOQ_OK};
    run_on_service(do_start, &q);
    return q.rc;
}

IOQ_API void ioq_stream_measure(ioq_stream* s, int32_t on) {
    if (s) ioq_st(&s->measure, on ? 1u : 0u);
}

IOQ_API int32_t ioq_stream_number(ioq_stream* s) { return s ? s->number : 0; }

IOQ_API int32_t ioq_stream_status_get(ioq_stream* s, ioq_stream_status* out) {
    if (!G.inited) return IOQ_ERR_NOT_INITIALISED;
    if (!s || !out) return IOQ_ERR_BAD_ARG;
    ma_mutex_lock(&G.lock);
    *out = s->st;
    ma_mutex_unlock(&G.lock);
    out->volume = ioq_ldf(&s->vol_bits);
    out->rt = (int32_t)ioq_ld(&s->rt);
    out->learned = (int32_t)ioq_ld(&s->learned_pub);
    out->tried = (int32_t)ioq_ld(&s->tried_pub);
    out->callbacks = ioq_ld(&s->callbacks);
    out->glitches = ioq_ld(&s->glitches);
    out->late = ioq_ld(&s->late);
    out->slow = ioq_ld(&s->slow);
    out->stalls = ioq_ld(&s->stalls);
    out->failures = ioq_ld(&s->failures);
    out->recoveries = ioq_ld(&s->recoveries);
    out->discontinuities = ioq_ld(&s->discont);
    out->nominal_us = ioq_ld(&s->tm.st_nominal_us);
    out->max_gap_us = ioq_ld(&s->tm.st_max_gap_us);
    out->recent_gap_us = ioq_ld(&s->tm.st_recent_gap_us);
    out->burst = ioq_ld(&s->tm.st_burst);
    out->burst_max = ioq_ld(&s->tm.st_burst_max);
    out->ahead = ioq_ldf(&s->ahead_bits);
    return IOQ_OK;
}

IOQ_API int32_t ioq_events(uint32_t after_seq, ioq_event* out, int32_t max) {
    if (!G.inited || !out || max <= 0) return 0;
    ma_mutex_lock(&G.lock);
    uint32_t first = G.ev_seq > IOQ_EVLOG ? G.ev_seq - IOQ_EVLOG + 1 : 1;
    if (after_seq + 1 > first) first = after_seq + 1;
    int32_t n = 0;
    for (uint32_t q = first; q <= G.ev_seq && n < max; q++) out[n++] = G.evlog[(q - 1) % IOQ_EVLOG];
    ma_mutex_unlock(&G.lock);
    return n;
}

IOQ_API uint32_t ioq_events_lost(void) {
    if (!G.inited) return 0;
    uint32_t n = 0;
    ma_mutex_lock(&G.lock);
    for (int i = 0; i < IOQ_MAXSTREAMS; i++)
        if (G.streams[i]) n += ioq_ld(&G.streams[i]->evq.lost);
    n += G.ev_lost;
    ma_mutex_unlock(&G.lock);
    return n;
}

IOQ_API int32_t ioq_mic_status(void) { return ioq_p_mic_status(); }
IOQ_API void ioq_mic_request(void) { ioq_p_mic_request(); }

typedef struct {
    const char* device;
    int32_t out;
} sessions_req;

static void do_sessions(void* arg) {
    sessions_req* q = (sessions_req*)arg;
    char id[256];
    copy_str(id, q->device, sizeof(id));
    /* a name: its id */
    ma_mutex_lock(&G.lock);
    for (int i = 0; i < G.nplay; i++)
        if (strcmp(G.plays[i].name, q->device) == 0) copy_str(id, G.plays[i].id, sizeof(id));
    ma_mutex_unlock(&G.lock);
    q->out = G.backend == IOQ_BACKEND_SYSTEM ? ioq_p_output_sessions_active(id) : -1;
}

IOQ_API int32_t ioq_output_sessions_active(const char* device) {
    if (!G.inited) return -1;
    sessions_req q = {device ? device : "", -1};
    run_on_service(do_sessions, &q);
    return q.out;
}

IOQ_API void ioq_rt_info(int32_t* service_rt, int32_t* timer_1ms, int32_t* power_throttling_off) {
    if (service_rt) *service_rt = G.rt_service;
    if (timer_1ms) *timer_1ms = (int32_t)ioq_ld(&G.timer_1ms);
    if (power_throttling_off) *power_throttling_off = G.power_off;
}

/* ======================================================================== the test build */

#ifdef IOQ_TESTING
IOQ_API ioq_stream* ioq_test_stream_open(const ioq_stream_config* c, const ioq_callbacks* cb, const ioq_test_stream* t) {
    if (!G.inited || !c || !cb || !cb->fn) return NULL;
    open_req q;
    memset(&q, 0, sizeof(q));
    q.cfg = c;
    q.cb = cb;
    q.test = t;
    run_on_service(do_open, &q);
    return q.out;
}

typedef struct {
    ioq_stream* s;
    int32_t on;
    float volume;
} test_volume_req;

/* (on the service thread: the stream's setup is the service thread's) */
static void do_test_volume(void* arg) {
    const test_volume_req* q = (const test_volume_req*)arg;
    ioq_stream* s = q->s;
    s->test.volume_on = q->on ? 1 : 0;
    s->test.volume = q->volume;
    if (s->dev_open && !s->on_null && !s->cfg.capture && s->dev.pContext->backend == ma_backend_null) ioq_stf(&s->vol_bits, q->on ? q->volume : 1.0f);
}

IOQ_API void ioq_test_stream_volume(ioq_stream* s, int32_t on, float volume) {
    if (!G.inited || !s) return;
    test_volume_req q = {s, on, volume};
    run_on_service(do_test_volume, &q);
}

typedef struct {
    ioq_stream* s;
    int32_t storm;
} test_fail_req;

/* (the service thread stops the device as an unplug does: the device's stopped notification) */
static void do_test_fail(void* arg) {
    const test_fail_req* q = (const test_fail_req*)arg;
    if (!q->s->dev_open || q->s->on_null) return;
    if (q->storm) ioq_st(&q->s->want_reopen, RE_STORM);
    ma_device_stop(&q->s->dev);
}

IOQ_API void ioq_test_stream_fail(ioq_stream* s, int32_t storm) {
    if (!G.inited || !s) return;
    test_fail_req q = {s, storm};
    run_on_service(do_test_fail, &q);
}

IOQ_API void ioq_test_late_buffers(int32_t late_us, int32_t every_n, int32_t output) {
    ioq_st(&G.late_out, output ? 1u : 0u);
    ioq_st(&G.late_every, (uint32_t)(every_n > 0 ? every_n : 0));
    ioq_st(&G.late_us, (uint32_t)(late_us > 0 ? late_us : 0));
}

static void do_test_default(void* arg) {
    copy_str(G.test_default, (const char*)arg, sizeof(G.test_default));
    ioq_inc(&G.watch_gens[0]);
}

IOQ_API void ioq_test_default_output(const char* id) {
    if (!G.inited || !id) return;
    run_on_service(do_test_default, (void*)id);
}

IOQ_API void ioq_test_input(float hz, float amplitude) {
    ioq_stf(&G.tin_amp_bits, amplitude);
    ioq_stf(&G.tin_hz_bits, hz);
}
#endif
