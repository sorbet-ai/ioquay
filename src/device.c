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
 */
#include "ioquay.h"
#include "ioquay_util.h"
#include "platform.h"
#include "policy.h"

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

#define IOQ_MAXDEV 64
#define IOQ_MAXSTREAMS 16
#define IOQ_EVLOG 512
#define IOQ_SCRATCH 16384
#define IOQ_FAKE_ID "fake-endpoint"

#define RE_STORM 1
#define RE_POLICY 2
#define RE_BACK 3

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
    volatile uint32_t jit_n;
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
    int64_t pkt_pos, pkt_us; /* input: the last packet's device position and time */
    int32_t pkt_flags;
    int64_t pkt_frames;
    int64_t play_host_us;    /* macOS output: when this buffer is presented (the hook, same thread) */
    uint32_t clock_n;
    double ahead_s;
    uint32_t ahead_n;
    uint64_t grid_k, grid_last_ns; /* the fake endpoint's schedule */
    double tin_phase;
    float* scratch;
    int period, rate, channels, exclusive; /* what opened */
};

static struct {
    int inited;
    int32_t backend;
    ma_context ctx, ctx_null;
    int ctx_null_ok;
    ma_mutex lock; /* the published lists, statuses, the event log */
    ma_mutex call; /* one caller's request at a time */
    ioq_thread thread;
    volatile uint32_t quit, ready;

    /* a request for the service thread */
    void (*req_fn)(void*);
    void* req_arg;
    volatile uint32_t req_pending, req_done;

    ioq_stream* streams[IOQ_MAXSTREAMS];
    int next_number;

    ioq_device caps[IOQ_MAXDEV], plays[IOQ_MAXDEV];
    int ncap, nplay;
    uint32_t devices_gen;

    ioq_event evlog[IOQ_EVLOG];
    uint32_t ev_seq, ev_lost;
    int64_t ev_last_t;

    volatile uint32_t watch_flags[2]; /* the default output changed; a device came or went */
    void* watch;
    int32_t rt_service, timer_1ms, power_off;

