/* SPDX-FileCopyrightText: 2026 Sorbet AI
 * SPDX-License-Identifier: Apache-2.0
 *
 * ioquay's MIDI input to the app's sinks (see ioquay_midi.h).
 *
 * Locks (both static, so nothing needs ioq_midi_init to exist):
 *   table    the device table, the list, the system's handles; held while opening and closing
 *            inputs (WinMM's midiInClose waits for its callbacks, which never take this lock).
 *   deliver  everything a message touches: each device's parser, counters and live flag, the
 *            sink, the monitor ring. The driver's callback takes only this one, for one batch.
 * Order: table, then deliver. A system call that waits for callbacks (midiInStop/Reset/Close,
 * MIDIPortDisconnectSource) is never made with deliver held.
 *
 * Each open carries a session number (in WinMM's dwInstance, CoreMIDI's connection refCon, with
 * the slot): a late callback of an earlier connection is ignored under the deliver lock.
 */
#include "ioquay_midi.h"
#include "midi_internal.h"
#ifdef IOQ_TESTING
#include "ioquay_test.h"
#endif
#include "platform.h"
#include "ioquay_util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#  include <mmsystem.h>
#endif

#if defined(__APPLE__)
#  include <CoreFoundation/CoreFoundation.h>
#  include <CoreMIDI/CoreMIDI.h>
#  include <mach/mach_time.h>
#elif defined(IOQ_ALSA_SEQ)
#  include <alsa/asoundlib.h>
#  include <poll.h>
#  include <unistd.h>
#endif

/* ======================================================================== the parser */

void ioq_midi_parser_reset(ioq_midi_parser* p) { memset(p, 0, sizeof(*p)); }

int ioq_midi_parse(ioq_midi_parser* p, const uint8_t* in, int n, uint8_t* out, int max_packets, int* used) {
    int k = 0, i = 0;
    for (; i < n; i++) {
        const uint8_t b = in[i];
        if (b >= 0xF8) continue; /* real time (clock, start, stop, active sensing, reset): dropped, the state untouched */
        if (b & 0x80) {
            p->have = 0;
            p->skip = 0;
            p->sysex = 0;
            if (b < 0xF0) {
                p->status = b;
                p->need = (b & 0xF0) == 0xC0 || (b & 0xF0) == 0xD0 ? 1 : 2;
            } else {
                p->status = 0; /* system common cancels running status */
                if (b == 0xF0) p->sysex = 1;
                else if (b == 0xF1 || b == 0xF3) p->skip = 1;
                else if (b == 0xF2) p->skip = 2;
            }
            continue;
        }
        if (p->sysex) continue;
        if (p->skip) {
            p->skip--;
            continue;
        }
        if (!p->status) continue; /* data without a status: dropped */
        p->data[p->have++] = b;
        if (p->have < p->need) continue;
        if (k >= max_packets) {
            p->have--; /* keep this byte for the next call */
            break;
        }
        uint8_t* o = out + 4 * k++;
        o[0] = (uint8_t)(p->status >> 4); /* cable 0, CIN = the status nibble */
        o[1] = p->status;
        o[2] = p->data[0];
        o[3] = p->need == 2 ? p->data[1] : 0;
        p->have = 0;
    }
    if (used) *used = i;
    return k;
}

/* ======================================================================== state */

typedef struct {
    int used;
    char id[256], name[256];
    char key[256]; /* the port it is bound to (osdev.key) */
    int present, listed, gone, open, is_virtual;
    int32_t error, os_error;
    uint64_t seen; /* the refresh that saw it last (slot reuse: the oldest goes first) */
    /* under the deliver lock */
    int live;
    uint32_t session;
    uint32_t next_delivery, serving;
    uint32_t messages;
    int64_t last_us;
    ioq_midi_parser parser;
    int protocol; /* 1 bytes, 2 UMP */
    char link[256]; /* ioq_midi_device.link */
#if defined(_WIN32)
    UINT index;
    HMIDIIN h;
    int wms; /* a Windows MIDI Services endpoint (protocol 2) */
#elif defined(__APPLE__)
    MIDIEndpointRef src;
#elif defined(IOQ_ALSA_SEQ)
    int client, port; /* the sequencer port */
#endif
#ifdef IOQ_TESTING
    int fake; /* a port of ioq_test_midi_system's */
#endif
} mdev;

/* One input of the system's enumeration. id: what the app keeps (stable across runs: its name, made
 * unique by ids_from_names, or a CoreMIDI source's or an endpoint's id); key: the port itself, while it is plugged in
 * (WinMM: its device interface and the port's place on it; ALSA: the client and port; CoreMIDI and
 * Windows MIDI Services: the id), "" when the system does not say. Same-named ports' ids follow
 * the enumeration order, which shifts when one goes; an open input stays with its key. */
typedef struct {
    char id[256], name[256], key[256];
    int protocol;
    char link[256];
#if defined(_WIN32)
    UINT index;
    int wms;
#elif defined(__APPLE__)
    MIDIEndpointRef src;
#elif defined(IOQ_ALSA_SEQ)
    int client, port;
#endif
#ifdef IOQ_TESTING
    int fake;
#endif
} osdev;

static ioq_lock g_table = IOQ_LOCK_INIT, g_deliver = IOQ_LOCK_INIT;

static struct {
    int inited;
    mdev dev[IOQ_MIDI_MAX];
    int order[IOQ_MIDI_MAX], norder;
    uint32_t gen;
    uint64_t refreshes;
    osdev os[IOQ_MIDI_MAX]; /* scratch of one enumeration */
    /* deliver lock */
    ioq_midi1_fn midi1;
    ioq_ump_fn ump;
    void* user;
    ioq_midi_event ring[IOQ_MIDI_RING];
    uint32_t rw, rr, lost, sink_lost;
#if defined(__APPLE__)
    MIDIClientRef client;
    MIDIPortRef port, port2; /* MIDI 1.0 bytes; MIDI 2.0 UMP */
    CFStringRef cf_name, cf_in, cf_in2; /* the app's name, and its ports' */
#ifdef IOQ_TESTING
    MIDIEndpointRef test_src; /* ioq_test_ump_source: a virtual MIDI 2.0 source */
    CFStringRef cf_test;
#endif
    ioq_thread thread;
    void* started;          /* set once the thread made the client (or could not) */
    volatile uint32_t ready; /* 0 starting, 1 the client is there, 2 it could not be made (the thread returned) */
#endif
} M;

static int64_t now_us(void) { return (int64_t)ioq_clock_us(); }

/* the delivery in progress on this thread (ioq_midi_current) */
#if defined(_MSC_VER)
#  define IOQ_TLS __declspec(thread)
#else
#  define IOQ_TLS _Thread_local
#endif
static IOQ_TLS int t_slot, t_delivering;
static IOQ_TLS int64_t t_time;

static void* refcon(int slot, uint32_t session) { return (void*)(uintptr_t)(((uintptr_t)session << 8) | (uintptr_t)slot); }

/* ======================================================================== ids */

/* c is another port's id already, or (suffixed) another port's name */
static int id_taken(const osdev* o, int n, int self, const char* c, int suffixed) {
    for (int i = 0; i < n; i++)
        if (i != self && ((o[i].id[0] && strcmp(o[i].id, c) == 0) || (suffixed && strcmp(o[i].name, c) == 0))) return 1;
    return 0;
}

/* The ids of the ports the system gives no id of their own (id "": WinMM's, ALSA's): in enumeration
 * order, the name, else "<name>#2", "#3", ..., the first that is no other port's id nor any port's
 * name, so no two ports share an id and no id is another port's name. One scheme for every system. */
static void ids_from_names(osdev* o, int n) {
    for (int j = 0; j < n; j++) {
        if (o[j].id[0]) continue;
        char base[240]; /* (room for the suffix: the ids stay apart however long the name) */
        ioq_p_copy(base, o[j].name, sizeof(base));
        for (int k = 1;; k++) {
            char c[256];
            if (k == 1) ioq_p_copy(c, o[j].name, sizeof(c));
            else snprintf(c, sizeof(c), "%s#%d", base, k);
            if (!id_taken(o, n, j, c, k > 1)) { /* (at most 2n candidates are taken) */
                ioq_p_copy(o[j].id, c, sizeof(o[j].id));
                break;
            }
        }
    }
}

/* ======================================================================== delivery */

