/* SPDX-FileCopyrightText: 2026 Sorbet AI
 * SPDX-License-Identifier: Apache-2.0
 *
 * The lock-free pieces ioquay's streams are built from, for the apps' own real-time code too
 * (a passthrough, a recorder): 32-bit and pointer atomics, a single-producer single-consumer ring
 * of stereo float frames, the burst timing of a device's callbacks, and a single-producer event
 * queue. Free of devices and threads, so a test can run them on a simulated clock.
 */
#ifndef IOQ_UTIL_H
#define IOQ_UTIL_H

#include <stdint.h>
#include <string.h>

#include "ioquay_api.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---------------------------------------------------------------- atomics (32 bit, pointers) */
#if defined(_MSC_VER)
#include <intrin.h>
/* Loads are plain loads with acquire order, never a locked read-modify-write (which would take the
 * other side's cache line on every load: a ring's indices, read on every audio block). x86 and x64
 * order every load already: a compiler barrier keeps the order. ARM64: ldar. */
#if defined(_M_ARM64) || defined(_M_ARM64EC)
static __inline uint32_t ioq_ld(volatile uint32_t* p) { return (uint32_t)__ldar32((volatile unsigned __int32*)p); }
static __inline void* ioq_ldp(void* volatile* p) { return (void*)__ldar64((volatile unsigned __int64*)p); }
#else
static __inline uint32_t ioq_ld(volatile uint32_t* p) {
    const uint32_t v = (uint32_t)__iso_volatile_load32((volatile __int32*)p);
    _ReadWriteBarrier();
    return v;
}
static __inline void* ioq_ldp(void* volatile* p) {
#if defined(_WIN64)
    void* const v = (void*)__iso_volatile_load64((volatile __int64*)p);
#else
    void* const v = (void*)__iso_volatile_load32((volatile __int32*)p);
#endif
    _ReadWriteBarrier();
    return v;
}
#endif
static __inline void ioq_st(volatile uint32_t* p, uint32_t v) { _InterlockedExchange((volatile long*)p, (long)v); }
static __inline uint32_t ioq_inc(volatile uint32_t* p) { return (uint32_t)_InterlockedIncrement((volatile long*)p); }
static __inline uint32_t ioq_addu(volatile uint32_t* p, uint32_t v) { return (uint32_t)_InterlockedExchangeAdd((volatile long*)p, (long)v) + v; }
static __inline void ioq_stp(void* volatile* p, void* v) { _InterlockedExchangePointer(p, v); }
static __inline void ioq_fence(void) {
    volatile long x = 0;
    _InterlockedExchange(&x, 1);
}
#else
static inline uint32_t ioq_ld(volatile uint32_t* p) { return __atomic_load_n(p, __ATOMIC_ACQUIRE); }
static inline void ioq_st(volatile uint32_t* p, uint32_t v) { __atomic_store_n(p, v, __ATOMIC_RELEASE); }
static inline uint32_t ioq_inc(volatile uint32_t* p) { return __atomic_add_fetch(p, 1u, __ATOMIC_ACQ_REL); }
static inline uint32_t ioq_addu(volatile uint32_t* p, uint32_t v) { return __atomic_add_fetch(p, v, __ATOMIC_ACQ_REL); }
static inline void* ioq_ldp(void* volatile* p) { return __atomic_load_n(p, __ATOMIC_ACQUIRE); }
static inline void ioq_stp(void* volatile* p, void* v) { __atomic_store_n(p, v, __ATOMIC_RELEASE); }
static inline void ioq_fence(void) { __atomic_thread_fence(__ATOMIC_SEQ_CST); }
#endif

static __inline float ioq_ldf(volatile uint32_t* p) {
    uint32_t u = ioq_ld(p);
    float f;
    memcpy(&f, &u, 4);
    return f;
}
static __inline void ioq_stf(volatile uint32_t* p, float f) {
    uint32_t u;
    memcpy(&u, &f, 4);
    ioq_st(p, u);
}

