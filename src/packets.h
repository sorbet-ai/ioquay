/* SPDX-FileCopyrightText: 2026 Sorbet AI
 * SPDX-License-Identifier: Apache-2.0
 *
 * An input's packets (the buffers the device hands over) against its callbacks' blocks: a device
 * read may hand over several packets before miniaudio calls back (WASAPI shared mode: ten 1 ms
 * packets at once), and a block may start inside one. The capture thread pushes each packet and
 * takes, for each block, the device position and time of the block's first frame and the flags of
 * every packet that began since the last block. One thread (the device's): no atomics. */
#ifndef IOQ_PACKETS_H
#define IOQ_PACKETS_H

#include <stdint.h>
#include <string.h>

#define IOQ_PKTQ 32

typedef struct ioq_pkt {
    int64_t start;      /* the stream frame of its first frame */
    int64_t pos, us;    /* the device's position of its first frame and its capture time (0: not known) */
    int32_t n, flags;   /* frames, IOQ_BLOCK_* */
} ioq_pkt;

typedef struct ioq_pktq {
    ioq_pkt q[IOQ_PKTQ];
    uint32_t r, w;
    int64_t next;    /* the stream frame the next packet starts at */
    int32_t pending; /* flags of packets dropped unreported (a full queue) */
} ioq_pktq;

static inline void ioq_pktq_reset(ioq_pktq* q) { memset(q, 0, sizeof(*q)); }

/* a packet of n frames, following the ones before */
static inline void ioq_pktq_push(ioq_pktq* q, int32_t n, int32_t flags, int64_t pos, int64_t us) {
    if (q->w - q->r == IOQ_PKTQ) q->pending |= q->q[q->r++ % IOQ_PKTQ].flags;
    ioq_pkt* p = &q->q[q->w++ % IOQ_PKTQ];
    p->start = q->next;
    p->n = n;
    p->flags = flags;
    p->pos = pos;
    p->us = us;
    q->next += n;
}

/* the block of n frames from stream frame first: *pos and *us of its first frame (by the packet
 * that holds it, at the rate; 0 and 0 when none does), and the flags of the packets that begin
 * before the block ends and were not reported yet. The packets that end in it are done. */
static inline int32_t ioq_pktq_take(ioq_pktq* q, int64_t first, int32_t n, int32_t rate, int64_t* pos, int64_t* us) {
    int32_t flags = q->pending;
    q->pending = 0;
    *pos = *us = 0;
    while (q->r != q->w) {
        ioq_pkt* p = &q->q[q->r % IOQ_PKTQ];
        if (p->start >= first + n) break; /* a later block's */
        flags |= p->flags;
        p->flags = 0;
        if (p->start <= first && first < p->start + p->n) {
            const int64_t k = first - p->start;
            *pos = p->pos + k;
            *us = p->us && rate > 0 ? p->us + k * 1000000 / rate : 0;
        }
        if (p->start + p->n > first + n) break; /* it reaches into the next block: kept */
        q->r++;
    }
    return flags;
}

#endif
