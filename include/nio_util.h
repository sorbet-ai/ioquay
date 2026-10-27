/* SPDX-FileCopyrightText: 2026 Sorbet AI
 * SPDX-License-Identifier: Apache-2.0
 *
 * The lock-free pieces native-io's streams are built from, for the apps' own real-time code too
 * (a passthrough, a recorder): 32-bit and pointer atomics, a single-producer single-consumer ring
 * of stereo float frames, the burst timing of a device's callbacks, and a single-producer event
 * queue. Free of devices and threads, so a test can run them on a simulated clock.
 */
#ifndef NIO_UTIL_H
#define NIO_UTIL_H

#include <stdint.h>
#include <string.h>

#include "nio_api.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---------------------------------------------------------------- atomics (32 bit, pointers) */
#if defined(_MSC_VER)
#include <intrin.h>
static __inline uint32_t nio_ld(volatile uint32_t* p) { return (uint32_t)_InterlockedOr((volatile long*)p, 0); }
static __inline void nio_st(volatile uint32_t* p, uint32_t v) { _InterlockedExchange((volatile long*)p, (long)v); }
static __inline uint32_t nio_inc(volatile uint32_t* p) { return (uint32_t)_InterlockedIncrement((volatile long*)p); }
static __inline uint32_t nio_addu(volatile uint32_t* p, uint32_t v) { return (uint32_t)_InterlockedExchangeAdd((volatile long*)p, (long)v) + v; }
static __inline void* nio_ldp(void* volatile* p) { return _InterlockedCompareExchangePointer(p, 0, 0); }
static __inline void nio_stp(void* volatile* p, void* v) { _InterlockedExchangePointer(p, v); }
static __inline void nio_fence(void) {
    volatile long x = 0;
    _InterlockedExchange(&x, 1);
}
#else
static inline uint32_t nio_ld(volatile uint32_t* p) { return __atomic_load_n(p, __ATOMIC_ACQUIRE); }
static inline void nio_st(volatile uint32_t* p, uint32_t v) { __atomic_store_n(p, v, __ATOMIC_RELEASE); }
static inline uint32_t nio_inc(volatile uint32_t* p) { return __atomic_add_fetch(p, 1u, __ATOMIC_ACQ_REL); }
static inline uint32_t nio_addu(volatile uint32_t* p, uint32_t v) { return __atomic_add_fetch(p, v, __ATOMIC_ACQ_REL); }
static inline void* nio_ldp(void* volatile* p) { return __atomic_load_n(p, __ATOMIC_ACQUIRE); }
static inline void nio_stp(void* volatile* p, void* v) { __atomic_store_n(p, v, __ATOMIC_RELEASE); }
static inline void nio_fence(void) { __atomic_thread_fence(__ATOMIC_SEQ_CST); }
#endif

static __inline float nio_ldf(volatile uint32_t* p) {
    uint32_t u = nio_ld(p);
    float f;
    memcpy(&f, &u, 4);
    return f;
}
static __inline void nio_stf(volatile uint32_t* p, float f) {
    uint32_t u;
    memcpy(&u, &f, 4);
    nio_st(p, u);
}

/* ---------------------------------------------------------------- ring (stereo float frames) */
typedef struct nio_ring {
    float* buf;
    uint32_t cap;        /* frames, a power of two */
    volatile uint32_t w; /* frames written (wraps); only the producer stores it */
    volatile uint32_t r; /* frames read (wraps); only the consumer stores it */
} nio_ring;

NIO_API int nio_ring_init(nio_ring* rb, uint32_t min_frames); /* 0 ok */
NIO_API void nio_ring_free(nio_ring* rb);
NIO_API uint32_t nio_ring_fill(nio_ring* rb);                                     /* either side */
NIO_API uint32_t nio_ring_write(nio_ring* rb, const float* src, uint32_t frames); /* producer; frames written */
NIO_API uint32_t nio_ring_read(nio_ring* rb, float* dst, uint32_t frames);        /* consumer; frames read */
NIO_API void nio_ring_skip(nio_ring* rb, uint32_t frames);                        /* consumer */

/* ---------------------------------------------------------------- timing of one side */

/* A device's callbacks seen as bursts: callbacks that follow each other within NIO_BURST_US are one
 * burst (miniaudio splits a device buffer into several callbacks; Windows' shared-mode input
 * delivers ten 1 ms packets at once). Kept by the device's own thread; the results are published
 * as atomics for the other threads. */
#define NIO_BURST_US 500u
#define NIO_WBUCKETS 8          /* windowed maxima: 8 buckets ... */
#define NIO_WBUCKET_US 4000000u /* ... of 4 s: the last 28..32 s */

typedef struct nio_wmax {
    float b[NIO_WBUCKETS];
    int i;
    uint32_t t0;
    int started;
} nio_wmax;

NIO_API void nio_wmax_put(nio_wmax* w, float v, uint32_t now_us);
NIO_API float nio_wmax_get(const nio_wmax* w);

typedef struct nio_timing {
    int have;               /* a burst has started */
    uint32_t start_us;      /* when the current burst started */
    uint32_t end_us;        /* when its last callback was */
    uint32_t frames;        /* frames in the current burst */
    uint32_t bursts;        /* bursts completed */
    double nominal_us;      /* typical interval between burst starts (0: not known yet) */
    double burst_s;         /* typical burst size (frames, smoothed) */
    uint32_t max_gap_us;    /* largest interval since the start */
    uint32_t last_gap_us;
    int preroll;            /* the first burst is the device filling its own buffer before it plays (an
                               output's): it counts for nothing */
    nio_wmax gap_w, burst_w; /* the largest interval and burst over the last half minute */
    /* published */
    volatile uint32_t st_nominal_us, st_max_gap_us, st_recent_gap_us, st_burst, st_burst_max;
} nio_timing;

/* A callback of `frames` at now_us. Returns the interval (us) when it starts a new burst, else 0. */
NIO_API uint32_t nio_timing_cb(nio_timing* t, uint32_t frames, uint32_t now_us);

/* ---------------------------------------------------------------- event queue */

/* One queue per producer thread, drained by one consumer. */
#define NIO_EVQ 64
typedef struct nio_evq_item {
    int32_t type;
    uint32_t t_us;
    int32_t a, b, c;
} nio_evq_item;

typedef struct nio_evq {
    nio_evq_item it[NIO_EVQ];
    volatile uint32_t w, r;
    volatile uint32_t lost;
} nio_evq;

NIO_API void nio_evq_push(nio_evq* q, int32_t type, uint32_t t_us, int32_t a, int32_t b, int32_t c); /* producer */
NIO_API int nio_evq_pop(nio_evq* q, nio_evq_item* out);                                              /* consumer: 1 if one */

/* ---------------------------------------------------------------- clock */

/* Monotonic: QueryPerformanceCounter (Windows), mach_absolute_time (macOS), CLOCK_MONOTONIC
 * elsewhere. The 32-bit form wraps every 71 minutes. Device timestamps are on this clock. */
NIO_API int64_t nio_clock_us(void);
NIO_API int64_t nio_clock_ns(void);
NIO_API uint32_t nio_now_us32(void);
NIO_API void nio_sleep_ms(int ms);

#ifdef __cplusplus
}
#endif

#endif