static void ring_push(int slot, const uint8_t* pk, int64_t t) {
    if (M.rw - M.rr >= IOQ_MIDI_RING) {
        M.lost++;
        return;
    }
    ioq_midi_event* e = &M.ring[M.rw % IOQ_MIDI_RING];
    e->t_us = t;
    e->device = slot;
    e->len = (uint8_t)(pk[0] == 0xC || pk[0] == 0xD ? 2 : 3);
    e->bytes[0] = pk[1];
    e->bytes[1] = pk[2];
    e->bytes[2] = pk[3];
    M.rw++;
}

/* the input's delivery is current: open, and the same open (g_deliver held) */
static int is_live(const mdev* d, uint32_t session) { return d->live && d->session == session; }

/* Serialize each input, including a batch that temporarily lets other
 * inputs and close/set_sinks through while waiting for room. Tickets
 * belong to one open only. A close cancels all its waiters. */
static int begin_delivery(mdev* d, uint32_t session) {
    if (!is_live(d, session)) return 0;
    const uint32_t ticket = d->next_delivery++;
    while (d->serving != ticket) {
        ioq_p_unlock(&g_deliver);
        ioq_sleep_ms(1);
        ioq_p_lock(&g_deliver);
        if (!is_live(d, session)) return 0;
    }
    return 1;
}

/* k packets of a MIDI 1.0 input (d, session) to the sinks (g_deliver held): to midi1 when it is
   set, else to ump as MIDI 1.0 in UMP (type 2, group 0). midi1 takes all or none; none (0) is the
   receiver's room full (sv_midi_write: the board's unsent MIDI), so they are written again every
   millisecond while it drains, the lock let go of meanwhile (sinks switched in between get them,
   as they would have from the start; the previous ones are no longer called; an input closed in
   between has them dropped), for up to IOQ_MIDI_SINK_WAIT_MS; only past that are they lost,
   counted (ioq_midi_sink_lost). Never a part of a batch. */
static void to_sinks(const mdev* d, uint32_t session, const uint8_t* pk, int k) {
    /* (by the clock: a 1 ms sleep is 15.6 ms on Windows without a 1 ms timer period, so 500 tries
       were 8 s) */
    const int64_t until = ioq_clock_us() + (int64_t)IOQ_MIDI_SINK_WAIT_MS * 1000;
    while (is_live(d, session)) {
        if (!M.midi1) {
            if (M.ump) {
                uint32_t w[64];
                for (int j = 0; j < k; j++) w[j] = 0x20000000u | (uint32_t)pk[4 * j + 1] << 16 | (uint32_t)pk[4 * j + 2] << 8 | pk[4 * j + 3];
                M.ump(M.user, w, k);
            }
            return;
        }
        if (M.midi1(M.user, pk, 4 * k) != 0) return;
        if (ioq_clock_us() >= until) {
            M.sink_lost += (uint32_t)k;
            return;
        }
        ioq_p_unlock(&g_deliver);
        ioq_sleep_ms(1);
        ioq_p_lock(&g_deliver);
    }
}

/* bytes of one input (slot, session) through its parser to the sink and the monitor */
static int deliver(int slot, uint32_t session, const uint8_t* bytes, int n, int64_t t) {
    if (slot < 0 || slot >= IOQ_MIDI_MAX) return 0;
    uint8_t pk[64 * 4];
    int total = 0;
    ioq_p_lock(&g_deliver);
    mdev* d = &M.dev[slot];
    if (begin_delivery(d, session)) {
        while (n > 0 && is_live(d, session)) { /* (to_midi1 lets the lock go: the input may close) */
            int used = 0;
            const int k = ioq_midi_parse(&d->parser, bytes, n, pk, 64, &used); /* (64: to_sinks' words) */
            bytes += used;
            n -= used;
            if (k == 0) break;
            for (int j = 0; j < k; j++) ring_push(slot, pk + 4 * j, t);
            d->messages += (uint32_t)k;
            d->last_us = t;
            total += k;
            t_slot = slot;
            t_time = t;
            t_delivering = 1;
            to_sinks(d, session, pk, k);
            t_delivering = 0;
        }
        if (is_live(d, session)) d->serving++;
    }
    ioq_p_unlock(&g_deliver);
    return total;
}

/* ---- UMP */

int ioq_ump_words(uint32_t w) {
    static const int8_t size[16] = {1, 1, 1, 2, 2, 4, 1, 1, 2, 2, 2, 3, 3, 4, 4, 4};
    return size[(w >> 28) & 0xF];
}

static void ring_push_ump(int slot, uint32_t w, int64_t t) {
    if (M.rw - M.rr >= IOQ_MIDI_RING) {
        M.lost++;
        return;
    }
    ioq_midi_event* e = &M.ring[M.rw % IOQ_MIDI_RING];
    e->t_us = t;
    e->device = slot;
    e->len = 4;
    e->bytes[0] = (uint8_t)(w >> 16);
    e->bytes[1] = (uint8_t)(w >> 8);
    e->bytes[2] = (uint8_t)w;
    M.rw++;
}

int ioq_midi_deliver_ump(int slot, uint32_t session, const uint32_t* words, int n, int64_t t) {
    if (slot < 0 || slot >= IOQ_MIDI_MAX || n <= 0) return 0;
    int packets = 0;
    ioq_p_lock(&g_deliver);
    mdev* d = &M.dev[slot];
    if (begin_delivery(d, session)) {
        for (int i = 0; i < n; i += ioq_ump_words(words[i])) {
            ring_push_ump(slot, words[i], t);
            packets++;
        }
        d->messages += (uint32_t)packets;
        d->last_us = t;
        t_slot = slot;
        t_time = t;
        t_delivering = 1;
        if (M.ump) M.ump(M.user, words, n);
        t_delivering = 0;
        d->serving++;
    }
    ioq_p_unlock(&g_deliver);
    return packets;
}

static void set_live(mdev* d, int live) {
    ioq_p_lock(&g_deliver);
    if (live) {
        d->session++;
        d->next_delivery = d->serving = 0;
        ioq_midi_parser_reset(&d->parser);
    }
    d->live = live;
    ioq_p_unlock(&g_deliver);
}

/* ======================================================================== the system: WinMM */
#if defined(_WIN32)

#if defined(IOQ_NO_WMS)
/* built without the Windows MIDI Services SDK: no MIDI 2.0 */
int ioq_wms_init(void) { return 0; }
void ioq_wms_shutdown(void) {}
void ioq_wms_status(char* out, int max) { ioq_p_copy(out, "this build has no Windows MIDI Services support", (size_t)max); }
int ioq_wms_enumerate(ioq_wms_endpoint* out, int max) {
    (void)out;
    (void)max;
    return 0;
}
int ioq_wms_open(const char* id, int slot, uint32_t session, int32_t* hresult) {
    (void)id;
    (void)slot;
    (void)session;
    *hresult = 0;
    return IOQ_ERR_NOT_FOUND;
}
void ioq_wms_close(int slot) { (void)slot; }
#ifdef IOQ_TESTING
void ioq_wms_diagnostic(int on) { (void)on; }
int ioq_wms_test_source(char* id_out, int max) {
    (void)id_out;
    (void)max;
    return IOQ_ERR_NOT_FOUND;
}
int ioq_wms_test_send(const uint32_t* words, int n) {
    (void)words;
    (void)n;
    return IOQ_ERR_NOT_FOUND;
}
#endif
#endif

static void CALLBACK winmm_cb(HMIDIIN h, UINT msg, DWORD_PTR inst, DWORD_PTR p1, DWORD_PTR p2) {
    (void)h;
    (void)p2;
    if (msg != MIM_DATA && msg != MIM_MOREDATA) return; /* MIM_LONGDATA never comes: no SysEx buffers are given */
    const int64_t t = now_us();
    const uint8_t st = (uint8_t)(p1 & 0xFF);
    uint8_t b[3] = {st, (uint8_t)((p1 >> 8) & 0x7F), (uint8_t)((p1 >> 16) & 0x7F)};
    /* WinMM expands running status: every short message carries its status */
    int len = 1;
    if (st >= 0x80 && st < 0xF0) len = (st & 0xF0) == 0xC0 || (st & 0xF0) == 0xD0 ? 2 : 3;
    else if (st == 0xF1 || st == 0xF3) len = 2;
    else if (st == 0xF2) len = 3;
    deliver((int)(inst & 0xFF), (uint32_t)(inst >> 8), b, len, t);
}

#ifndef DRV_QUERYDEVICEINTERFACE
#define DRV_QUERYDEVICEINTERFACE (DRV_RESERVED + 12)
#define DRV_QUERYDEVICEINTERFACESIZE (DRV_RESERVED + 13)
#endif

