/* SPDX-FileCopyrightText: 2026 Sorbet AI
 * SPDX-License-Identifier: Apache-2.0
 *
 * The ring, the burst timing and the event queue (nio_util.h). */
#include "nio_util.h"

#include <stdlib.h>

/* ---------------------------------------------------------------- ring */

NIO_API int nio_ring_init(nio_ring* rb, uint32_t min_frames) {
    uint32_t cap = 64;
    while (cap < min_frames) cap <<= 1;
    rb->buf = (float*)calloc((size_t)cap * 2, sizeof(float));
    rb->cap = cap;
    rb->w = 0;
    rb->r = 0;
    return rb->buf ? 0 : -1;
}

NIO_API void nio_ring_free(nio_ring* rb) {
    free(rb->buf);
    rb->buf = NULL;
    rb->cap = 0;
}

NIO_API uint32_t nio_ring_fill(nio_ring* rb) { return nio_ld(&rb->w) - nio_ld(&rb->r); }

NIO_API uint32_t nio_ring_write(nio_ring* rb, const float* src, uint32_t frames) {
    uint32_t w = rb->w, r = nio_ld(&rb->r);
    uint32_t room = rb->cap - (w - r);
    uint32_t n = frames < room ? frames : room;
    uint32_t idx = w & (rb->cap - 1);
    uint32_t first = n < rb->cap - idx ? n : rb->cap - idx;
    memcpy(rb->buf + (size_t)idx * 2, src, (size_t)first * 2 * sizeof(float));
    if (n > first) memcpy(rb->buf, src + (size_t)first * 2, (size_t)(n - first) * 2 * sizeof(float));
    nio_st(&rb->w, w + n);
    return n;
}

NIO_API uint32_t nio_ring_read(nio_ring* rb, float* dst, uint32_t frames) {
    uint32_t r = rb->r, w = nio_ld(&rb->w);
    uint32_t fill = w - r;
    uint32_t n = frames < fill ? frames : fill;
    uint32_t idx = r & (rb->cap - 1);
    uint32_t first = n < rb->cap - idx ? n : rb->cap - idx;
    memcpy(dst, rb->buf + (size_t)idx * 2, (size_t)first * 2 * sizeof(float));
    if (n > first) memcpy(dst + (size_t)first * 2, rb->buf, (size_t)(n - first) * 2 * sizeof(float));
    nio_st(&rb->r, r + n);
    return n;
}

NIO_API void nio_ring_skip(nio_ring* rb, uint32_t frames) {
    uint32_t r = rb->r, w = nio_ld(&rb->w);
    uint32_t fill = w - r;
    nio_st(&rb->r, r + (frames < fill ? frames : fill));
}

/* ---------------------------------------------------------------- timing */

NIO_API void nio_wmax_put(nio_wmax* w, float v, uint32_t now) {
    if (!w->started) {
        memset(w->b, 0, sizeof(w->b));
        w->i = 0;
        w->t0 = now;
        w->started = 1;
    }
    for (int rot = 0; (uint32_t)(now - w->t0) >= NIO_WBUCKET_US; rot++) {
        if (rot >= NIO_WBUCKETS) { /* a long pause: everything is old */
            memset(w->b, 0, sizeof(w->b));
            w->t0 = now;
            break;
        }
        w->i = (w->i + 1) % NIO_WBUCKETS;
        w->b[w->i] = 0;
        w->t0 += NIO_WBUCKET_US;
    }
    if (v > w->b[w->i]) w->b[w->i] = v;
}

NIO_API float nio_wmax_get(const nio_wmax* w) {
    float m = 0;
    for (int i = 0; i < NIO_WBUCKETS; i++)
        if (w->b[i] > m) m = w->b[i];
    return m;
}

NIO_API uint32_t nio_timing_cb(nio_timing* t, uint32_t frames, uint32_t now) {
    if (!t->have) {
        t->have = 1;
        t->start_us = t->end_us = now;
        t->frames = frames;
        return 0;
    }
    if ((uint32_t)(now - t->end_us) <= NIO_BURST_US) {
        t->frames += frames;
        t->end_us = now;
        if (t->frames > nio_ld(&t->st_burst_max)) nio_st(&t->st_burst_max, t->frames);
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
        nio_st(&t->st_burst_max, frames);
        return 0;
    }
    float fb = (float)t->frames;
    t->burst_s = t->bursts ? t->burst_s + 0.05 * (fb - t->burst_s) : fb;
    nio_wmax_put(&t->burst_w, fb, now);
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
        nio_wmax_put(&t->gap_w, (float)gap, now);
    }
    t->last_gap_us = gap;
    t->start_us = t->end_us = now;
    t->frames = frames;
    nio_st(&t->st_nominal_us, (uint32_t)(t->nominal_us + 0.5));
    nio_st(&t->st_max_gap_us, t->max_gap_us);
    nio_st(&t->st_recent_gap_us, (uint32_t)nio_wmax_get(&t->gap_w));
    nio_st(&t->st_burst, (uint32_t)(t->burst_s + 0.5));
    float bm = nio_wmax_get(&t->burst_w);
    nio_st(&t->st_burst_max, (uint32_t)(bm > frames ? bm : frames));
    return gap;
}

/* ---------------------------------------------------------------- events */

NIO_API void nio_evq_push(nio_evq* q, int32_t type, uint32_t t_us, int32_t a, int32_t b, int32_t c) {
    uint32_t w = q->w, r = nio_ld(&q->r);
    if (w - r >= NIO_EVQ) {
        nio_inc(&q->lost);
        return;
    }
    nio_evq_item* it = &q->it[w & (NIO_EVQ - 1)];
    it->type = type;
    it->t_us = t_us;
    it->a = a;
    it->b = b;
    it->c = c;
    nio_st(&q->w, w + 1);
}

NIO_API int nio_evq_pop(nio_evq* q, nio_evq_item* out) {
    uint32_t r = q->r, w = nio_ld(&q->w);
    if (r == w) return 0;
    *out = q->it[r & (NIO_EVQ - 1)];
    nio_st(&q->r, r + 1);
    return 1;
}
