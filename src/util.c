/* SPDX-FileCopyrightText: 2026 Sorbet AI
 * SPDX-License-Identifier: Apache-2.0
 *
 * The ring, the burst timing and the event queue (ioquay_util.h). */
#include "ioquay_util.h"

#include <stdlib.h>

/* ---------------------------------------------------------------- ring */

IOQ_API int ioq_ring_init(ioq_ring* rb, uint32_t min_frames) {
    memset(rb, 0, sizeof(*rb));
    if (min_frames > IOQ_RING_MAX) return -1; /* (a larger power of two overflows the index arithmetic) */
    uint32_t cap = 64;
    while (cap < min_frames) cap <<= 1;
    rb->buf = (float*)calloc((size_t)cap * 2, sizeof(float));
    rb->cap = cap;
    rb->w = 0;
    rb->r = 0;
    return rb->buf ? 0 : -1;
}

IOQ_API void ioq_ring_free(ioq_ring* rb) {
    free(rb->buf);
    rb->buf = NULL;
    rb->cap = 0;
}

IOQ_API uint32_t ioq_ring_fill(ioq_ring* rb) { return ioq_ld(&rb->w) - ioq_ld(&rb->r); }

IOQ_API uint32_t ioq_ring_write(ioq_ring* rb, const float* src, uint32_t frames) {
    uint32_t w = rb->w, r = ioq_ld(&rb->r);
    uint32_t room = rb->cap - (w - r);
    uint32_t n = frames < room ? frames : room;
    uint32_t idx = w & (rb->cap - 1);
    uint32_t first = n < rb->cap - idx ? n : rb->cap - idx;
    memcpy(rb->buf + (size_t)idx * 2, src, (size_t)first * 2 * sizeof(float));
    if (n > first) memcpy(rb->buf, src + (size_t)first * 2, (size_t)(n - first) * 2 * sizeof(float));
    ioq_st(&rb->w, w + n);
    return n;
}

IOQ_API uint32_t ioq_ring_read(ioq_ring* rb, float* dst, uint32_t frames) {
    uint32_t r = rb->r, w = ioq_ld(&rb->w);
    uint32_t fill = w - r;
    uint32_t n = frames < fill ? frames : fill;
    uint32_t idx = r & (rb->cap - 1);
    uint32_t first = n < rb->cap - idx ? n : rb->cap - idx;
    memcpy(dst, rb->buf + (size_t)idx * 2, (size_t)first * 2 * sizeof(float));
    if (n > first) memcpy(dst + (size_t)first * 2, rb->buf, (size_t)(n - first) * 2 * sizeof(float));
    ioq_st(&rb->r, r + n);
    return n;
}

IOQ_API void ioq_ring_skip(ioq_ring* rb, uint32_t frames) {
    uint32_t r = rb->r, w = ioq_ld(&rb->w);
    uint32_t fill = w - r;
    ioq_st(&rb->r, r + (frames < fill ? frames : fill));
}

/* ---------------------------------------------------------------- timing */

IOQ_API void ioq_wmax_put(ioq_wmax* w, float v, uint32_t now) {
    if (!w->started) {
        memset(w->b, 0, sizeof(w->b));
        w->i = 0;
        w->t0 = now;
        w->started = 1;
    }
    for (int rot = 0; (uint32_t)(now - w->t0) >= IOQ_WBUCKET_US; rot++) {
        if (rot >= IOQ_WBUCKETS) { /* a long pause: everything is old */
            memset(w->b, 0, sizeof(w->b));
            w->t0 = now;
            break;
        }
        w->i = (w->i + 1) % IOQ_WBUCKETS;
        w->b[w->i] = 0;
        w->t0 += IOQ_WBUCKET_US;
    }
    if (v > w->b[w->i]) w->b[w->i] = v;
}

IOQ_API float ioq_wmax_get(const ioq_wmax* w) {
    float m = 0;
    for (int i = 0; i < IOQ_WBUCKETS; i++)
        if (w->b[i] > m) m = w->b[i];
    return m;
}

IOQ_API uint32_t ioq_timing_cb(ioq_timing* t, uint32_t frames, uint32_t now) {
    if (!t->have) {
        t->have = 1;
        t->start_us = t->end_us = now;
        t->frames = frames;
        return 0;
    }
    if ((uint32_t)(now - t->end_us) <= IOQ_BURST_US) {
        t->frames += frames;
        t->end_us = now;
        if (t->frames > ioq_ld(&t->st_burst_max)) ioq_st(&t->st_burst_max, t->frames);
        return 0;
    }
    /* the burst before is complete; this callback starts the next */
    uint32_t gap = now - t->start_us;
    if (gap == 0) gap = 1;
    if (t->preroll) {
        /* an output's first burst fills its device's buffer before it plays (a shared WASAPI output:
           three periods at once): not a take of its playing, nor an interval */
        t->preroll = 0;
        t->start_us = t->end_us = now;
        t->frames = frames;
        ioq_st(&t->st_burst_max, frames);
        return 0;
    }
    float fb = (float)t->frames;
    t->burst_s = t->bursts ? t->burst_s + 0.05 * (fb - t->burst_s) : fb;
    ioq_wmax_put(&t->burst_w, fb, now);
    if (t->bursts < 8) {
        /* the first intervals after opening: the smallest is the best guess of the period */
        t->nominal_us = (t->nominal_us <= 0 || gap < t->nominal_us) ? gap : t->nominal_us + 0.2 * (gap - t->nominal_us);
    } else if (gap < 1.5 * t->nominal_us) {
        t->nominal_us += 0.05 * (gap - t->nominal_us);
    } else {
        t->nominal_us += 0.002 * (gap - t->nominal_us); /* late ones barely move it */
    }
    t->bursts++;
    if (t->bursts > 2) { /* not the start-up's */
        if (gap > t->max_gap_us) t->max_gap_us = gap;
        ioq_wmax_put(&t->gap_w, (float)gap, now);
    }
    t->last_gap_us = gap;
    t->start_us = t->end_us = now;
    t->frames = frames;
    ioq_st(&t->st_nominal_us, (uint32_t)(t->nominal_us + 0.5));
    ioq_st(&t->st_max_gap_us, t->max_gap_us);
    ioq_st(&t->st_recent_gap_us, (uint32_t)ioq_wmax_get(&t->gap_w));
    ioq_st(&t->st_burst, (uint32_t)(t->burst_s + 0.5));
    float bm = ioq_wmax_get(&t->burst_w);
    ioq_st(&t->st_burst_max, (uint32_t)(bm > frames ? bm : frames));
    return gap;
}

/* ---------------------------------------------------------------- events */

IOQ_API void ioq_evq_push(ioq_evq* q, int32_t type, uint32_t t_us, int32_t a, int32_t b, int32_t c) {
    uint32_t w = q->w, r = ioq_ld(&q->r);
    if (w - r >= IOQ_EVQ) {
        ioq_inc(&q->lost);
        return;
    }
    ioq_evq_item* it = &q->it[w & (IOQ_EVQ - 1)];
    it->type = type;
    it->t_us = t_us;
    it->a = a;
    it->b = b;
    it->c = c;
    ioq_st(&q->w, w + 1);
}

IOQ_API int ioq_evq_pop(ioq_evq* q, ioq_evq_item* out) {
    uint32_t r = q->r, w = ioq_ld(&q->w);
    if (r == w) return 0;
    *out = q->it[r & (IOQ_EVQ - 1)];
    ioq_st(&q->r, r + 1);
    return 1;
}