/* a WinMM input's device interface path (UTF-8, "" when the driver does not say) */
static void winmm_interface(UINT i, char* out, int size) {
    out[0] = 0;
    ULONG bytes = 0;
    if (midiInMessage((HMIDIIN)(UINT_PTR)i, DRV_QUERYDEVICEINTERFACESIZE, (DWORD_PTR)&bytes, 0) != MMSYSERR_NOERROR || bytes < 4 || bytes > 2048) return;
    wchar_t path[1024];
    if (midiInMessage((HMIDIIN)(UINT_PTR)i, DRV_QUERYDEVICEINTERFACE, (DWORD_PTR)path, bytes) != MMSYSERR_NOERROR) return;
    path[bytes / sizeof(wchar_t) - 1] = 0;
    if (WideCharToMultiByte(CP_UTF8, 0, path, -1, out, size, NULL, NULL) <= 0) out[0] = 0;
}

/* the WinMM input (index, name) is the endpoint's j-th MIDI 1.0 port: the port number and the name
 * both (WinMM's name is the port's cut to 31 characters); a name alone is no link: another device
 * may carry it */
int ioq_wms_port_is(const ioq_wms_endpoint* e, int j, unsigned index, const char* name) {
    const char* pn = e->midi1_name[j];
    return e->midi1_number[j] == (int)index && pn[0] && strncmp(name, pn, 31) == 0 && (strlen(name) >= 31 || strcmp(name, pn) == 0);
}

static int os_enumerate(osdev* out, int max) {
    UINT n = midiInGetNumDevs();
    int k = 0;
    for (UINT i = 0; i < n && k < max; i++) {
        MIDIINCAPSW caps;
        memset(&caps, 0, sizeof(caps));
        if (midiInGetDevCapsW(i, &caps, sizeof(caps)) != MMSYSERR_NOERROR) continue;
        char name[256];
        int w = WideCharToMultiByte(CP_UTF8, 0, caps.szPname, -1, name, (int)sizeof(name), NULL, NULL);
        if (w <= 0) ioq_p_copy(name, "MIDI input", sizeof(name));
        ioq_p_copy(out[k].name, name, sizeof(out[k].name));
        out[k].id[0] = 0; /* (from its name: ids_from_names) */
        /* the key: the device interface, and the port's place among its ports (in index order) */
        char path[240];
        winmm_interface(i, path, (int)sizeof(path));
        out[k].key[0] = 0;
        if (path[0]) {
            int nth = 1;
            for (int j = 0; j < k; j++)
                if (strncmp(out[j].key, path, strlen(path)) == 0 && out[j].key[strlen(path)] == '|') nth++;
            snprintf(out[k].key, sizeof(out[k].key), "%s|%d", path, nth);
        }
        out[k].index = i;
        out[k].protocol = 1;
        out[k].wms = 0;
        out[k].link[0] = 0;
        k++;
    }
    const int nwinmm = k;
    /* MIDI 2.0: Windows MIDI Services' UMP-native endpoints. The WinMM ports the service makes
     * for an endpoint (one per group) carry its notes: they get the endpoint's id as their link, so
     * the app opens the endpoint alone (the service's own association, by port number and name;
     * never a guess from the names alone). */
    static ioq_wms_endpoint e[IOQ_MIDI_MAX];
    const int n2 = ioq_wms_enumerate(e, max - k);
    for (int i = 0; i < n2 && k < max; i++) {
        ioq_p_copy(out[k].id, e[i].id, sizeof(out[k].id));
        ioq_p_copy(out[k].key, e[i].id, sizeof(out[k].key));
        ioq_p_copy(out[k].name, e[i].name, sizeof(out[k].name));
        out[k].protocol = 2;
        out[k].wms = 1;
        out[k].index = 0;
        out[k].link[0] = 0;
        for (int j = 0; j < e[i].midi1_count; j++) {
            for (int w = 0; w < nwinmm; w++) {
                if (ioq_wms_port_is(&e[i], j, out[w].index, out[w].name)) {
                    ioq_p_copy(out[w].link, e[i].id, sizeof(out[w].link));
                    ioq_p_copy(out[k].link, e[i].id, sizeof(out[k].link));
                }
            }
        }
        k++;
    }
    return k;
}

static void os_take(mdev* d, const osdev* o) {
    d->index = o->index;
    d->wms = o->wms;
    d->protocol = o->protocol;
    ioq_p_copy(d->link, o->link, sizeof(d->link));
}

static int32_t os_open(mdev* d, int slot) {
    if (d->wms) return ioq_wms_open(d->id, slot, d->session, &d->os_error);
    HMIDIIN h = NULL;
    MMRESULT r = midiInOpen(&h, d->index, (DWORD_PTR)winmm_cb, (DWORD_PTR)refcon(slot, d->session), CALLBACK_FUNCTION);
    d->os_error = (int32_t)r;
    if (r == MMSYSERR_ALLOCATED) return IOQ_ERR_MIDI_IN_USE;
    if (r != MMSYSERR_NOERROR) return r == MMSYSERR_BADDEVICEID || r == MMSYSERR_NODRIVER ? IOQ_ERR_NOT_FOUND : IOQ_ERR_MIDI_OPEN;
    r = midiInStart(h);
    if (r != MMSYSERR_NOERROR) {
        d->os_error = (int32_t)r;
        midiInClose(h);
        return IOQ_ERR_MIDI_OPEN;
    }
    d->h = h;
    d->os_error = 0;
    return IOQ_OK;
}

static void os_close(mdev* d) {
    if (d->wms) {
        ioq_wms_close((int)(d - M.dev)); /* returns once the connection is gone */
        return;
    }
    if (!d->h) return;
    midiInStop(d->h);
    midiInReset(d->h);
    midiInClose(d->h); /* returns once no callback of it runs */
    d->h = NULL;
}

static int32_t os_init(void) {
    ioq_wms_init(); /* MIDI 2.0 when Windows MIDI Services is there; WinMM either way */
    return IOQ_OK;
}
static void os_shutdown(void) { ioq_wms_shutdown(); }

/* ======================================================================== the system: CoreMIDI */
#elif defined(__APPLE__)

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"

static void mac_read(const MIDIPacketList* pl, void* port_ref, void* conn_ref) {
    (void)port_ref;
    const uintptr_t rc = (uintptr_t)conn_ref;
    const int slot = (int)(rc & 0xFF);
    const uint32_t session = (uint32_t)(rc >> 8);
    /* the packet list in one pass, a sink call per run of packets of one time stamp (each message at
       its packet's time), batched up to 1 KB; a message may span packets (the parser carries it) */
    uint8_t buf[1024];
    int n = 0;
    MIDITimeStamp ts = 0;
    int64_t t = 0;
    const MIDIPacket* p = &pl->packet[0];
    for (UInt32 i = 0; i < pl->numPackets; i++) {
        if (n && p->timeStamp != ts) {
            deliver(slot, session, buf, n, t);
            n = 0;
        }
        if (!n) {
            ts = p->timeStamp;
            t = ts ? (int64_t)ioq_p_device_time_us((uint64_t)ts) : now_us();
        }
        const int len = (int)p->length;
        for (int j = 0; j < len;) {
            int c = len - j;
            if (c > (int)sizeof(buf) - n) c = (int)sizeof(buf) - n;
            memcpy(buf + n, p->data + j, (size_t)c);
            n += c;
            j += c;
            if (n == (int)sizeof(buf)) {
                deliver(slot, session, buf, n, t);
                n = 0;
            }
        }
        p = MIDIPacketNext(p);
    }
    if (n) deliver(slot, session, buf, n, t);
}

#pragma clang diagnostic pop

/* a MIDI 2.0 source's event list: its packets' words, untouched, a delivery per run of packets of
 * one time stamp (up to 256 words at a time) */
static void mac_read_ump(const MIDIEventList* el, void* conn_ref) {
    const uintptr_t rc = (uintptr_t)conn_ref;
    const int slot = (int)(rc & 0xFF);
    const uint32_t session = (uint32_t)(rc >> 8);
    uint32_t buf[256];
    int n = 0;
    MIDITimeStamp ts = 0;
    int64_t t = 0;
    const MIDIEventPacket* p = &el->packet[0];
    for (UInt32 i = 0; i < el->numPackets; i++) {
        const int wc = (int)p->wordCount;
        if (n && (p->timeStamp != ts || n + wc > (int)(sizeof(buf) / sizeof(buf[0])))) {
            ioq_midi_deliver_ump(slot, session, buf, n, t);
            n = 0;
        }
        if (!n) {
            ts = p->timeStamp;
            t = ts ? (int64_t)ioq_p_device_time_us((uint64_t)ts) : now_us();
        }
        for (int j = 0; j < wc && n < (int)(sizeof(buf) / sizeof(buf[0])); j++) buf[n++] = p->words[j];
        p = MIDIEventPacketNext(p);
    }
    if (n) ioq_midi_deliver_ump(slot, session, buf, n, t);
}