/* ---------------------------------------------------------------- ring (stereo float frames) */
typedef struct ioq_ring {
    float* buf;
    uint32_t cap;        /* frames, a power of two */
    volatile uint32_t w; /* frames written (wraps); only the producer stores it */
    volatile uint32_t r; /* frames read (wraps); only the consumer stores it */
} ioq_ring;

#define IOQ_RING_MAX (1u << 30) /* frames at most */
IOQ_API int ioq_ring_init(ioq_ring* rb, uint32_t min_frames); /* 0 ok; -1: no memory, or more than IOQ_RING_MAX */
IOQ_API void ioq_ring_free(ioq_ring* rb);
IOQ_API uint32_t ioq_ring_fill(ioq_ring* rb);                                     /* either side */
IOQ_API uint32_t ioq_ring_write(ioq_ring* rb, const float* src, uint32_t frames); /* producer; frames written */
IOQ_API uint32_t ioq_ring_read(ioq_ring* rb, float* dst, uint32_t frames);        /* consumer; frames read */
IOQ_API void ioq_ring_skip(ioq_ring* rb, uint32_t frames);                        /* consumer */

/* ---------------------------------------------------------------- timing of one side */

/* A device's callbacks seen as bursts: callbacks that follow each other within IOQ_BURST_US are one
 * burst (miniaudio splits a device buffer into several callbacks; Windows' shared-mode input
 * delivers ten 1 ms packets at once). Kept by the device's own thread; the results are published
 * as atomics for the other threads. */
#define IOQ_BURST_US 500u
#define IOQ_WBUCKETS 8          /* windowed maxima: 8 buckets ... */
#define IOQ_WBUCKET_US 4000000u /* ... of 4 s: the last 28..32 s */

typedef struct ioq_wmax {
    float b[IOQ_WBUCKETS];
    int i;
    uint32_t t0;
    int started;
} ioq_wmax;

IOQ_API void ioq_wmax_put(ioq_wmax* w, float v, uint32_t now_us);
IOQ_API float ioq_wmax_get(const ioq_wmax* w);

typedef struct ioq_timing {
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
    ioq_wmax gap_w, burst_w; /* the largest interval and burst over the last half minute */
    /* published */
    volatile uint32_t st_nominal_us, st_max_gap_us, st_recent_gap_us, st_burst, st_burst_max;
} ioq_timing;

/* A callback of `frames` at now_us. Returns the interval (us) when it starts a new burst, else 0. */
IOQ_API uint32_t ioq_timing_cb(ioq_timing* t, uint32_t frames, uint32_t now_us);

/* ---------------------------------------------------------------- event queue */

/* One queue per producer thread, drained by one consumer. */
#define IOQ_EVQ 64
typedef struct ioq_evq_item {
    int32_t type;
    uint32_t t_us;
    int32_t a, b, c;
} ioq_evq_item;

typedef struct ioq_evq {
    ioq_evq_item it[IOQ_EVQ];
    volatile uint32_t w, r;
    volatile uint32_t lost;
} ioq_evq;

IOQ_API void ioq_evq_push(ioq_evq* q, int32_t type, uint32_t t_us, int32_t a, int32_t b, int32_t c); /* producer */
IOQ_API int ioq_evq_pop(ioq_evq* q, ioq_evq_item* out);                                              /* consumer: 1 if one */

/* ---------------------------------------------------------------- clock */

/* Monotonic: QueryPerformanceCounter (Windows), mach_absolute_time (macOS), CLOCK_MONOTONIC
 * elsewhere. The 32-bit form wraps every 71 minutes. Device timestamps are on this clock. */
IOQ_API int64_t ioq_clock_us(void);
IOQ_API int64_t ioq_clock_ns(void);
IOQ_API uint32_t ioq_now_us32(void);
IOQ_API void ioq_sleep_ms(int ms);

#ifdef __cplusplus
}
#endif

#endif