    /* tests */
    volatile uint32_t jit_us, jit_every, jit_out;
    volatile uint32_t tin_hz_bits, tin_amp_bits;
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
    ioq_st(&G.req_done, 0);
    ioq_st(&G.req_pending, 1);
    while (!ioq_ld(&G.req_done)) ioq_sleep_ms(1);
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

/* tests on the null backend: a late callback */
static void jitter(ioq_stream* s) {
    uint32_t us = ioq_ld(&G.jit_us), every = ioq_ld(&G.jit_every);
    if (!us || !every || G.backend == IOQ_BACKEND_SYSTEM) return;
    if (!s->cfg.capture && !ioq_ld(&G.jit_out)) return;
    uint32_t k = ioq_inc(&s->jit_n);
    if (k % every) return;
    /* 1 ms .. us, spread over the callbacks */
    uint32_t span = us > 1000 ? us - 1000 : 0;
    uint32_t late = 1000 + (span ? (k * 2654435761u) % span : 0);
    ioq_sleep_ms((int)((late + 500) / 1000));
}

/* a glitch (device thread): counted, noted, and when they keep coming the stream asks to be
 * opened again; an exclusive Bluetooth stream's policy may step its buffer */
static void post_event(ioq_stream* s, int service, int32_t type, int32_t a, int32_t b) {
    if (service) log_event(s, type, ioq_clock_us(), a, b, 0);
    else ioq_evq_push(&s->evq, type, ioq_now_us32(), a, b, 0);
}

/* service: 1 when the service thread calls (a stall), which logs directly (the queue has one producer) */
static void glitch_from(ioq_stream* s, int service, int32_t type, int64_t t_ns, int32_t a, int32_t b, int policy) {
    ioq_inc(&s->glitches);
    if (type == IOQ_EV_LATE) ioq_inc(&s->late);
    if (type == IOQ_EV_SLOW) ioq_inc(&s->slow);
    post_event(s, service, type, a, b);
    ma_spinlock_lock(&s->glock);
    int stepped = 0;
    if (policy && s->exclusive && !ioq_ld(&s->want_reopen)) {
        const int act = ioq_policy_glitch(&s->pol, t_ns, s->period);
        ioq_st(&s->learned_pub, (uint32_t)s->pol.learned);
        ioq_st(&s->tried_pub, (uint32_t)s->pol.tried);
        if (act != IOQ_POLICY_NONE) {
            post_event(s, service, IOQ_EV_POLICY, s->pol.learned, s->period);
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
}

static void glitch(ioq_stream* s, int32_t type, int64_t t_ns, int32_t a, int32_t b, int policy) { glitch_from(s, 0, type, t_ns, a, b, policy); }

/* the fake endpoint (tests): when this buffer would come on a radio waking every wake_ms */
static void fake_grid(ioq_stream* s, uint32_t n) {
    const double wake_ns = s->cfg.fake_wake_us * 1e3;
    const uint64_t period_ns = (uint64_t)(1e9 * n / s->rate);
    uint64_t at = (uint64_t)(1e9 * (double)(s->grid_k * n) / s->rate);
    if (wake_ns > 0) at = (uint64_t)(ceil((double)at / wake_ns) * wake_ns);
    if (s->grid_k > 0 && at - s->grid_last_ns > period_ns + period_ns / 2 + 1000000ull)
        glitch(s, IOQ_EV_LATE, (int64_t)at, (int32_t)((at - s->grid_last_ns) / 1000), (int32_t)(period_ns / 1000), 1);
    s->grid_last_ns = at;
    s->grid_k++;
}

/* the wake-up's timing (device thread): bursts, late wake-ups, slow callbacks */
static void account(ioq_stream* s, ma_device* d, uint32_t n, int64_t t0_ns) {
    const uint32_t now32 = (uint32_t)(t0_ns / 1000);
    const uint32_t gap = ioq_timing_cb(&s->tm, n, now32);
    if (d->pContext->backend == ma_backend_null) {
        if (s->cfg.fake && !s->cfg.capture && !s->on_null) fake_grid(s, n);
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
    /* the first buffer after a start is flagged as a matter of course */
    if ((f & IOQ_BLOCK_DISCONTINUITY) && s->pkt_frames > 0) ioq_inc(&s->discont);
    s->pkt_pos = (int64_t)pos;
    s->pkt_us = t && !(f & IOQ_BLOCK_TIME_ERROR) ? (int64_t)ioq_p_device_time_us(t) : 0;
    s->pkt_flags = f;
    if (s->cb.packet) s->cb.packet(s->cb.user, (int32_t)n, f, s->pkt_pos, s->pkt_us);
    s->pkt_frames += n;
}

/* the playback thread (Core Audio): when the buffer about to be rendered is presented */
static void play_time_hook(struct ma_device* dv, uint32_t n, uint64_t t) {
    (void)n;
    ioq_stream* s = stream_of(dv);
    if (!s || s->cfg.capture) return;
    s->play_host_us = t ? (int64_t)ioq_p_device_time_us(t) : 0;
}

static void capture_cb(ma_device* d, void* out, const void* in, ma_uint32 n) {
    (void)out;
    ioq_stream* s = (ioq_stream*)d->pUserData;
    const int64_t t0 = ioq_clock_ns();
    rt_once(s, d);
    jitter(s);
    float* x = (float*)in;
    const float tin_hz = ioq_ldf(&G.tin_hz_bits);
    const int ch = (int)d->capture.channels;
    if (x && tin_hz > 0 && d->pContext->backend == ma_backend_null && s->scratch && n * (uint32_t)ch <= IOQ_SCRATCH * 2) {
        /* ioq_test_input: a known sine as the input (the null capture device gives silence) */
        const float a = ioq_ldf(&G.tin_amp_bits);
        const double step = 2.0 * 3.14159265358979323846 * tin_hz / (double)d->sampleRate;
        for (ma_uint32 i = 0; i < n; i++) {
            const float v = (float)(a * sin(s->tin_phase));
            for (int c = 0; c < ch; c++) s->scratch[(size_t)i * ch + c] = v;
            s->tin_phase += step;
            if (s->tin_phase > 6.283185307179586) s->tin_phase -= 6.283185307179586;
        }
        x = s->scratch;
    }
    ioq_block b;
    memset(&b, 0, sizeof(b));
    b.host_ns = t0;
    b.frame = s->frames;
    b.dev_pos = s->pkt_pos;
    b.dev_us = s->pkt_us;
    b.frames = (int32_t)n;
    b.channels = ch;
    b.rate = (int32_t)d->sampleRate;
    b.flags = s->pkt_flags | (s->on_null ? IOQ_BLOCK_NO_DEVICE : 0);
    b.session = s->session;
    if (x) s->cb.fn(s->cb.user, x, &b);
    s->pkt_flags = 0;
    s->frames += n;
    ioq_inc(&s->callbacks);
    account(s, d, n, t0);
}

static void playback_cb(ma_device* d, void* out, const void* in, ma_uint32 n) {
    (void)in;
    ioq_stream* s = (ioq_stream*)d->pUserData;
    const int64_t t0 = ioq_clock_ns();
    rt_once(s, d);
    jitter(s);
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
    /* where the output plays, by its own clock: every callback while measuring, every 8th otherwise */
    if (ioq_ld(&s->measure) || (++s->clock_n & 7u) == 0) {
        int64_t pos = 0, tus = 0;
#if defined(_WIN32)
        if (!(s->wclock && ioq_p_wasapi_clock_read(s->wclock, s->rate, &pos, &tus))) tus = 0;
#elif defined(__APPLE__)
        if (s->play_host_us) {
            pos = s->frames; /* this buffer's first frame is presented at its time stamp */
            tus = s->play_host_us;
        }
#endif
        if (tus) {
            b.dev_pos = pos;
            b.dev_us = tus;
            /* frames between what plays now and this callback's first frame */
            const double ahead = (double)(s->frames - pos) - ((double)(t0 / 1000 - tus)) * s->rate / 1e6;
            if (ahead >= 0 && ahead < s->rate) {
                s->ahead_s = s->ahead_n ? s->ahead_s + 0.05 * (ahead - s->ahead_s) : ahead;
                s->ahead_n++;
                if (s->ahead_n > 4) ioq_stf(&s->ahead_bits, (float)s->ahead_s);
            }
        }
    }
    s->cb.fn(s->cb.user, o, &b);
    {
        /* an exclusive output's system volume (the mixer applies it to a shared one only), ramped over
           the block when it moves; each step from the start, so the ramp ends on the target exactly */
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
    }
    if (s->fade_done < s->fade_total) {
        for (ma_uint32 i = 0; i < n && s->fade_done < s->fade_total; i++) {
            const float g = (float)(s->fade_done + 1) / (float)s->fade_total;
            for (int c = 0; c < ch; c++) o[(size_t)i * ch + c] *= g;
            s->fade_done++;
        }
    }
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

static void id_text(const ma_device_id* id, const char* name, char* out) {
    out[0] = 0;
    if (G.backend == IOQ_BACKEND_SYSTEM) {
#if defined(_WIN32)
        ioq_p_wide_to_utf8(id->wasapi, out, 256);
#elif defined(__APPLE__)
        copy_str(out, id->coreaudio, 256);
#else
        copy_str(out, id->alsa, 256);
#endif
    }
    if (!out[0]) copy_str(out, name, 256);
}

static int32_t bus_of(const ma_device_id* id, const char* name, int capture, int32_t* vid, int32_t* pid) {
    *vid = *pid = 0;
    if (G.backend != IOQ_BACKEND_SYSTEM) return IOQ_BUS_UNKNOWN;
#if defined(_WIN32)
    (void)name;
    return ioq_p_bus_w(id->wasapi, capture, vid, pid);
#elif defined(__APPLE__)
    (void)name;
    (void)capture;
    return ioq_p_bus_uid(id->coreaudio, vid, pid);
#else
    (void)capture;
    return ioq_p_bus_alsa(id->alsa, name, vid, pid);
#endif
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

/* a fake endpoint's description (tests): smallest period 3 ms, default 10 ms */
static void fake_endpoint(const ioq_stream_config* c, ioq_device* d) {
    memset(d, 0, sizeof(*d));
    const int rate = c->rate > 0 ? c->rate : 48000;
    copy_str(d->id, c->device[0] ? c->device : IOQ_FAKE_ID, sizeof(d->id));
    copy_str(d->name, d->id, sizeof(d->name));
    d->is_default = 1;
    d->bus = c->fake_bus;
    d->period_min = rate * 3 / 1000;
    d->period_default = rate / 100;
    d->native_bits = -32;
    d->native_rate = d->shared_rate = d->exclusive_rate = rate;
    d->native_channels = 2;
}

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
    memcpy(G.caps, caps, sizeof(ioq_device) * (size_t)nc);
    memcpy(G.plays, plays, sizeof(ioq_device) * (size_t)np);
    G.ncap = nc;
    G.nplay = np;
    G.devices_gen++;
    ma_mutex_unlock(&G.lock);
}

/* a device by id or exact name ("" the default: *found 0); 0 when there is none */
static int find_device(int capture, const char* want, ma_device_id* id, ma_device_info* info, int* found) {
    *found = 0;
    if (!want || !want[0]) return 1;
    ma_device_info *pp = NULL, *pc = NULL;
    ma_uint32 np = 0, nc = 0;
    if (ma_context_get_devices(&G.ctx, &pp, &np, &pc, &nc) != MA_SUCCESS) return 0;
    ma_device_info* list = capture ? pc : pp;
    const ma_uint32 n = capture ? nc : np;
    for (int pass = 0; pass < 2; pass++)
        for (ma_uint32 i = 0; i < n; i++) {
            char idt[256];
            id_text(&list[i].id, list[i].name, idt);
            if (pass == 0 ? strcmp(idt, want) == 0 : strcmp(list[i].name, want) == 0) {
                *id = list[i].id;
                *info = list[i];
                *found = 1;
                return 1;
            }
        }
    return 0;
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
    G.timer_1ms = ioq_p_timer_1ms(any);
}

static ma_result init_device(ioq_stream* s, ma_context* ctx, const ma_device_id* id, ma_share_mode mode, int period) {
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
    c.sampleRate = (ma_uint32)(s->cfg.rate > 0 ? s->cfg.rate : 0);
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
    c.wasapi.noAutoConvertSRC = MA_TRUE; /* also lets IAudioClient3 low-latency shared mode in */
    c.wasapi.noDefaultQualitySRC = MA_TRUE;
    c.wasapi.sharedPeriodAtLeast = s->cfg.shared_queue > 0 ? MA_TRUE : MA_FALSE;
    c.wasapi.sharedQueueFrames = 0;
    return ma_device_init(ctx, &c, &s->dev);
}

/* the published status after an open (service thread) */
static void publish_open(ioq_stream* s, const char* id_text_s, const char* name, int bus, int32_t dmin, int32_t ddef) {
    ma_mutex_lock(&G.lock);
    ioq_stream_status* st = &s->st;
    copy_str(st->device_id, id_text_s, sizeof(st->device_id));
    copy_str(st->device_name, name, sizeof(st->device_name));
    st->rate = s->rate;
    st->channels = s->channels;
    st->exclusive = s->exclusive;
    st->period = s->period;
    st->bus = bus;
    st->period_min = dmin;
    st->period_default = ddef;
    ma_mutex_unlock(&G.lock);
}

/* starts an opened device (service thread); on failure it is closed */
static ma_result start_device(ioq_stream* s) {
    const ma_result r = ma_device_start(&s->dev);
    if (r != MA_SUCCESS) {
        ioq_st(&s->closing, 1);
        ma_device_uninit(&s->dev);
        ioq_st(&s->closing, 0);
        s->dev_open = 0;
        timer_follow();
        return r;
    }
    s->started = 1;
    s->wd_count = ioq_ld(&s->callbacks);
    s->wd_us = s->stall_us = ioq_clock_us();
    timer_follow();
    return MA_SUCCESS;
}

/* opens the stream's device (service thread): the device, the policy, exclusive or shared */
static void open_device(ioq_stream* s) {
    const int capture = s->cfg.capture;
    ma_device_id id;
    ma_device_info info;
    memset(&id, 0, sizeof(id));
    memset(&info, 0, sizeof(info));
    int found = 0;
    s->exclusive = 0;
    s->on_null = 0;
    int32_t excl_result = IOQ_EXCL_NONE, os_result = 0, err = IOQ_OK, bus = IOQ_BUS_UNKNOWN, dmin = 0, ddef = 0;
    char idt[256], name[256];
    idt[0] = name[0] = 0;
    ma_result r = MA_ERROR;
    const int fake = s->cfg.fake && !capture;
    const int null_dev = (s->cfg.null_device || fake) && G.ctx_null_ok;

    if (fake) {
        ioq_device fd;
        fake_endpoint(&s->cfg, &fd);
        bus = fd.bus;
        dmin = fd.period_min;
        ddef = fd.period_default;
        copy_str(idt, fd.id, sizeof(idt));
        copy_str(name, fd.name, sizeof(name));
        ioq_policy_device(&s->pol, idt, bus, s->cfg.learned);
        const int f = ioq_policy_frames(&s->pol, s->cfg.period, dmin, ddef);
        s->exclusive = s->cfg.exclusive && !ioq_policy_shared_only(&s->pol);
        if (s->cfg.exclusive && !s->exclusive) excl_result = IOQ_EXCL_POLICY;
        r = init_device(s, &G.ctx_null, NULL, ma_share_mode_shared, s->exclusive ? f : ddef);
    } else if (null_dev) {
        copy_str(idt, "null", sizeof(idt));
        copy_str(name, "no audio device", sizeof(name));
        r = init_device(s, &G.ctx_null, NULL, ma_share_mode_shared, s->cfg.period > 0 ? s->cfg.period : 256);
    } else {
        if (!find_device(capture, s->cfg.device, &id, &info, &found)) {
            err = IOQ_ERR_NOT_FOUND;
            goto failed;
        }
        const ma_device_id* pid = found ? &id : NULL;
        ma_device_id pol_id; /* the device the policy is about: the one asked, or the default now */
        ma_device_info pol_info;
        int pol_found = found;
        if (found) {
            pol_id = id;
            pol_info = info;
        } else {
            ma_device_info *pp = NULL, *pc = NULL;
            ma_uint32 np = 0, nc = 0;
            if (ma_context_get_devices(&G.ctx, &pp, &np, &pc, &nc) == MA_SUCCESS) {
                ma_device_info* list = capture ? pc : pp;
                const ma_uint32 n = capture ? nc : np;
                for (ma_uint32 i = 0; i < n && !pol_found; i++)
                    if (list[i].isDefault) {
                        pol_id = list[i].id;
                        pol_info = list[i];
                        pol_found = 1;
                    }
            }
        }
        if (capture && G.backend == IOQ_BACKEND_SYSTEM) {
            /* macOS asks the user before an app may use audio input */
            const int mic = ioq_p_mic_status();
            if (mic == 0 || mic == 1 || mic == 2) {
                if (mic == 0) ioq_p_mic_request();
                err = IOQ_ERR_PERMISSION;
                goto failed;
            }
        }
        device_periods(capture ? ma_device_type_capture : ma_device_type_playback, pid, &dmin, &ddef);
        int want_excl = s->cfg.exclusive && G.backend == IOQ_BACKEND_SYSTEM;
#if !defined(_WIN32)
        if (want_excl) excl_result = IOQ_EXCL_NA;
        want_excl = 0;
#endif
        if (want_excl) {
            int32_t vid, pidn;
            const int b = pol_found ? bus_of(&pol_id, pol_info.name, capture, &vid, &pidn) : IOQ_BUS_UNKNOWN;
            char k[256];
            if (pol_found) id_text(&pol_id, pol_info.name, k);
            else copy_str(k, "", sizeof(k));
            ioq_policy_device(&s->pol, k, b, s->cfg.learned);
            if (ioq_policy_shared_only(&s->pol)) {
                excl_result = IOQ_EXCL_POLICY;
                want_excl = 0;
            }
        }
#if defined(_WIN32)
        if (want_excl && !capture) {
            /* exclusive bypasses the Windows mixer and its volume: the callback applies the volume, so
               an output whose volume cannot be read plays shared */
            s->evol = ioq_p_endpoint_volume_open(pid ? pid->wasapi : NULL);
            if (!s->evol) {
                excl_result = IOQ_EXCL_NO_VOLUME;
                want_excl = 0;
            }
        }
#endif
        if (want_excl) {
            const int f = ioq_policy_frames(&s->pol, s->cfg.period, dmin, ddef);
            r = init_device(s, &G.ctx, pid, ma_share_mode_exclusive, f);
            if (r == MA_SUCCESS) s->exclusive = 1;
            else excl_result = r; /* MA_BUSY: another program holds it */
        }
        if (r != MA_SUCCESS && s->evol) {
            ioq_p_endpoint_volume_close(s->evol);
            s->evol = NULL;
        }
        if (r != MA_SUCCESS) r = init_device(s, &G.ctx, pid, ma_share_mode_shared, s->cfg.period);
    }
    if (r != MA_SUCCESS) {
        err = IOQ_ERR_OPEN;
        os_result = r;
        goto failed;
    }
    s->dev_open = 1;
    s->rate = (int)s->dev.sampleRate;
    s->channels = (int)(capture ? s->dev.capture.channels : s->dev.playback.channels);
    int32_t buffer = 0, lat = 0, period = 0, lat_us = 0;
    device_latency(&s->dev, capture, &period, &buffer, &lat, &lat_us);
    s->period = period;
    if (!fake && !null_dev) {
        const ma_device_id* did = capture ? &s->dev.capture.id : &s->dev.playback.id;
        const char* dname = capture ? s->dev.capture.name : s->dev.playback.name;
        id_text(did, dname, idt);
        copy_str(name, dname, sizeof(name));
        int32_t vid, pidn;
        bus = bus_of(did, dname, capture, &vid, &pidn);
        if (s->exclusive) ioq_policy_device(&s->pol, idt, bus, s->cfg.learned);
    }
#if defined(_WIN32)
    if (s->dev.pContext->backend == ma_backend_wasapi && !capture) {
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
    /* the device thread's state for this session (no callback runs yet) */
    memset(&s->tm, 0, sizeof(s->tm));
    s->tm.preroll = !capture;
    s->frames = 0;
    s->session++;
    s->pkt_pos = s->pkt_us = s->pkt_frames = 0;
    s->pkt_flags = 0;
    s->play_host_us = 0;
    s->clock_n = 0;
    s->ahead_s = 0;
    s->ahead_n = 0;
    ioq_stf(&s->ahead_bits, 0);
    s->grid_k = s->grid_last_ns = 0;
    s->fade_total = s->cfg.fade_in_ms > 0 ? (uint32_t)((int64_t)s->cfg.fade_in_ms * s->rate / 1000) : 0;
    s->fade_done = 0;
    ioq_st(&s->tid, 0);
    ioq_st(&s->rt, 0);
    ioq_st(&s->lost_evt, 0);
    ioq_st(&s->learned_pub, (uint32_t)s->pol.learned);
    ioq_st(&s->tried_pub, (uint32_t)s->pol.tried);
    {
        float v = 1.0f;
        if (s->evol) {
            const float rv = ioq_p_endpoint_volume_read(s->evol);
            v = rv >= 0 ? rv : 1.0f;
        } else if (s->dev.pContext->backend == ma_backend_null && !capture && s->cfg.test_volume_on) {
            v = s->cfg.test_volume;
        }
        ioq_stf(&s->vol_bits, v);
        s->vol_cur = v; /* the first block starts at the volume */
    }
    ma_mutex_lock(&G.lock);
    s->st.state = IOQ_STREAM_RUNNING;
    s->st.error = IOQ_OK;
    s->st.os_result = 0;
    s->st.bits = bits_of(capture ? s->dev.capture.internalFormat : s->dev.playback.internalFormat);
    s->st.buffer = buffer;
    s->st.stream_latency = lat;
    s->st.stream_latency_us = lat_us;
    s->st.excl_result = excl_result;
    s->st.clock = s->wclock != NULL;
    s->st.note = ioq_policy_note(&s->pol, s->cfg.exclusive);
    s->st.session = s->session;
    ma_mutex_unlock(&G.lock);
    publish_open(s, idt, name, bus, dmin, ddef);
    log_event(s, IOQ_EV_OPEN, ioq_clock_us(), buffer, s->exclusive, s->rate);
    s->started = 0;
    if (s->cfg.paused) {
        timer_follow();
        return;
    }
    r = start_device(s);
    if (r != MA_SUCCESS) {
        err = IOQ_ERR_OPEN;
        os_result = r;
        goto failed;
    }
    return;

failed:
    if (s->evol) {
        ioq_p_endpoint_volume_close(s->evol);
        s->evol = NULL;
    }
    if (s->wclock) {
        ioq_p_wasapi_clock_close(s->wclock);
        s->wclock = NULL;
    }
    ma_mutex_lock(&G.lock);
    s->st.state = IOQ_STREAM_FAILED;
    s->st.error = err;
    s->st.os_result = os_result;
    s->st.excl_result = excl_result;
    ma_mutex_unlock(&G.lock);
    log_event(s, IOQ_EV_FAILED, ioq_clock_us(), os_result, err, 0);
}

static void close_device(ioq_stream* s) {
    if (s->dev_open) {
        ioq_st(&s->closing, 1);
        ma_device_uninit(&s->dev); /* joins its thread: no callback after this */
        ioq_st(&s->closing, 0);
        s->dev_open = 0;
    }
    if (s->wclock) {
        ioq_p_wasapi_clock_close(s->wclock);
        s->wclock = NULL;
    }
    if (s->evol) {
        ioq_p_endpoint_volume_close(s->evol);
        s->evol = NULL;
    }
    drain(s);
    timer_follow();
}

/* without a device: the null backend's device runs the callback in real time (keep_running) */
static void open_null(ioq_stream* s) {
    if (!G.ctx_null_ok) return;
    const int rate = s->rate > 0 ? s->rate : 48000, period = s->period > 0 ? s->period : 256;
    ioq_stream_config keep = s->cfg;
    s->cfg.rate = rate;
    ma_result r = init_device(s, &G.ctx_null, NULL, ma_share_mode_shared, period);
    s->cfg = keep;
    if (r != MA_SUCCESS) return;
    s->dev_open = 1;
    s->on_null = 1;
    s->started = 1;
    s->exclusive = 0;
    s->rate = (int)s->dev.sampleRate;
    s->period = period;
    ioq_stf(&s->vol_bits, 1.0f);
    s->vol_cur = 1.0f;
    memset(&s->tm, 0, sizeof(s->tm));
    s->session++;
    s->frames = 0;
    ma_mutex_lock(&G.lock);
    s->st.session = s->session;
    ma_mutex_unlock(&G.lock);
    if (ma_device_start(&s->dev) != MA_SUCCESS) {
        ioq_st(&s->closing, 1);
        ma_device_uninit(&s->dev);
        ioq_st(&s->closing, 0);
        s->dev_open = 0;
        s->on_null = 0;
    }
}

typedef struct {
    const ioq_stream_config* cfg;
    const ioq_callbacks* cb;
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
    s->scratch = (float*)calloc(IOQ_SCRATCH * 2, sizeof(float));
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
    ma_mutex_unlock(&G.lock);
    timer_follow();
    free(s->scratch);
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
    const int lost = ioq_ld(&s->lost_evt) || ma_device_get_state(&s->dev) != ma_device_state_started;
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
        return;
    }
    ma_backend nb[1] = {ma_backend_null};
    G.ctx_null_ok = ma_context_init(nb, 1, &cc, &G.ctx_null) == MA_SUCCESS;
    if (G.backend == IOQ_BACKEND_SYSTEM) G.watch = ioq_p_default_watch_start(G.watch_flags);
    do_enumerate(NULL);
    ioq_st(&G.ready, 1);
    while (!ioq_ld(&G.quit)) {
        if (ioq_ld(&G.req_pending)) {
            ioq_st(&G.req_pending, 0);
            G.req_fn(G.req_arg);
            ioq_st(&G.req_done, 1);
        }
        for (int i = 0; i < IOQ_MAXSTREAMS; i++)
            if (G.streams[i]) service_stream(G.streams[i]);
        ioq_sleep_ms(ioq_ld(&G.req_pending) ? 0 : 5);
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
        default: return 0;
    }
}

IOQ_API int32_t ioq_init(int32_t backend) {
    if (G.inited) return IOQ_OK;
    memset(&G, 0, sizeof(G));
    G.backend = backend == IOQ_BACKEND_NULL ? IOQ_BACKEND_NULL : IOQ_BACKEND_SYSTEM;
    if (ma_mutex_init(&G.lock) != MA_SUCCESS) return IOQ_ERR_NO_CONTEXT;
    if (ma_mutex_init(&G.call) != MA_SUCCESS) {
        ma_mutex_uninit(&G.lock);
        return IOQ_ERR_NO_CONTEXT;
    }
    G.thread = ioq_p_thread_start(service_main, NULL);
    for (int i = 0; G.thread && i < 10000 && ioq_ld(&G.ready) == 0; i++) ioq_sleep_ms(1);
    if (!G.thread || ioq_ld(&G.ready) != 1) {
        ioq_st(&G.quit, 1);
        ioq_p_thread_join(G.thread);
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
    ioq_p_thread_join(G.thread);
    ma_mutex_uninit(&G.call);
    ma_mutex_uninit(&G.lock);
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
    if (!G.inited || !out) return IOQ_ERR_BAD_ARG;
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

IOQ_API int32_t ioq_default_changed(void) {
    if (!G.inited || !ioq_ld(&G.watch_flags[0])) return 0;
    ioq_st(&G.watch_flags[0], 0);
    return 1;
}

IOQ_API int32_t ioq_devices_changed(void) {
    if (!G.inited || !ioq_ld(&G.watch_flags[1])) return 0;
    ioq_st(&G.watch_flags[1], 0);
    return 1;
}

IOQ_API ioq_stream* ioq_stream_open(const ioq_stream_config* c, const ioq_callbacks* cb) {
    if (!G.inited || !c || !cb || !cb->fn) return NULL;
    open_req q = {c, cb, NULL};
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
    if (!s->dev_open || s->started) return;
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
    if (!G.inited || !s) return IOQ_ERR_BAD_ARG;
    start_req q = {s, IOQ_OK};
    run_on_service(do_start, &q);
    return q.rc;
}

IOQ_API void ioq_stream_test_volume(ioq_stream* s, int32_t on, float volume) {
    if (!s || s->cfg.capture || s->dev.pContext == NULL || s->dev.pContext->backend != ma_backend_null || s->on_null) return;
    s->cfg.test_volume_on = on ? 1 : 0;
    s->cfg.test_volume = volume;
    ioq_stf(&s->vol_bits, on ? volume : 1.0f);
}

IOQ_API void ioq_stream_measure(ioq_stream* s, int32_t on) {
    if (s) ioq_st(&s->measure, on ? 1u : 0u);
}

IOQ_API int32_t ioq_stream_number(ioq_stream* s) { return s ? s->number : 0; }

IOQ_API int32_t ioq_stream_status_get(ioq_stream* s, ioq_stream_status* out) {
    if (!G.inited || !s || !out) return IOQ_ERR_BAD_ARG;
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
    ma_mutex_unlock(&G.lock);
    return n + G.ev_lost;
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
    if (timer_1ms) *timer_1ms = G.timer_1ms;
    if (power_throttling_off) *power_throttling_off = G.power_off;
}

IOQ_API void ioq_test_jitter(int32_t max_late_us, int32_t every_n, int32_t output) {
    ioq_st(&G.jit_us, (uint32_t)(max_late_us > 0 ? max_late_us : 0));
    ioq_st(&G.jit_every, (uint32_t)(every_n > 0 ? every_n : 0));
    ioq_st(&G.jit_out, output ? 1u : 0u);
}

IOQ_API void ioq_test_input(float hz, float amplitude) {
    ioq_stf(&G.tin_amp_bits, amplitude);
    ioq_stf(&G.tin_hz_bits, hz);
}