static void mac_timer(CFRunLoopTimerRef t, void* info) {
    (void)t;
    (void)info;
}

/* the client lives on this thread's run loop: CoreMIDI keeps the client's view of the system
 * (the source list) current through it, whatever thread the caller is on */
static CFStringRef cf_named(const char* suffix) {
    char b[160];
    snprintf(b, sizeof(b), "%s%s", ioq_midi_internal_client(), suffix);
    return CFStringCreateWithCString(NULL, b, kCFStringEncodingUTF8);
}

static void mac_thread(void* arg) {
    (void)arg;
    if (!M.cf_name) {
        M.cf_name = cf_named("");
        M.cf_in = cf_named(" input");
        M.cf_in2 = cf_named(" MIDI 2.0 input");
#ifdef IOQ_TESTING
        M.cf_test = cf_named(" test MIDI 2.0 source");
#endif
    }
    CFRunLoopRef rl = CFRunLoopGetCurrent();
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    OSStatus s = MIDIClientCreate(M.cf_name, NULL, NULL, &M.client);
    if (s == noErr) s = MIDIInputPortCreate(M.client, M.cf_in, mac_read, NULL, &M.port);
#pragma clang diagnostic pop
    if (s == noErr) {
        s = MIDIInputPortCreateWithProtocol(M.client, M.cf_in2, kMIDIProtocol_2_0, &M.port2,
                                            ^(const MIDIEventList* el, void* conn) { mac_read_ump(el, conn); });
    }
    if (s != noErr) {
        if (M.port2) MIDIPortDispose(M.port2);
        if (M.port) MIDIPortDispose(M.port);
        if (M.client) MIDIClientDispose(M.client);
        M.port2 = M.port = 0;
        M.client = 0;
        __atomic_store_n(&M.ready, 2u, __ATOMIC_RELEASE);
        ioq_p_signal_set(M.started);
        return;
    }
    /* (a timer far off keeps the run loop from running out of sources) */
    CFRunLoopTimerRef keep = CFRunLoopTimerCreate(NULL, CFAbsoluteTimeGetCurrent() + 1e7, 1e7, 0, 0, mac_timer, NULL);
    CFRunLoopAddTimer(rl, keep, kCFRunLoopDefaultMode);
    __atomic_store_n(&M.ready, 1u, __ATOMIC_RELEASE);
    ioq_p_signal_set(M.started);
    for (;;) CFRunLoopRunInMode(kCFRunLoopDefaultMode, 1e6, false);
}

/* The client lives as long as the process (as Windows MIDI Services' worker does): a CoreMIDI
 * client created again in a process that disposed one can fail (a CI runner's headless CoreMIDI
 * refused it: "the system's MIDI set up" after an earlier init and shutdown in the same process).
 * A shutdown closes every input (ioq_midi_shutdown forgets them all) and keeps the client and its
 * thread; the next init takes them up again. The wait for the client is bounded: a thread still
 * making it when the wait ends is left to finish (a later init finds it ready), never joined. */
static int32_t os_init(void) {
    const uint32_t r = __atomic_load_n(&M.ready, __ATOMIC_ACQUIRE);
    if (M.thread && r == 1) return IOQ_OK;
    if (M.thread && r == 0) return IOQ_ERR_MIDI_SYSTEM; /* (still making it) */
    if (M.thread) ioq_p_thread_join(M.thread); /* (it could not: it has returned) */
    M.thread = NULL;
    if (!M.started && !(M.started = ioq_p_signal_new())) return IOQ_ERR_MIDI_SYSTEM;
    ioq_p_signal_wait(M.started, 0); /* (an earlier thread's signal, unwaited) */
    __atomic_store_n(&M.ready, 0u, __ATOMIC_RELEASE);
    M.thread = ioq_p_thread_start(mac_thread, NULL);
    if (!M.thread) return IOQ_ERR_MIDI_SYSTEM;
    ioq_p_signal_wait(M.started, 5000);
    return __atomic_load_n(&M.ready, __ATOMIC_ACQUIRE) == 1 ? IOQ_OK : IOQ_ERR_MIDI_SYSTEM;
}

static void os_shutdown(void) {
    /* the client and its thread stay (os_init above); the inputs are closed by the caller */
}

static void cfstr_utf8(CFStringRef s, char* out, int size) {
    out[0] = 0;
    if (s && !CFStringGetCString(s, out, size, kCFStringEncodingUTF8)) out[0] = 0;
}

static int os_enumerate(osdev* out, int max) {
    if (!M.client) return 0;
    const ItemCount n = MIDIGetNumberOfSources();
    int k = 0;
    for (ItemCount i = 0; i < n && k < max; i++) {
        MIDIEndpointRef e = MIDIGetSource(i);
        if (!e) continue;
        SInt32 offline = 0, uid = 0;
        if (MIDIObjectGetIntegerProperty(e, kMIDIPropertyOffline, &offline) == noErr && offline) continue;
        if (MIDIObjectGetIntegerProperty(e, kMIDIPropertyUniqueID, &uid) != noErr) continue;
        CFStringRef nm = NULL;
        out[k].name[0] = 0;
        if (MIDIObjectGetStringProperty(e, kMIDIPropertyDisplayName, &nm) == noErr && nm) {
            cfstr_utf8(nm, out[k].name, (int)sizeof(out[k].name));
            CFRelease(nm);
        }
        if (!out[k].name[0] && MIDIObjectGetStringProperty(e, kMIDIPropertyName, &nm) == noErr && nm) {
            cfstr_utf8(nm, out[k].name, (int)sizeof(out[k].name));
            CFRelease(nm);
        }
        if (!out[k].name[0]) ioq_p_copy(out[k].name, "MIDI source", sizeof(out[k].name));
        snprintf(out[k].id, sizeof(out[k].id), "%d", (int)uid);
        ioq_p_copy(out[k].key, out[k].id, sizeof(out[k].key));
        out[k].src = e;
        SInt32 proto = 0;
        out[k].protocol = MIDIObjectGetIntegerProperty(e, kMIDIPropertyProtocolID, &proto) == noErr && proto == kMIDIProtocol_2_0 ? 2 : 1;
        /* the entity (one port of one device): two sources of one entity are two views of it */
        out[k].link[0] = 0;
        MIDIEntityRef ent = 0;
        SInt32 euid = 0;
        if (MIDIEndpointGetEntity(e, &ent) == noErr && ent && MIDIObjectGetIntegerProperty(ent, kMIDIPropertyUniqueID, &euid) == noErr) {
            snprintf(out[k].link, sizeof(out[k].link), "entity:%d", (int)euid);
        }
        k++;
    }
    return k;
}

static void os_take(mdev* d, const osdev* o) {
    d->src = o->src;
    d->protocol = o->protocol;
    ioq_p_copy(d->link, o->link, sizeof(d->link));
}

static int32_t os_open(mdev* d, int slot) {
    OSStatus s = MIDIPortConnectSource(d->protocol == 2 ? M.port2 : M.port, d->src, refcon(slot, d->session));
    d->os_error = (int32_t)s;
    if (s == kMIDIObjectNotFound) return IOQ_ERR_NOT_FOUND;
    return s == noErr ? IOQ_OK : IOQ_ERR_MIDI_OPEN;
}

static void os_close(mdev* d) {
    const MIDIPortRef p = d->protocol == 2 ? M.port2 : M.port;
    if (p && d->src) MIDIPortDisconnectSource(p, d->src); /* a stale ref (unplugged) just fails */
}

/* ======================================================================== the system: the ALSA sequencer */
#elif defined(IOQ_ALSA_SEQ)

/* The library is a sequencer client with one input port; an open input is a subscription from its
 * port to ours. The events come on a thread of this library, as MIDI bytes to the parser. */
static struct {
    snd_seq_t* seq;
    int me, port;
    int wake[2];
    ioq_thread thread;
    volatile uint32_t quit;
} A = {NULL, -1, -1, {-1, -1}, NULL, 0};

static int alsa_bytes(const snd_seq_event_t* ev, uint8_t* b) {
    const snd_seq_ev_note_t* nt = &ev->data.note;
    const snd_seq_ev_ctrl_t* c = &ev->data.control;
    switch (ev->type) {
        case SND_SEQ_EVENT_NOTEON: b[0] = 0x90 | (nt->channel & 15); b[1] = nt->note & 127; b[2] = nt->velocity & 127; return 3;
        case SND_SEQ_EVENT_NOTEOFF: b[0] = 0x80 | (nt->channel & 15); b[1] = nt->note & 127; b[2] = nt->off_velocity & 127; return 3;
        case SND_SEQ_EVENT_KEYPRESS: b[0] = 0xA0 | (nt->channel & 15); b[1] = nt->note & 127; b[2] = nt->velocity & 127; return 3;
        case SND_SEQ_EVENT_CONTROLLER: b[0] = 0xB0 | (c->channel & 15); b[1] = c->param & 127; b[2] = c->value & 127; return 3;
        case SND_SEQ_EVENT_PGMCHANGE: b[0] = 0xC0 | (c->channel & 15); b[1] = c->value & 127; return 2;
        case SND_SEQ_EVENT_CHANPRESS: b[0] = 0xD0 | (c->channel & 15); b[1] = c->value & 127; return 2;
        case SND_SEQ_EVENT_PITCHBEND: {
            const int v = c->value + 8192; /* (-8192 .. 8191 -> 14 bits) */
            b[0] = 0xE0 | (c->channel & 15);
            b[1] = v & 127;
            b[2] = (v >> 7) & 127;
            return 3;
        }
        default: return 0;
    }
}

static void alsa_thread(void* arg) {
    (void)arg;
    const int n = snd_seq_poll_descriptors_count(A.seq, POLLIN);
    struct pollfd fds[17];
    const int nf = n > 16 ? 16 : n;
    snd_seq_poll_descriptors(A.seq, fds, (unsigned)nf, POLLIN);
    fds[nf].fd = A.wake[0];
    fds[nf].events = POLLIN;
    fds[nf].revents = 0;
    while (!ioq_ld(&A.quit)) {
        if (poll(fds, (nfds_t)(nf + 1), 500) <= 0) continue;
        snd_seq_event_t* ev = NULL;
        while (!ioq_ld(&A.quit) && snd_seq_event_input_pending(A.seq, 1) > 0 && snd_seq_event_input(A.seq, &ev) >= 0 && ev) {
            const int64_t t = now_us();
            uint8_t b[3];
            const int len = alsa_bytes(ev, b);
            if (!len) continue;
            int slot = -1;
            uint32_t session = 0;
            ioq_p_lock(&g_deliver);
            for (int i = 0; i < IOQ_MIDI_MAX && slot < 0; i++)
                if (M.dev[i].live && !M.dev[i].is_virtual && M.dev[i].client == ev->source.client && M.dev[i].port == ev->source.port) {
                    slot = i;
                    session = M.dev[i].session;
                }
            ioq_p_unlock(&g_deliver);
            if (slot >= 0) deliver(slot, session, b, len, t);
        }
    }
}

static int32_t os_init(void) {
    if (snd_seq_open(&A.seq, "default", SND_SEQ_OPEN_INPUT, 0) < 0) {
        A.seq = NULL;
        return IOQ_ERR_MIDI_SYSTEM;
    }
    snd_seq_set_client_name(A.seq, ioq_midi_internal_client());
    A.me = snd_seq_client_id(A.seq);
    char pn[96];
    snprintf(pn, sizeof(pn), "%s in", ioq_midi_internal_client());
    A.port = snd_seq_create_simple_port(A.seq, pn, SND_SEQ_PORT_CAP_WRITE | SND_SEQ_PORT_CAP_SUBS_WRITE,
                                        SND_SEQ_PORT_TYPE_MIDI_GENERIC | SND_SEQ_PORT_TYPE_APPLICATION);
    if (A.port < 0 || pipe(A.wake) != 0) {
        snd_seq_close(A.seq);
        A.seq = NULL;
        return IOQ_ERR_MIDI_SYSTEM;
    }
    ioq_st(&A.quit, 0);
    A.thread = ioq_p_thread_start(alsa_thread, NULL);
    if (!A.thread) { /* (no thread: no input would ever deliver) */
        snd_seq_close(A.seq);
        A.seq = NULL;
        for (int k = 0; k < 2; k++) close(A.wake[k]);
        A.wake[0] = A.wake[1] = -1;
        return IOQ_ERR_MIDI_SYSTEM;
    }
    return IOQ_OK;
}

static void os_shutdown(void) {
    if (!A.seq) return;
    ioq_st(&A.quit, 1);
    if (A.wake[1] >= 0) (void)!write(A.wake[1], "x", 1);
    ioq_p_thread_join(A.thread);
    A.thread = NULL;
    snd_seq_close(A.seq);
    A.seq = NULL;
    for (int k = 0; k < 2; k++)
        if (A.wake[k] >= 0) close(A.wake[k]);
    A.wake[0] = A.wake[1] = -1;
}

/* the readable ports of the other clients (the system's announce and timer ports aside), named
 * "client: port" (their ids from it: ids_from_names) */
static int os_enumerate(osdev* out, int max) {
    if (!A.seq) return 0;
    snd_seq_client_info_t* ci;
    snd_seq_port_info_t* pi;
    snd_seq_client_info_alloca(&ci);
    snd_seq_port_info_alloca(&pi);
    snd_seq_client_info_set_client(ci, -1);
    int k = 0;
    while (k < max && snd_seq_query_next_client(A.seq, ci) >= 0) {
        const int c = snd_seq_client_info_get_client(ci);
        if (c == SND_SEQ_CLIENT_SYSTEM || c == A.me) continue;
        snd_seq_port_info_set_client(pi, c);
        snd_seq_port_info_set_port(pi, -1);
        while (k < max && snd_seq_query_next_port(A.seq, pi) >= 0) {
            const unsigned caps = snd_seq_port_info_get_capability(pi);
            if ((caps & (SND_SEQ_PORT_CAP_READ | SND_SEQ_PORT_CAP_SUBS_READ)) != (SND_SEQ_PORT_CAP_READ | SND_SEQ_PORT_CAP_SUBS_READ)) continue;
            if (caps & SND_SEQ_PORT_CAP_NO_EXPORT) continue;
            char name[256];
            snprintf(name, sizeof(name), "%s: %s", snd_seq_client_info_get_name(ci), snd_seq_port_info_get_name(pi));
            ioq_p_copy(out[k].name, name, sizeof(out[k].name));
            out[k].id[0] = 0;
            out[k].protocol = 1;
            out[k].link[0] = 0;
            out[k].client = c;
            out[k].port = snd_seq_port_info_get_port(pi);
            snprintf(out[k].key, sizeof(out[k].key), "%d:%d", c, out[k].port);
            k++;
        }
    }
    return k;
}

static void os_take(mdev* d, const osdev* o) {
    d->protocol = o->protocol;
    d->client = o->client;
    d->port = o->port;
    ioq_p_copy(d->link, o->link, sizeof(d->link));
}

static int32_t os_open(mdev* d, int slot) {
    (void)slot;
    if (!A.seq) return IOQ_ERR_NOT_FOUND;
    const int r = snd_seq_connect_from(A.seq, A.port, d->client, d->port);
    d->os_error = r < 0 ? r : 0;
    return r < 0 ? IOQ_ERR_MIDI_OPEN : IOQ_OK;
}

static void os_close(mdev* d) {
    if (A.seq) snd_seq_disconnect_from(A.seq, A.port, d->client, d->port);
}

/* ======================================================================== no system MIDI */
#else

static int os_enumerate(osdev* out, int max) {
    (void)out;
    (void)max;
    return 0;
}
static void os_take(mdev* d, const osdev* o) {
    d->protocol = o->protocol;
    ioq_p_copy(d->link, o->link, sizeof(d->link));
}
static int32_t os_open(mdev* d, int slot) {
    (void)d;
    (void)slot;
    return IOQ_ERR_NOT_FOUND;
}
static void os_close(mdev* d) { (void)d; }
static int32_t os_init(void) { return IOQ_OK; }
static void os_shutdown(void) {}

#endif

/* ======================================================================== the system, or the tests' */

#ifdef IOQ_TESTING
/* ioq_test_midi_system: the fake system's inputs (on: listed instead of the system's) */
static struct {
    int on, n;
    osdev os[IOQ_MIDI_MAX];
} T;
#endif

/* the system's inputs are there to list and open: ioq_midi_init ran (or the tests' fake system is on) */
static int system_on(void) {
#ifdef IOQ_TESTING
    if (T.on) return 1;
#endif
    return M.inited;
}

static int sys_enumerate(osdev* out, int max) {
    int n;
#ifdef IOQ_TESTING
    if (T.on) {
        n = T.n < max ? T.n : max;
        memcpy(out, T.os, sizeof(osdev) * (size_t)n);
        ids_from_names(out, n);
        return n;
    }
    for (int i = 0; i < max; i++) out[i].fake = 0;
#endif
    n = M.inited ? os_enumerate(out, max) : 0;
    ids_from_names(out, n);
    return n;
}

/* a slot bound to a port of the enumeration (its system handles, its key) */
static void sys_take(mdev* d, const osdev* o) {
    os_take(d, o);
    ioq_p_copy(d->key, o->key, sizeof(d->key));
#ifdef IOQ_TESTING
    d->fake = o->fake;
#endif
}

static int32_t sys_open(mdev* d, int slot) {
#ifdef IOQ_TESTING
    if (d->fake) {
        d->os_error = 0;
        return IOQ_OK;
    }
#endif
    return os_open(d, slot);
}

static void sys_close(mdev* d) {
#ifdef IOQ_TESTING
    if (d->fake) return;
#endif
    os_close(d);
}

/* ======================================================================== the table (table lock) */

static int find(const char* id) {
    for (int i = 0; i < IOQ_MIDI_MAX; i++)
        if (M.dev[i].used && strcmp(M.dev[i].id, id) == 0) return i;
    return -1;
}

/* a slot made new for an id: nothing of what it held before (its session goes on counting, so a
 * late callback of an earlier open never matches) */
static void reset_slot(int slot, const char* id) {
    mdev* d = &M.dev[slot];
    ioq_p_lock(&g_deliver);
    /* A monitor event carries only a slot. Remove events for its old
       owner before the slot can name another device, preserving FIFO. */
    uint32_t tail = M.rr;
    for (uint32_t i = M.rr; i != M.rw; ++i) {
        const ioq_midi_event event = M.ring[i % IOQ_MIDI_RING];
        if (event.device == slot) M.lost++;
        else M.ring[tail++ % IOQ_MIDI_RING] = event;
    }
    M.rw = tail;
    const uint32_t session = d->session;
    memset(d, 0, sizeof(*d));
    d->session = session;
    ioq_p_unlock(&g_deliver);
    d->used = 1;
    ioq_p_copy(d->id, id, sizeof(d->id));
}

/* a slot for a new id: a free one, else the one longest unseen that is not listed nor open */
static int alloc_slot(const char* id) {
    int best = -1;
    for (int i = 0; i < IOQ_MIDI_MAX; i++) {
        mdev* d = &M.dev[i];
        if (!d->used) {
            best = i;
            break;
        }
        if (!d->present && !d->listed && !d->open && !d->is_virtual && (best < 0 || d->seen < M.dev[best].seen)) best = i;
    }
    if (best >= 0) reset_slot(best, id);
    return best;
}

static void close_dev(mdev* d) {
    if (!d->open) return;
    set_live(d, 0); /* nothing reaches the sink from here on */
    if (!d->is_virtual) sys_close(d);
    d->open = 0;
}

static void forget(int slot) {
    mdev* d = &M.dev[slot];
    close_dev(d);
    set_live(d, 0);
    d->used = 0;
    d->listed = 0;
    d->present = 0;
    d->gone = 0;
}

/* the system's inputs now; returns 1 when the list changed */
static int refresh_locked(void) {
    int old[IOQ_MIDI_MAX], nold = M.norder;
    memcpy(old, M.order, sizeof(old));
    int changed = 0;
    const int n = system_on() ? sys_enumerate(M.os, IOQ_MIDI_MAX) : 0;
    M.refreshes++;
    int was[IOQ_MIDI_MAX];
    for (int i = 0; i < IOQ_MIDI_MAX; i++) {
        was[i] = M.dev[i].present;
        if (M.dev[i].used && !M.dev[i].is_virtual) M.dev[i].present = 0;
    }
    /* An open input stays with its port (by its key), whatever id the enumeration gives the port
       now: when one of two same-named ports goes, the other is enumerated under the first's id.
       The ids that frees go, in order, to the ports whose own id an input kept that way holds. */
    int slot_of[IOQ_MIDI_MAX], kept[IOQ_MIDI_MAX], spare[IOQ_MIDI_MAX], nspare = 0;
    for (int i = 0; i < IOQ_MIDI_MAX; i++) kept[i] = 0;
    for (int j = 0; j < n; j++) {
        slot_of[j] = -1;
        if (!M.os[j].key[0]) continue;
        for (int i = 0; i < IOQ_MIDI_MAX && slot_of[j] < 0; i++) {
            const mdev* d = &M.dev[i];
            if (d->used && d->open && !d->is_virtual && !kept[i] && strcmp(d->key, M.os[j].key) == 0) {
                slot_of[j] = i;
                kept[i] = 1;
            }
        }
    }
    /* Only ids not retained by ANY open port are free to reassign. */
    for (int j = 0; j < n; j++) {
        if (slot_of[j] < 0) continue;
        const int s = find(M.os[j].id);
        if (s < 0 || (!kept[s] && !M.dev[s].is_virtual)) spare[nspare++] = j;
    }
    int order[IOQ_MIDI_MAX], k = 0, next_spare = 0;
    for (int j = 0; j < n; j++) {
        int s = slot_of[j];
        if (s < 0) {
            s = find(M.os[j].id);
            if (s >= 0 && M.dev[s].is_virtual) {
                slot_of[j] = -2; /* the virtual device keeps this id */
                continue;
            }
            if (s >= 0 && kept[s]) {
                /* its id is an open input's, kept with its own port: this port takes a freed id */
                if (next_spare >= nspare) {
                    slot_of[j] = -2;
                    continue;
                }
                ioq_p_copy(M.os[j].id, M.os[spare[next_spare++]].id, sizeof(M.os[j].id));
                s = find(M.os[j].id);
            }
        }
        slot_of[j] = s;
        if (s >= 0) M.dev[s].present = 1;
    }
    /* Reclaim disappeared, closed slots even at capacity. Reserve the
       retained slots above and every newly allocated slot as we go. */
    for (int i = 0; i < IOQ_MIDI_MAX; i++) {
        mdev* d = &M.dev[i];
        if (!d->present && !d->open && !d->gone && !d->is_virtual) d->listed = 0;
    }
    for (int j = 0; j < n; j++) {
        int s = slot_of[j];
        if (s == -2) continue;
        if (s < 0) s = alloc_slot(M.os[j].id);
        if (s < 0) continue;
        mdev* d = &M.dev[s];
        if (d->open && d->key[0] && M.os[j].key[0] && strcmp(d->key, M.os[j].key) != 0) {
            close_dev(d); /* its port went; another took its id */
            d->error = IOQ_ERR_MIDI_GONE;
            d->gone = 1;
        }
        if (strcmp(d->name, M.os[j].name) != 0) {
            ioq_p_copy(d->name, M.os[j].name, sizeof(d->name));
            changed = 1;
        }
        d->present = 1;
        d->seen = M.refreshes;
        if (!d->open) sys_take(d, &M.os[j]);
        if (strcmp(d->link, M.os[j].link) != 0) {
            ioq_p_copy(d->link, M.os[j].link, sizeof(d->link));
            changed = 1;
        }
        order[k++] = s;
    }
    for (int i = 0; i < IOQ_MIDI_MAX; i++) {
        mdev* d = &M.dev[i];
        if (!d->used || d->is_virtual) continue;
        if (!d->present && d->open) {
            close_dev(d); /* unplugged while open */
            d->error = IOQ_ERR_MIDI_GONE;
            d->gone = 1;
        }
        if (d->present != was[i]) changed = 1;
    }
    for (int i = 0; i < IOQ_MIDI_MAX; i++)
        if (M.dev[i].used && !M.dev[i].is_virtual && !M.dev[i].present && M.dev[i].gone) order[k++] = i;
    for (int i = 0; i < IOQ_MIDI_MAX; i++)
        if (M.dev[i].used && M.dev[i].is_virtual) order[k++] = i;
    for (int i = 0; i < IOQ_MIDI_MAX; i++) M.dev[i].listed = 0;
    for (int i = 0; i < k; i++) M.dev[order[i]].listed = 1;
    if (k != nold || memcmp(order, old, sizeof(int) * (size_t)k) != 0) changed = 1;
    memcpy(M.order, order, sizeof(order));
    M.norder = k;
    if (changed) M.gen++;
    return changed;
}

/* ======================================================================== API */

IOQ_API int32_t ioq_midi_api_version(void) { return IOQ_MIDI_API_VERSION; }
IOQ_API int32_t ioq_midi_sizeof_device(void) { return (int32_t)sizeof(ioq_midi_device); }
IOQ_API int32_t ioq_midi_sizeof_event(void) { return (int32_t)sizeof(ioq_midi_event); }

/* the app's name, for the system's MIDI client and ports */
static char g_client[64] = "ioquay";

const char* ioq_midi_internal_client(void) { return g_client; }

IOQ_API int32_t ioq_midi_init(const char* client_name) {
    ioq_p_lock(&g_table);
    int32_t r = IOQ_OK;
    if (!M.inited) {
        if (client_name && client_name[0]) ioq_p_copy(g_client, client_name, sizeof(g_client));
        r = os_init();
        if (r == IOQ_OK) {
            M.inited = 1;
            refresh_locked();
        }
    }
    ioq_p_unlock(&g_table);
    return r;
}

IOQ_API void ioq_midi_shutdown(void) {
    ioq_p_lock(&g_table);
    for (int i = 0; i < IOQ_MIDI_MAX; i++)
        if (M.dev[i].used) forget(i);
    M.norder = 0;
    M.gen++;
    ioq_p_lock(&g_deliver);
    M.midi1 = NULL;
    M.ump = NULL;
    M.user = NULL;
    M.rr = M.rw;
    M.lost = 0;
    ioq_p_unlock(&g_deliver);
    if (M.inited) os_shutdown();
    M.inited = 0;
    ioq_p_unlock(&g_table);
}

IOQ_API uint32_t ioq_midi_refresh(void) {
    ioq_p_lock(&g_table);
    if (system_on()) refresh_locked();
    const uint32_t g = M.gen;
    ioq_p_unlock(&g_table);
    return g;
}

IOQ_API int32_t ioq_midi_count(void) {
    ioq_p_lock(&g_table);
    const int32_t n = M.norder;
    ioq_p_unlock(&g_table);
    return n;
}

IOQ_API int32_t ioq_midi_get(int32_t i, ioq_midi_device* out) {
    if (!out) return IOQ_ERR_BAD_ARG;
    ioq_p_lock(&g_table);
    if (i < 0 || i >= M.norder) {
        ioq_p_unlock(&g_table);
        return IOQ_ERR_BAD_ARG;
    }
    const int s = M.order[i];
    const mdev* d = &M.dev[s];
    memset(out, 0, sizeof(*out));
    ioq_p_copy(out->name, d->name[0] ? d->name : d->id, sizeof(out->name));
    ioq_p_copy(out->id, d->id, sizeof(out->id));
    out->open = d->open;
    out->error = d->error;
    out->slot = s;
    out->present = d->present;
    out->is_virtual = d->is_virtual;
    out->os_error = d->os_error;
    out->protocol = d->protocol ? d->protocol : 1;
    ioq_p_copy(out->link, d->link, sizeof(out->link));
    ioq_p_lock(&g_deliver);
    out->messages = d->messages;
    out->last_us = d->last_us;
    ioq_p_unlock(&g_deliver);
    ioq_p_unlock(&g_table);
    return IOQ_OK;
}

IOQ_API int32_t ioq_midi_open(const char* id) {
    if (!id) return IOQ_ERR_BAD_ARG;
    ioq_p_lock(&g_table);
    int s = find(id);
    if (s >= 0 && M.dev[s].is_virtual) {
        ioq_p_unlock(&g_table);
        return IOQ_OK;
    }
    if (!system_on()) {
        ioq_p_unlock(&g_table);
        return IOQ_ERR_NOT_INITIALISED;
    }
    refresh_locked();
    s = find(id);
    if (s < 0 || !M.dev[s].present) {
        ioq_p_unlock(&g_table);
        return IOQ_ERR_NOT_FOUND;
    }
    mdev* d = &M.dev[s];
    if (d->open) {
        ioq_p_unlock(&g_table);
        return IOQ_OK;
    }
    set_live(d, 1); /* before the system starts it: the first message is not lost */
    const int32_t r = sys_open(d, s);
    if (r == IOQ_OK) {
        d->open = 1;
        d->error = IOQ_OK;
        d->gone = 0;
    } else {
        set_live(d, 0);
        d->error = r;
    }
    ioq_p_unlock(&g_table);
    return r;
}

IOQ_API int32_t ioq_midi_close(const char* id) {
    if (!id) return IOQ_ERR_BAD_ARG;
    ioq_p_lock(&g_table);
    const int s = find(id);
    if (s < 0 || !M.dev[s].listed) {
        ioq_p_unlock(&g_table);
        return IOQ_ERR_NOT_FOUND;
    }
    mdev* d = &M.dev[s];
    if (d->is_virtual || !d->present) {
        forget(s);
        refresh_locked();
    } else {
        close_dev(d);
        d->error = IOQ_OK;
        d->os_error = 0;
        d->gone = 0;
    }
    ioq_p_unlock(&g_table);
    return IOQ_OK;
}

IOQ_API void ioq_midi_close_all(void) {
    ioq_p_lock(&g_table);
    for (int i = 0; i < IOQ_MIDI_MAX; i++) {
        mdev* d = &M.dev[i];
        if (!d->used) continue;
        if (d->is_virtual || (!d->present && d->gone)) forget(i);
        else {
            close_dev(d);
            d->error = IOQ_OK;
            d->os_error = 0;
            d->gone = 0;
        }
    }
    refresh_locked();
    ioq_p_unlock(&g_table);
}

IOQ_API void ioq_midi_set_sinks(ioq_midi1_fn midi1, ioq_ump_fn ump, void* user) {
    ioq_p_lock(&g_deliver); /* every sink call holds it: none is running once we have it */
    M.midi1 = midi1;
    M.ump = ump;
    M.user = midi1 || ump ? user : NULL;
    ioq_p_unlock(&g_deliver);
}

IOQ_API int32_t ioq_midi_current(int32_t* slot, int64_t* t_us) {
    if (!t_delivering) return 0;
    if (slot) *slot = t_slot;
    if (t_us) *t_us = t_time;
    return 1;
}

/* the slot of a virtual device for an injection (made when the id is no system input; a system
 * input's slot that is no longer listed is made new for it) */
static int inject_slot(const char* id, int protocol) {
    int s = find(id);
    if (s < 0 || (!M.dev[s].is_virtual && !M.dev[s].present && !M.dev[s].open && !M.dev[s].listed)) {
        if (s < 0) s = alloc_slot(id);
        else reset_slot(s, id);
        if (s < 0) return -1;
        mdev* d = &M.dev[s];
        d->is_virtual = 1;
        d->present = 1;
        d->open = 1;
        d->protocol = protocol;
        ioq_p_copy(d->name, id, sizeof(d->name));
        set_live(d, 1);
        refresh_locked(); /* lists it: the generation goes up */
    }
    return s;
}

/* n words that end on a whole packet */
static int whole_packets(const uint32_t* words, int n) {
    int i = 0;
    while (i < n) i += ioq_ump_words(words[i]);
    return i == n;
}

IOQ_API int32_t ioq_midi_inject_ump(const char* id, const uint32_t* words, int32_t n) {
    if (!id || !id[0] || strlen(id) >= sizeof(M.dev[0].id) || (n > 0 && !words) || n < 0 || !whole_packets(words, n)) return IOQ_ERR_BAD_ARG;
    ioq_p_lock(&g_table);
    const int s = inject_slot(id, 2);
    if (s < 0) {
        ioq_p_unlock(&g_table);
        return IOQ_ERR_MIDI_FULL;
    }
    const int live = M.dev[s].open;
    const uint32_t session = M.dev[s].session;
    ioq_p_unlock(&g_table);
    if (!live) return 0;
    return ioq_midi_deliver_ump(s, session, words, n, now_us());
}

IOQ_API int32_t ioq_midi2_status(char* out, int32_t max) {
    if (!out || max <= 0) return IOQ_ERR_BAD_ARG;
#if defined(_WIN32)
    if (ioq_midi_internal_inited()) ioq_wms_status(out, max);
    else ioq_p_copy(out, "not started", (size_t)max);
#else
    out[0] = 0;
#endif
    return IOQ_OK;
}

IOQ_API int32_t ioq_midi_inject(const char* id, const uint8_t* bytes, int32_t n) {
    if (!id || !id[0] || strlen(id) >= sizeof(M.dev[0].id) || (n > 0 && !bytes) || n < 0) return IOQ_ERR_BAD_ARG;
    ioq_p_lock(&g_table);
    const int s = inject_slot(id, 1);
    if (s < 0) {
        ioq_p_unlock(&g_table);
        return IOQ_ERR_MIDI_FULL;
    }
    const int live = M.dev[s].open;
    const uint32_t session = M.dev[s].session;
    ioq_p_unlock(&g_table);
    if (!live) return 0;
    return deliver(s, session, bytes, n, now_us());
}

IOQ_API int32_t ioq_midi_events(ioq_midi_event* out, int32_t max) {
    if (!out || max <= 0) return 0;
    int32_t k = 0;
    ioq_p_lock(&g_deliver);
    while (k < max && M.rr != M.rw) out[k++] = M.ring[M.rr++ % IOQ_MIDI_RING];
    ioq_p_unlock(&g_deliver);
    return k;
}

IOQ_API uint32_t ioq_midi_events_lost(void) {
    ioq_p_lock(&g_deliver);
    const uint32_t n = M.lost;
    ioq_p_unlock(&g_deliver);
    return n;
}

IOQ_API uint32_t ioq_midi_sink_lost(void) {
    ioq_p_lock(&g_deliver);
    const uint32_t n = M.sink_lost;
    ioq_p_unlock(&g_deliver);
    return n;
}

/* ======================================================================== the test build */
#ifdef IOQ_TESTING

/* ---- the test sinks */

static ioq_lock g_test = IOQ_LOCK_INIT;
#define IOQ_TEST_SINK 65536
static uint8_t g_tbuf[IOQ_TEST_SINK];
static int g_tlen;

/* all or none, as sv_midi_write: 0 when the packets do not fit */
IOQ_API int32_t ioq_test_midi_sink(void* user, const uint8_t* packets, int32_t n) {
    (void)user;
    ioq_p_lock(&g_test);
    const int fits = n > 0 && n <= IOQ_TEST_SINK - g_tlen;
    if (fits) {
        memcpy(g_tbuf + g_tlen, packets, (size_t)n);
        g_tlen += n;
    }
    ioq_p_unlock(&g_test);
    return fits ? n : 0;
}

IOQ_API int32_t ioq_test_midi_sink_read(uint8_t* out, int32_t max) {
    if (!out || max <= 0) return 0;
    ioq_p_lock(&g_test);
    int c = g_tlen < max ? g_tlen : max;
    memcpy(out, g_tbuf, (size_t)c);
    memmove(g_tbuf, g_tbuf + c, (size_t)(g_tlen - c));
    g_tlen -= c;
    ioq_p_unlock(&g_test);
    return c;
}

/* ---- the UMP test sink, and a MIDI 2.0 source to send into */

static uint32_t g_tubuf[IOQ_TEST_SINK / 4];
static int g_tulen;

IOQ_API int32_t ioq_test_ump_sink(void* user, const uint32_t* words, int32_t n) {
    (void)user;
    ioq_p_lock(&g_test);
    int c = n;
    if (c > (int)(IOQ_TEST_SINK / 4) - g_tulen) c = (int)(IOQ_TEST_SINK / 4) - g_tulen;
    if (c > 0) {
        memcpy(g_tubuf + g_tulen, words, (size_t)c * 4);
        g_tulen += c;
    }
    ioq_p_unlock(&g_test);
    return n;
}

IOQ_API int32_t ioq_test_ump_sink_read(uint32_t* out, int32_t max) {
    if (!out || max <= 0) return 0;
    ioq_p_lock(&g_test);
    int c = g_tulen < max ? g_tulen : max;
    memcpy(out, g_tubuf, (size_t)c * 4);
    memmove(g_tubuf, g_tubuf + c, (size_t)(g_tulen - c) * 4);
    g_tulen -= c;
    ioq_p_unlock(&g_test);
    return c;
}

IOQ_API void ioq_test_midi_system(const ioq_test_midi_port* ports, int32_t n) {
    ioq_p_lock(&g_table);
    T.on = n >= 0;
    T.n = 0;
    for (int i = 0; i < n && i < IOQ_MIDI_MAX && ports; i++) {
        osdev* o = &T.os[T.n++];
        memset(o, 0, sizeof(*o));
        ioq_p_copy(o->id, ports[i].id, sizeof(o->id));
        ioq_p_copy(o->name, ports[i].name, sizeof(o->name));
        ioq_p_copy(o->key, ports[i].key, sizeof(o->key));
        o->protocol = 1;
        o->fake = 1;
    }
    ioq_p_unlock(&g_table);
}

IOQ_API int32_t ioq_test_ump_source(char* id_out, int32_t max) {
    if (!id_out || max <= 0) return IOQ_ERR_BAD_ARG;
    if (!ioq_midi_internal_inited()) return IOQ_ERR_NOT_INITIALISED;
#if defined(_WIN32)
    ioq_wms_diagnostic(1);
    return ioq_wms_test_source(id_out, max);
#elif defined(__APPLE__)
    if (!M.test_src) {
        OSStatus s = MIDISourceCreateWithProtocol(M.client, M.cf_test, kMIDIProtocol_2_0, &M.test_src);
        if (s != noErr) return IOQ_ERR_MIDI_SYSTEM;
    }
    SInt32 uid = 0;
    if (MIDIObjectGetIntegerProperty(M.test_src, kMIDIPropertyUniqueID, &uid) != noErr) return IOQ_ERR_MIDI_SYSTEM;
    snprintf(id_out, (size_t)max, "%d", (int)uid);
    return IOQ_OK;
#else
    return IOQ_ERR_NOT_FOUND;
#endif
}

IOQ_API int32_t ioq_test_ump_send(const uint32_t* words, int32_t n) {
    if (!words || n <= 0) return IOQ_ERR_BAD_ARG;
#if defined(_WIN32)
    return ioq_wms_test_send(words, n);
#elif defined(__APPLE__)
    if (!M.test_src) return IOQ_ERR_NOT_FOUND;
    uint8_t mem[2048];
    MIDIEventList* el = (MIDIEventList*)mem;
    MIDIEventPacket* p = MIDIEventListInit(el, kMIDIProtocol_2_0);
    for (int i = 0; i < n && p;) {
        const int w = ioq_ump_words(words[i]);
        if (i + w > n) break;
        p = MIDIEventListAdd(el, sizeof(mem), p, 0, (ByteCount)w, words + i);
        i += w;
    }
    return MIDIReceivedEventList(M.test_src, el) == noErr ? IOQ_OK : IOQ_ERR_MIDI_OPEN;
#else
    return IOQ_ERR_NOT_FOUND;
#endif
}

#if defined(__APPLE__)
int ioq_midi_test_stamps(const char* id, int ump) {
    ioq_p_lock(&g_table);
    const int s = inject_slot(id, ump ? 2 : 1);
    const uint32_t session = s >= 0 ? M.dev[s].session : 0;
    ioq_p_unlock(&g_table);
    if (s < 0) return IOQ_ERR_MIDI_FULL;
    mach_timebase_info_data_t tb;
    mach_timebase_info(&tb);
    const MIDITimeStamp t0 = mach_absolute_time(), t1 = t0 + (MIDITimeStamp)(10000000ull * tb.denom / tb.numer); /* 10 ms later */
    uint8_t mem[512];
    if (ump) {
        static const uint32_t on[2] = {0x40903C00, 0x80000000}, off[2] = {0x40803C00, 0x00000000};
        MIDIEventList* el = (MIDIEventList*)mem;
        MIDIEventPacket* p = MIDIEventListInit(el, kMIDIProtocol_2_0);
        p = MIDIEventListAdd(el, sizeof(mem), p, t0, 2, on);
        if (p) p = MIDIEventListAdd(el, sizeof(mem), p, t1, 2, off);
        if (!p) return IOQ_ERR_BAD_ARG;
        mac_read_ump(el, refcon(s, session));
    } else {
        static const Byte on[3] = {0x90, 0x3C, 0x64}, off[3] = {0x80, 0x3C, 0x00};
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
        MIDIPacketList* pl = (MIDIPacketList*)mem;
        MIDIPacket* p = MIDIPacketListInit(pl);
        p = MIDIPacketListAdd(pl, sizeof(mem), p, t0, 3, on);
        if (p) p = MIDIPacketListAdd(pl, sizeof(mem), p, t1, 3, off);
#pragma clang diagnostic pop
        if (!p) return IOQ_ERR_BAD_ARG;
        mac_read(pl, NULL, refcon(s, session));
    }
    return IOQ_OK;
}
#endif
#endif

int ioq_midi_internal_inited(void) {
    ioq_p_lock(&g_table);
    const int r = M.inited;
    ioq_p_unlock(&g_table);
    return r;
}

int ioq_midi_internal_has_sink(void) {
    ioq_p_lock(&g_deliver);
    const int r = M.midi1 != NULL || M.ump != NULL;
    ioq_p_unlock(&g_deliver);
    return r;
}
