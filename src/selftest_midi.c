/* SPDX-FileCopyrightText: 2026 Sorbet AI
 * SPDX-License-Identifier: Apache-2.0
 *
 * The MIDI self-test: the parser, ioq_midi_inject through the sinks and the monitor, a sink swap
 * while another thread injects, and listing the system's inputs (enumeration only: nothing is
 * opened). Runs without a MIDI device. */
#include "ioquay_util.h"
#include "midi_internal.h"
#include "platform.h"
#include "ioquay_test.h"

#include <stdio.h>
#include <string.h>

static void (*say)(const char* fmt, ...);
static void (*check)(int ok, const char* what);

static void hex(const uint8_t* b, int n, char* out, int size) {
    int k = 0;
    out[0] = 0;
    for (int i = 0; i < n && k < size - 4; i++) k += snprintf(out + k, (size_t)(size - k), "%s%02X", i ? " " : "", b[i]);
}

/* bytes in, the expected packets out (a parser fresh for each case unless keep) */
static void parse_case(const char* what, const uint8_t* in, int n, const uint8_t* want, int nwant) {
    ioq_midi_parser p;
    ioq_midi_parser_reset(&p);
    uint8_t out[64 * 4];
    int used = 0;
    const int k = ioq_midi_parse(&p, in, n, out, 64, &used);
    char got[400], exp[400], line[1000];
    hex(out, 4 * k, got, sizeof(got));
    hex(want, nwant, exp, sizeof(exp));
    snprintf(line, sizeof(line), "midi parser: %s -> [%s]%s", what, got, (4 * k == nwant && memcmp(out, want, (size_t)nwant) == 0) ? "" : " (expected another)");
    check(4 * k == nwant && memcmp(out, want, (size_t)nwant) == 0 && used == n, line);
    if (!(4 * k == nwant && memcmp(out, want, (size_t)nwant) == 0)) say("      expected [%s]\n", exp);
}

#define CASE(what, IN, WANT)                                                   \
    do {                                                                       \
        static const uint8_t in_[] = IN;                                       \
        static const uint8_t want_[] = WANT;                                   \
        parse_case(what, in_, (int)sizeof(in_), want_, (int)sizeof(want_) - 1); \
    } while (0)
/* WANT ends with a dummy byte so that an empty expectation is still an array */
#define B(...) {__VA_ARGS__}

static void test_parser(void) {
    CASE("note on, running status", B(0x90, 0x3C, 0x64, 0x3E, 0x50), B(0x09, 0x90, 0x3C, 0x64, 0x09, 0x90, 0x3E, 0x50, 0));
    CASE("clock inside a message", B(0x90, 0x3C, 0xF8, 0x64, 0xFE), B(0x09, 0x90, 0x3C, 0x64, 0));
    CASE("real time only (F8 FE FA FC FF)", B(0xF8, 0xFE, 0xFA, 0xFC, 0xFF), B(0));
    CASE("sysex skipped", B(0xF0, 0x7E, 0x7F, 0x09, 0x01, 0xF7, 0xB0, 0x07, 0x7F), B(0x0B, 0xB0, 0x07, 0x7F, 0));
    CASE("sysex cancels running status", B(0x90, 0x3C, 0x64, 0xF0, 0x01, 0x02, 0xF7, 0x3E, 0x50), B(0x09, 0x90, 0x3C, 0x64, 0));
    CASE("sysex ended by a status", B(0xF0, 0x01, 0x02, 0x80, 0x3C, 0x00), B(0x08, 0x80, 0x3C, 0x00, 0));
    CASE("note on velocity 0 kept", B(0x91, 0x3C, 0x00), B(0x09, 0x91, 0x3C, 0x00, 0));
    CASE("2-byte: program change, channel pressure (CIN C, D)", B(0xC5, 0x10, 0xD3, 0x40, 0x41), B(0x0C, 0xC5, 0x10, 0x00, 0x0D, 0xD3, 0x40, 0x00, 0x0D, 0xD3, 0x41, 0x00, 0));
    CASE("3-byte: off, poly pressure, control, bend (CIN 8, A, B, E)", B(0x80, 0x3C, 0x00, 0xA2, 0x3C, 0x20, 0xBF, 0x4A, 0x40, 0xEF, 0x00, 0x40),
         B(0x08, 0x80, 0x3C, 0x00, 0x0A, 0xA2, 0x3C, 0x20, 0x0B, 0xBF, 0x4A, 0x40, 0x0E, 0xEF, 0x00, 0x40, 0));
    CASE("system common swallows its data (F2 F1 F3 F6)", B(0xF2, 0x10, 0x20, 0xF1, 0x05, 0xF3, 0x01, 0xF6, 0x3C), B(0));
    CASE("data without a status dropped", B(0x3C, 0x64, 0xE0, 0x00, 0x40), B(0x0E, 0xE0, 0x00, 0x40, 0));
    CASE("a status cuts a message short", B(0x90, 0x3C, 0xB0, 0x40, 0x7F), B(0x0B, 0xB0, 0x40, 0x7F, 0));

    /* a message split over three deliveries, and a full output buffer (the rest on the next call) */
    ioq_midi_parser p;
    ioq_midi_parser_reset(&p);
    uint8_t out[8 * 4];
    static const uint8_t a[] = {0x9F}, b[] = {0x40}, c[] = {0x7F, 0x41};
    int k = ioq_midi_parse(&p, a, 1, out, 8, NULL);
    k += ioq_midi_parse(&p, b, 1, out, 8, NULL);
    const int k3 = ioq_midi_parse(&p, c, 2, out, 8, NULL);
    check(k == 0 && k3 == 1 && out[0] == 0x09 && out[1] == 0x9F && out[2] == 0x40 && out[3] == 0x7F && p.have == 1, "midi parser: a message split over three reads");
    uint8_t many[3 * 10], one[4 * 4];
    for (int i = 0; i < 10; i++) {
        many[3 * i] = 0xB0;
        many[3 * i + 1] = (uint8_t)i;
        many[3 * i + 2] = 0x11;
    }
    ioq_midi_parser_reset(&p);
    int used = 0, got = 0, ok = 1;
    const uint8_t* q = many;
    int left = (int)sizeof(many);
    while (left > 0) {
        const int n = ioq_midi_parse(&p, q, left, one, 4, &used);
        for (int j = 0; j < n; j++) ok = ok && one[4 * j] == 0x0B && one[4 * j + 2] == (uint8_t)(got + j);
        got += n;
        q += used;
        left -= used;
        if (n == 0) break;
    }
    check(ok && got == 10, "midi parser: an output of 4 packets takes 10 messages in 3 calls, none lost");
}

/* ---------------------------------------------------------------- inject, sink, monitor */

static int sink_take(uint8_t* out, int max) { return ioq_test_midi_sink_read(out, max); }

static void test_inject(void) {
    uint8_t junk[4096];
    while (sink_take(junk, sizeof(junk)) > 0) {}
    ioq_midi_event ev[64];
    while (ioq_midi_events(ev, 64) > 0) {}
    const uint32_t lost0 = ioq_midi_events_lost();

    ioq_midi_set_sinks(ioq_test_midi_sink, NULL, NULL);
    static const uint8_t in[] = {0x90, 0x3C, 0x64, 0xF8, 0x3E, 0x00, 0xF0, 0x01, 0x02, 0xF7, 0xD0, 0x22, 0xE1, 0x00, 0x48, 0xFE};
    static const uint8_t want[] = {0x09, 0x90, 0x3C, 0x64, 0x09, 0x90, 0x3E, 0x00, 0x0D, 0xD0, 0x22, 0x00, 0x0E, 0xE1, 0x00, 0x48};
    const int64_t t0 = ioq_clock_us();
    const int32_t r = ioq_midi_inject("selftest-a", in, (int32_t)sizeof(in));
    const int64_t t1 = ioq_clock_us();
    uint8_t got[256];
    const int n = sink_take(got, sizeof(got));
    char g[400], line[600];
    hex(got, n, g, sizeof(g));
    snprintf(line, sizeof(line), "midi inject: the sink gets exactly [%s]", g);
    check(r == 4 && n == (int)sizeof(want) && memcmp(got, want, sizeof(want)) == 0, line);

    /* the device it made: listed, virtual, open, counted */
    int found = -1;
    ioq_midi_device d;
    for (int i = 0; i < ioq_midi_count(); i++)
        if (ioq_midi_get(i, &d) == IOQ_OK && strcmp(d.id, "selftest-a") == 0) {
            found = i;
            break;
        }
    check(found >= 0 && d.is_virtual && d.open && d.present && d.messages == 4 && d.last_us >= t0 && d.last_us <= t1 && ioq_midi_sizeof_device() == 808 &&
              ioq_midi_sizeof_event() == 16,
          "midi inject: a virtual device of that id, open, 4 messages, its time on ioq_clock_us; struct sizes 808 and 16");

    /* the monitor: the same 4 messages, oldest first, with the device's slot */
    const int ne = ioq_midi_events(ev, 64);
    int ok = ne == 4;
    for (int i = 0; ok && i < 4; i++) {
        const uint8_t* w = want + 4 * i;
        ok = ev[i].device == d.slot && ev[i].len == (w[0] == 0x0D ? 2 : 3) && ev[i].bytes[0] == w[1] && ev[i].bytes[1] == w[2] && ev[i].bytes[2] == w[3] &&
             ev[i].t_us >= t0 && ev[i].t_us <= t1;
    }
    check(ok && ioq_midi_events(ev, 64) == 0, "midi monitor: 4 events, oldest first, slot, length and bytes as sent; read once");

    /* a second device keeps its own running status */
    static const uint8_t a1[] = {0x92, 0x40}, b1[] = {0x93, 0x41, 0x10}, a2[] = {0x7F};
    ioq_midi_inject("selftest-a", a1, 2);
    ioq_midi_inject("selftest-b", b1, 3);
    ioq_midi_inject("selftest-a", a2, 1);
    const int n2 = sink_take(got, sizeof(got));
    check(n2 == 8 && got[1] == 0x93 && got[2] == 0x41 && got[5] == 0x92 && got[6] == 0x40 && got[7] == 0x7F, "midi inject: two devices, a message of one split around the other's");
    while (ioq_midi_events(ev, 64) > 0) {}

    /* no sink: still counted and monitored */
    ioq_midi_set_sinks(NULL, NULL, NULL);
    static const uint8_t c1[] = {0xB0, 0x01, 0x02};
    ioq_midi_inject("selftest-a", c1, 3);
    check(sink_take(got, sizeof(got)) == 0 && ioq_midi_events(ev, 64) == 1, "midi: without a sink, monitored but not delivered");

    /* the ring when nobody reads it: drops the newest, counts them */
    uint8_t burst[3 * 256];
    for (int i = 0; i < 256; i++) {
        burst[3 * i] = 0xA0;
        burst[3 * i + 1] = (uint8_t)(i & 0x7F);
        burst[3 * i + 2] = 0x10;
    }
    int sent = 0;
    while (sent < IOQ_MIDI_RING + 100) {
        ioq_midi_inject("selftest-a", burst, (int32_t)sizeof(burst));
        sent += 256;
    }
    int total = 0, k;
    static ioq_midi_event big[IOQ_MIDI_RING];
    k = ioq_midi_events(big, IOQ_MIDI_RING);
    total += k;
    while ((k = ioq_midi_events(ev, 64)) > 0) total += k;
    const uint32_t lost = ioq_midi_events_lost() - lost0;
    snprintf(line, sizeof(line), "midi monitor: %d sent with nobody reading: %d kept (the oldest), %u dropped", sent, total, lost);
    check(total == IOQ_MIDI_RING && lost == (uint32_t)(sent - IOQ_MIDI_RING) && big[0].bytes[1] == 0, line);

    /* closing a virtual device forgets it */
    const int c0 = ioq_midi_count();
    const int rc = ioq_midi_close("selftest-a") + ioq_midi_close("selftest-b");
    int still = 0;
    for (int i = 0; i < ioq_midi_count(); i++)
        if (ioq_midi_get(i, &d) == IOQ_OK && strncmp(d.id, "selftest-", 9) == 0) still = 1;
    check(rc == IOQ_OK && ioq_midi_count() == c0 - 2 && !still && ioq_midi_close("selftest-a") == IOQ_ERR_NOT_FOUND, "midi: closing a virtual device forgets it");
}

/* ---------------------------------------------------------------- sink swap under load */

static volatile uint32_t g_inside, g_calls, g_stop, g_injects;

static int32_t slow_sink(void* user, const uint8_t* packets, int32_t n) {
    (void)user;
    (void)packets;
    ioq_st(&g_inside, 1);
    const uint64_t t = ioq_clock_us();
    while (ioq_clock_us() - t < 30) {} /* a sink that takes a while: 30 us */
    ioq_inc(&g_calls);
    ioq_st(&g_inside, 0);
    return n;
}

static void injector(void* arg) {
    (void)arg;
    static const uint8_t m[] = {0x90, 0x3C, 0x64};
    while (!ioq_ld(&g_stop)) {
        ioq_midi_inject("selftest-load", m, 3);
        ioq_inc(&g_injects);
    }
}

static void test_swap(void) {
    ioq_st(&g_stop, 0);
    ioq_st(&g_calls, 0);
    ioq_midi_set_sinks(slow_sink, NULL, NULL);
    ioq_thread th = ioq_p_thread_start(injector, NULL);
    if (!th) {
        check(0, "midi sink swap: thread");
        return;
    }
    int bad = 0, rounds = 0;
    uint32_t total = 0;
    for (int r = 0; r < 20; r++) {
        ioq_midi_set_sinks(slow_sink, NULL, NULL);
        ioq_sleep_ms(5);
        ioq_midi_set_sinks(NULL, NULL, NULL);
        const uint32_t inside = ioq_ld(&g_inside), c = ioq_ld(&g_calls);
        ioq_sleep_ms(3);
        if (inside || ioq_ld(&g_calls) != c) bad++;
        total = c;
        rounds++;
    }
    ioq_st(&g_stop, 1);
    ioq_p_thread_join(th);
    char line[300];
    snprintf(line, sizeof(line), "midi sink swap: %d detaches while another thread injects (%u injects, %u sink calls): none ran after a detach returned", rounds,
             ioq_ld(&g_injects), total);
    check(bad == 0 && total > 20, line);
    ioq_midi_close("selftest-load");
}

/* ---------------------------------------------------------------- the system's inputs */

static void test_system(void) {
    const int was = ioq_midi_internal_inited();
    const int32_t r = ioq_midi_init("ioquay self-test");
    if (r != IOQ_OK) {
#if defined(__linux__)
        say("skip  midi: no ALSA sequencer here (%d)", r);
#else
        check(0, "midi: the system's MIDI set up");
#endif
        return;
    }
    const uint32_t g = ioq_midi_refresh();
    const uint32_t g2 = ioq_midi_refresh();
    int n = ioq_midi_count(), opened = 0;
    ioq_midi_device d;
    for (int i = 0; i < n; i++)
        if (ioq_midi_get(i, &d) == IOQ_OK && d.open && !d.is_virtual) opened++;
    char line[300];
    snprintf(line, sizeof(line), "midi: the system's inputs listed (%d), none opened, the generation steady (%u)", n, g2);
    check(g == g2 && (was || opened == 0), line);
    for (int i = 0; i < n; i++)
        if (ioq_midi_get(i, &d) == IOQ_OK) say("      %s  [id %s]%s\n", d.name, d.id, d.open ? "  open" : "");
    check(ioq_midi_open("selftest: no such input") == IOQ_ERR_NOT_FOUND, "midi: opening an unknown id: not found");
    if (!was) ioq_midi_shutdown();
}

/* MIDI 2.0: UMP words to the UMP sink untouched, counted by packet; a byte input still to the byte
 * sink only */
static void test_ump(void) {
    uint32_t got[64];
    uint8_t gotb[64];
    while (ioq_test_ump_sink_read(got, 64) > 0) {}
    while (ioq_test_midi_sink_read(gotb, 64) > 0) {}
    ioq_midi_set_sinks(ioq_test_midi_sink, ioq_test_ump_sink, NULL);
    /* channel pressure (2 words), a note-on (2 words), a utility NOOP (1 word), a 4-word stream message */
    static const uint32_t w[] = {0x40D10000, 0x8CCCCCCC, 0x40913E00, 0xB0000000, 0x00000000, 0xF0000000, 0x11223344, 0x55667788, 0x99AABBCC};
    const int k = ioq_midi_inject_ump("selftest ump", w, 9);
    const int n = ioq_test_ump_sink_read(got, 64);
    const int nb = ioq_test_midi_sink_read(gotb, 64);
    char line[200];
    snprintf(line, sizeof(line), "midi 2.0: inject: %d words untouched to the UMP sink, %d packets counted, none to the byte sink", n, k);
    check(n == 9 && memcmp(got, w, sizeof(w)) == 0 && k == 4 && nb == 0, line);
    check(ioq_midi_inject_ump("selftest ump", w, 8) == IOQ_ERR_BAD_ARG && ioq_test_ump_sink_read(got, 64) == 0,
          "midi 2.0: inject: words that end inside a packet are refused, none delivered");
    ioq_midi_device d;
    int proto = 0;
    for (int i = 0; i < ioq_midi_count(); i++)
        if (ioq_midi_get(i, &d) == IOQ_OK && strcmp(d.id, "selftest ump") == 0) proto = d.protocol;
    check(proto == 2, "midi 2.0: the injected device is listed as MIDI 2.0 (protocol 2)");
    static const uint8_t b[] = {0x90, 60, 100};
    ioq_midi_inject("selftest bytes", b, 3);
    check(ioq_test_ump_sink_read(got, 64) == 0 && ioq_test_midi_sink_read(gotb, 64) == 4, "midi 2.0: a MIDI 1.0 input still goes to the byte sink only");
    ioq_midi_close("selftest ump");
    ioq_midi_close("selftest bytes");
    ioq_midi_set_sinks(NULL, NULL, NULL);
}

/* MIDI 1.0 in UMP (type 2, group 0) when only the ump sink is set; ioq_midi_current inside a sink */
static volatile int32_t g_cur_slot = -1, g_cur_ok;
static int32_t current_sink(void* user, const uint32_t* words, int32_t n) {
    int32_t slot = -1;
    int64_t t = 0;
    g_cur_ok = ioq_midi_current(&slot, &t) && t > 0;
    g_cur_slot = slot;
    return ioq_test_ump_sink(user, words, n);
}

static void test_type2(void) {
    uint32_t got[64];
    while (ioq_test_ump_sink_read(got, 64) > 0) {}
    ioq_midi_set_sinks(NULL, current_sink, NULL);
    static const uint8_t b[] = {0x91, 60, 100, 0xC2, 7, 0xE3, 0x00, 0x40};
    const int k = ioq_midi_inject("selftest type2", b, (int32_t)sizeof(b));
    const int n = ioq_test_ump_sink_read(got, 64);
    ioq_midi_device d;
    int slot = -2;
    for (int i = 0; i < ioq_midi_count(); i++)
        if (ioq_midi_get(i, &d) == IOQ_OK && strcmp(d.id, "selftest type2") == 0) slot = d.slot;
    check(k == 3 && n == 3 && got[0] == 0x20913C64u && got[1] == 0x20C20700u && got[2] == 0x20E30040u,
          "midi: a MIDI 1.0 input as MIDI 1.0 in UMP (type 2) when only the ump sink is set");
    check(g_cur_ok && g_cur_slot == slot && ioq_midi_current(NULL, NULL) == 0, "midi: ioq_midi_current inside a sink: the input's slot and time; 0 outside");
    ioq_midi_close("selftest type2");
    ioq_midi_set_sinks(NULL, NULL, NULL);
}

/* MIDI 2.0 through the system: a MIDI 2.0 source of the system (macOS: a CoreMIDI virtual source;
 * Windows: Windows MIDI Services' diagnostic loopback) into an open input, the words untouched */
static void test_ump_system(void) {
    const int was = ioq_midi_internal_inited();
    if (ioq_midi_init("ioquay self-test") != IOQ_OK) {
#if defined(__linux__)
        say("skip  midi 2.0 through the system: no ALSA sequencer here");
#else
        check(0, "midi 2.0: the system's MIDI set up");
#endif
        return;
    }
    char id[256], st[256];
    ioq_midi2_status(st, sizeof(st));
    const int32_t r = ioq_test_ump_source(id, sizeof(id));
    if (r != IOQ_OK) {
        say("skip  midi 2.0 through the system: no MIDI 2.0 source here (%d%s%s)\n", r, st[0] ? ": " : "", st);
        if (!was) ioq_midi_shutdown();
        return;
    }
    ioq_midi_refresh();
    ioq_midi_device d;
    int proto = 0;
    for (int i = 0; i < ioq_midi_count(); i++)
        if (ioq_midi_get(i, &d) == IOQ_OK && strcmp(d.id, id) == 0) proto = d.protocol;
    char line[600];
    snprintf(line, sizeof(line), "midi 2.0 through the system: the source is listed as MIDI 2.0 (%.200s)", id);
    check(proto == 2, line);
    uint32_t got[64];
    while (ioq_test_ump_sink_read(got, 64) > 0) {}
    ioq_midi_set_sinks(NULL, ioq_test_ump_sink, NULL);
    const int32_t o = ioq_midi_open(id);
    snprintf(line, sizeof(line), "midi 2.0 through the system: the input opens (%d)", o);
    check(o == IOQ_OK, line);
    static const uint32_t w[] = {0x40D10000, 0x8CCCCCCC, 0x40913E00, 0xB0000000, 0x40813E00, 0x50000000};
    ioq_midi_event ev[64];
    while (ioq_midi_events(ev, 64) > 0) {}
    const int64_t t_send = ioq_clock_us();
    const int32_t sent = ioq_test_ump_send(w, 6);
    int n = 0;
    for (int i = 0; i < 200 && n < 6; i++) {
        ioq_sleep_ms(5);
        n += ioq_test_ump_sink_read(got + n, 64 - n);
    }
    const int64_t t_got = ioq_clock_us();
    const int ne = ioq_midi_events(ev, 64);
    int times_ok = ne == 3;
    for (int i = 0; i < ne; i++) times_ok = times_ok && ev[i].t_us >= t_send && ev[i].t_us <= t_got;
    snprintf(line, sizeof(line), "midi 2.0 through the system: the messages' times on ioq_clock_us, between the send and the receipt (%d events)", ne);
    check(times_ok, line);
    snprintf(line, sizeof(line), "midi 2.0 through the system: sent (%d), %d words arrived untouched", sent, n);
    check(sent == IOQ_OK && n == 6 && memcmp(got, w, sizeof(w)) == 0, line);
    if (n) say("      got %08X %08X %08X %08X %08X %08X\n", got[0], got[1], n > 2 ? got[2] : 0, n > 3 ? got[3] : 0, n > 4 ? got[4] : 0, n > 5 ? got[5] : 0);
    ioq_midi_close(id);
    ioq_midi_set_sinks(NULL, NULL, NULL);
    if (!was) ioq_midi_shutdown();
}

/* ---------------------------------------------------------------- a sink that refuses */

/* as sv_midi_write when the board has not read its last ones: all or none; refuses g_refuse more
 * calls (-1: every call) */
static volatile int32_t g_refuse;
static volatile uint32_t g_refused;
static int32_t refusing_sink(void* user, const uint8_t* packets, int32_t n) {
    (void)user;
    const int32_t r = ioq_ld((volatile uint32_t*)&g_refuse);
    if (r != 0) {
        if (r > 0) ioq_st((volatile uint32_t*)&g_refuse, (uint32_t)(r - 1));
        ioq_inc(&g_refused);
        return 0;
    }
    return ioq_test_midi_sink(NULL, packets, n);
}

static void test_refusing_sink(void) {
    uint8_t got[256];
    while (sink_take(got, sizeof(got)) > 0) {}
    ioq_midi_event ev[64];
    const uint32_t lost0 = ioq_midi_sink_lost();
    ioq_midi_set_sinks(refusing_sink, NULL, NULL);

    /* refused 20 times: written again each millisecond, then taken whole and in order, none lost */
    static const uint8_t a[] = {0x90, 0x3C, 0x64, 0x80, 0x3C, 0x00};
    static const uint8_t want[] = {0x09, 0x90, 0x3C, 0x64, 0x08, 0x80, 0x3C, 0x00};
    ioq_st((volatile uint32_t*)&g_refuse, 20);
    ioq_st(&g_refused, 0);
    const uint64_t t0 = ioq_clock_us();
    (void)ioq_midi_inject("selftest-r", a, (int32_t)sizeof(a));
    const uint64_t waited = ioq_clock_us() - t0;
    const int n = sink_take(got, sizeof(got));
    char line[200];
    snprintf(line, sizeof(line), "midi sink refusing 20 times: written again (%u tries, %.1f ms), then taken whole, in order, none lost", (unsigned)ioq_ld(&g_refused),
             (double)waited / 1000.0);
    check(ioq_ld(&g_refused) == 20 && n == (int)sizeof(want) && memcmp(got, want, sizeof(want)) == 0 && ioq_midi_sink_lost() == lost0 && waited >= 15000, line);

    /* refusing every call: the input waits IOQ_MIDI_SINK_WAIT_MS, then the batch is lost whole and
     * counted (2 packets); nothing of it reached the sink */
    ioq_st((volatile uint32_t*)&g_refuse, (uint32_t)-1);
    const uint64_t t1 = ioq_clock_us();
    (void)ioq_midi_inject("selftest-r", a, (int32_t)sizeof(a));
    const uint64_t w1 = ioq_clock_us() - t1;
    ioq_st((volatile uint32_t*)&g_refuse, 0);
    snprintf(line, sizeof(line), "midi sink refusing always: given up after %.0f ms (%d), the batch lost whole and counted", (double)w1 / 1000.0, IOQ_MIDI_SINK_WAIT_MS);
    check(ioq_midi_sink_lost() == lost0 + 2 && sink_take(got, sizeof(got)) == 0 && w1 >= (uint64_t)IOQ_MIDI_SINK_WAIT_MS * 1000 && w1 < (uint64_t)IOQ_MIDI_SINK_WAIT_MS * 1000 + 200000, line);

    /* the test sink itself takes all or none */
    static uint8_t fill[65536];
    while (sink_take(got, sizeof(got)) > 0) {}
    check(ioq_test_midi_sink(NULL, fill, 65532) == 65532 && ioq_test_midi_sink(NULL, fill, 8) == 0 && ioq_test_midi_sink(NULL, fill, 4) == 4,
          "midi test sink: all or none, 0 when it does not fit (as sv_midi_write)");
    while (ioq_test_midi_sink_read(fill, (int32_t)sizeof(fill)) > 0) {}

    while (ioq_midi_events(ev, 64) > 0) {}
    ioq_midi_set_sinks(NULL, NULL, NULL);
    ioq_midi_close("selftest-r");
}

/* an input closed while its batch waits for a refusing sink: nothing of it reaches the sink after
 * the close returns, even once the sink takes again */
static void refused_injector(void* arg) {
    (void)arg;
    static const uint8_t m[] = {0x90, 0x3C, 0x64};
    ioq_midi_inject("selftest-closed", m, 3);
}

static void swapped_injector(void* arg) {
    (void)arg;
    static const uint8_t m[] = {0x90, 0x3C, 0x64};
    ioq_midi_inject("selftest-swapped", m, 3);
}

static void test_delivery_order(void) {
    uint8_t buf[64];
    while (sink_take(buf, sizeof(buf)) > 0) {}
    ioq_midi_set_sinks(refusing_sink, NULL, NULL);
    ioq_st((volatile uint32_t*)&g_refuse, 6);
    ioq_st(&g_refused, 0);
    ioq_thread th = ioq_p_thread_start(refused_injector, NULL);
    for (int i = 0; i < 200 && !ioq_ld(&g_refused); ++i) ioq_sleep_ms(1);
    const uint8_t off[] = {0x80, 60, 0};
    ioq_midi_inject("selftest-closed", off, 3);
    ioq_p_thread_join(th);
    check(th && sink_take(buf, sizeof(buf)) == 8 && buf[1] == 0x90 && buf[5] == 0x80,
          "midi: a concurrent release waits behind a retried note on");
    ioq_midi_set_sinks(NULL, NULL, NULL);
    ioq_midi_close("selftest-closed");
}

static void test_close_while_refused(void) {
    uint8_t got[256];
    while (sink_take(got, sizeof(got)) > 0) {}
    static const uint8_t first[] = {0xB0, 0x01, 0x02};
    ioq_midi_inject("selftest-closed", first, 3); /* made, before a sink is set */
    ioq_midi_set_sinks(refusing_sink, NULL, NULL);
    ioq_st((volatile uint32_t*)&g_refuse, (uint32_t)-1);
    ioq_st(&g_refused, 0);
    ioq_thread th = ioq_p_thread_start(refused_injector, NULL);
    for (int i = 0; i < 200 && ioq_ld(&g_refused) < 3; i++) ioq_sleep_ms(1);
    const int waiting = ioq_ld(&g_refused) >= 3;
    ioq_midi_close("selftest-closed");
    ioq_st((volatile uint32_t*)&g_refuse, 0); /* the sink takes again */
    ioq_p_thread_join(th);
    const int n = sink_take(got, sizeof(got));
    char line[200];
    snprintf(line, sizeof(line), "midi: an input closed while a refusing sink holds its batch: none of it reaches the sink after the close (%d bytes did)", n);
    check(th && waiting && n == 0, line);
    ioq_midi_set_sinks(NULL, NULL, NULL);
}

/* the midi1 sink removed (only the ump one left) while a refusing midi1 sink holds a batch: the
 * batch goes to the ump sink as MIDI 1.0 in UMP, as it would have had midi1 been NULL from the start */
static void test_swap_while_refused(void) {
    uint32_t got[64];
    while (ioq_test_ump_sink_read(got, 64) > 0) {}
    static const uint8_t first[] = {0xB0, 0x01, 0x02};
    ioq_midi_inject("selftest-swapped", first, 3); /* made, before a sink is set */
    ioq_midi_set_sinks(refusing_sink, NULL, NULL);
    ioq_st((volatile uint32_t*)&g_refuse, (uint32_t)-1);
    ioq_st(&g_refused, 0);
    const uint32_t lost0 = ioq_midi_sink_lost();
    ioq_thread th = ioq_p_thread_start(swapped_injector, NULL);
    for (int i = 0; i < 200 && ioq_ld(&g_refused) < 3; i++) ioq_sleep_ms(1);
    const int waiting = ioq_ld(&g_refused) >= 3;
    ioq_midi_set_sinks(NULL, ioq_test_ump_sink, NULL);
    ioq_st((volatile uint32_t*)&g_refuse, 0);
    ioq_p_thread_join(th);
    const int n = ioq_test_ump_sink_read(got, 64);
    char line[200];
    snprintf(line, sizeof(line), "midi: the midi1 sink removed while it refused a batch: the batch to the ump sink as type 2 (%d words), none lost", n);
    check(th && waiting && n == 1 && got[0] == 0x20903C64u && ioq_midi_sink_lost() == lost0, line);
    ioq_midi_set_sinks(NULL, NULL, NULL);
    ioq_midi_close("selftest-swapped");
}

#if defined(__APPLE__)
/* CoreMIDI: each packet of a list at its own time stamp */
static void test_stamps(void) {
    for (int ump = 0; ump < 2; ump++) {
        const char* id = ump ? "selftest stamps 2" : "selftest stamps";
        ioq_midi_event ev[64];
        while (ioq_midi_events(ev, 64) > 0) {}
        const int32_t r = ioq_midi_test_stamps(id, ump);
        const int n = ioq_midi_events(ev, 64);
        const int64_t d = n == 2 ? ev[1].t_us - ev[0].t_us : 0;
        char line[200];
        snprintf(line, sizeof(line), "midi %s: two packets of a list 10 ms apart: each message at its packet's time (%d messages, %lld us apart)", ump ? "2.0" : "1.0", n,
                 (long long)d);
        check(r == IOQ_OK && n == 2 && d >= 9900 && d <= 10100, line);
        ioq_midi_close(id);
    }
}
#endif

/* the device with that id in the list: 1 found */
static int listed(const char* id, ioq_midi_device* d) {
    for (int i = 0; i < ioq_midi_count(); i++)
        if (ioq_midi_get(i, d) == IOQ_OK && strcmp(d->id, id) == 0) return 1;
    return 0;
}

static ioq_test_midi_port port(const char* id, const char* name, const char* key) {
    ioq_test_midi_port p;
    memset(&p, 0, sizeof(p));
    snprintf(p.id, sizeof(p.id), "%s", id);
    snprintf(p.name, sizeof(p.name), "%s", name);
    snprintf(p.key, sizeof(p.key), "%s", key);
    return p;
}

/* two same-named inputs open (WinMM: "X" and "X#2"); the first unplugged: the second is enumerated
 * as "X" now, but the input open as "X#2" stays open on it, and "X" is gone */
static void test_same_names(void) {
    ioq_test_midi_port two[2] = {port("X", "X", "dev-a"), port("X#2", "X", "dev-b")};
    ioq_test_midi_system(two, 2);
    ioq_midi_refresh();
    const int opened = ioq_midi_open("X") == IOQ_OK && ioq_midi_open("X#2") == IOQ_OK;
    ioq_test_midi_port three[3] = {port("X", "X", "dev-c"), port("X#2", "X", "dev-a"), port("X#3", "X", "dev-b")};
    ioq_test_midi_system(three, 3);
    ioq_midi_refresh();
    ioq_midi_device retained;
    check(ioq_midi_count() == 3 && listed("X#3", &retained) && !retained.open && listed("X", &retained) && retained.open &&
              listed("X#2", &retained) && retained.open,
          "midi: inserting a same-named input before two open ports preserves both bindings");
    ioq_test_midi_port b_only[1] = {port("X", "X", "dev-b")};
    ioq_test_midi_system(b_only, 1);
    ioq_midi_refresh();
    ioq_midi_device a, b;
    const int la = listed("X", &a), lb = listed("X#2", &b);
    check(opened && lb && b.open && b.present && b.error == IOQ_OK && la && !a.open && !a.present && a.error == IOQ_ERR_MIDI_GONE,
          "midi: of two same-named inputs open, the first unplugged: the second stays open under its id, the first is gone");
    /* a third of the same name plugged while the second is open: it takes the id the first had */
    ioq_test_midi_port bc[2] = {port("X", "X", "dev-b"), port("X#2", "X", "dev-c")};
    ioq_test_midi_system(bc, 2);
    ioq_midi_refresh();
    const int lc = listed("X", &a);
    listed("X#2", &b);
    check(lc && a.present && !a.open && b.open && b.present && ioq_midi_count() == 2, "midi: a third plugged meanwhile is listed under the id that was free");
    /* the one unplugged while nothing is open, another in its place: not open, nothing gone */
    ioq_midi_close("X#2");
    ioq_test_midi_port c_only[1] = {port("X", "X", "dev-c")};
    ioq_test_midi_system(c_only, 1);
    ioq_midi_refresh();
    check(ioq_midi_open("X") == IOQ_OK && listed("X", &a) && a.open, "midi: a same-named input opens by the id it is enumerated under");
    ioq_test_midi_system(c_only, 0);
    ioq_midi_refresh();
    check(listed("X", &a) && !a.open && !a.present && a.error == IOQ_ERR_MIDI_GONE, "midi: and when it goes, it is gone");
    ioq_test_midi_system(NULL, -1);
    ioq_midi_close("X");
    ioq_midi_close("X#2");
    ioq_midi_refresh();
}

static void test_slot_reuse(void) {
    char id[257];
    memset(id, 'x', 256);
    id[256] = 0;
    const uint8_t on[] = {0x90, 60, 80};
    check(ioq_midi_inject(id, on, 3) == IOQ_ERR_BAD_ARG && ioq_midi_inject_ump(id, NULL, 0) == IOQ_ERR_BAD_ARG,
          "midi: reject ids exceeding the stored length");
    id[255] = 0;
    ioq_midi_event ev[64];
    while (ioq_midi_events(ev, 64)) {}
    check(ioq_midi_inject(id, on, 3) == 1 && ioq_midi_close(id) == IOQ_OK, "midi: maximum id round trips");
    const uint32_t lost = ioq_midi_events_lost();
    ioq_midi_inject("selftest-reuse", on, 3);
    check(ioq_midi_events(ev, 64) == 1 && ioq_midi_events_lost() == lost + 1, "midi: a recycled slot cannot misattribute a queued event");
    ioq_midi_close("selftest-reuse");

    static ioq_test_midi_port ports[IOQ_MIDI_MAX];
    for (int i = 0; i < IOQ_MIDI_MAX; ++i) {
        snprintf(id, sizeof(id), "test%d", i);
        ports[i] = port(id, id, id);
    }
    ioq_test_midi_system(ports, IOQ_MIDI_MAX);
    ioq_midi_refresh();
    ioq_test_midi_system(ports, IOQ_MIDI_MAX - 1);
    ioq_midi_refresh();
    ports[IOQ_MIDI_MAX - 2] = port("X", "X", "X");
    ports[IOQ_MIDI_MAX - 1] = port("Y", "Y", "Y");
    ioq_test_midi_system(ports, IOQ_MIDI_MAX);
    ioq_midi_refresh();
    ioq_midi_device x, y;
    check(ioq_midi_count() == IOQ_MIDI_MAX && listed("X", &x) && listed("Y", &y) && x.slot != y.slot,
          "midi: distinct new ports at capacity have distinct slots on first refresh");
    ioq_test_midi_system(NULL, -1);
    ioq_midi_refresh();
}

/* ids from names: the name, then "#2", "#3", ... none of them another port's name or id */
static void test_name_ids(void) {
    ioq_test_midi_port p[4] = {port("", "Foo: Bar", "k1"), port("", "Foo: Bar#2", "k2"), port("", "Foo: Bar", "k3"), port("Foo: Bar#4", "Other", "k4")};
    ioq_test_midi_system(p, 4);
    ioq_midi_refresh();
    char got[4][256] = {{0}};
    ioq_midi_device d;
    for (int i = 0; i < ioq_midi_count() && i < 4; i++)
        if (ioq_midi_get(i, &d) == IOQ_OK) snprintf(got[i], sizeof(got[i]), "%s", d.id);
    char line[700];
    snprintf(line, sizeof(line), "midi: ids from names, unique and no other port's name (%.40s | %.40s | %.40s | %.40s)", got[0], got[1], got[2], got[3]);
    check(ioq_midi_count() == 4 && strcmp(got[0], "Foo: Bar") == 0 && strcmp(got[1], "Foo: Bar#2") == 0 && strcmp(got[2], "Foo: Bar#3") == 0 &&
              strcmp(got[3], "Foo: Bar#4") == 0,
          line);
    ioq_test_midi_port q[3] = {port("", "Foo: Bar", "k1"), port("", "Foo: Bar", "k3"), port("", "Foo: Bar#2", "k2")};
    ioq_test_midi_system(q, 3);
    ioq_midi_refresh();
    for (int i = 0; i < ioq_midi_count() && i < 3; i++)
        if (ioq_midi_get(i, &d) == IOQ_OK) snprintf(got[i], sizeof(got[i]), "%s", d.id);
    snprintf(line, sizeof(line), "midi: a duplicate's id skips a later port's name (%.40s | %.40s | %.40s)", got[0], got[1], got[2]);
    check(ioq_midi_count() == 3 && strcmp(got[0], "Foo: Bar") == 0 && strcmp(got[1], "Foo: Bar#3") == 0 && strcmp(got[2], "Foo: Bar#2") == 0, line);
    ioq_test_midi_system(NULL, -1);
    ioq_midi_refresh();
}

/* a system input's slot that is no longer listed, taken by an injection: made new (its counters
 * from 0), not the old input's */
static void test_stale_slot(void) {
    ioq_test_midi_port a[1] = {port("Stale", "Stale", "ks")};
    ioq_test_midi_system(a, 1);
    ioq_midi_refresh();
    static const uint8_t on[] = {0x90, 0x40, 0x40, 0x80, 0x40, 0x00, 0x90, 0x41, 0x40};
    const int opened = ioq_midi_open("Stale") == IOQ_OK && ioq_midi_inject("Stale", on, (int32_t)sizeof(on)) == 3;
    ioq_midi_close("Stale");
    ioq_test_midi_system(a, 0);
    ioq_midi_refresh();
    ioq_midi_device d;
    const int unlisted = !listed("Stale", &d);
    const int32_t r = ioq_midi_inject("Stale", on, 3);
    const int l = listed("Stale", &d);
    char line[300];
    snprintf(line, sizeof(line), "midi: an unlisted input's slot made virtual by an injection starts afresh (%u messages)", l ? d.messages : 0);
    check(opened && unlisted && r == 1 && l && d.is_virtual && d.messages == 1, line);
    ioq_midi_close("Stale");
    ioq_test_midi_system(NULL, -1);
    ioq_midi_refresh();
    ioq_midi_event ev[64];
    while (ioq_midi_events(ev, 64) > 0) {}
}

#if defined(_WIN32)
/* a Windows MIDI Services endpoint's MIDI 1.0 ports and the WinMM inputs: linked by number and name */
static void test_wms_link(void) {
    static ioq_wms_endpoint e;
    memset(&e, 0, sizeof(e));
    e.midi1_count = 1;
    e.midi1_number[0] = 1;
    snprintf(e.midi1_name[0], sizeof(e.midi1_name[0]), "%s", "Keys");
    check(ioq_wms_port_is(&e, 0, 1, "Keys") && !ioq_wms_port_is(&e, 0, 0, "Keys") && !ioq_wms_port_is(&e, 0, 1, "Pads"),
          "midi 2.0: a WinMM input is an endpoint's port by its number and its name, not by either alone");
    snprintf(e.midi1_name[0], sizeof(e.midi1_name[0]), "%s", "A port name longer than thirty-one characters");
    check(ioq_wms_port_is(&e, 0, 1, "A port name longer than thirty-o"), "midi 2.0: WinMM's name cut to 31 characters still matches");
}
#endif

void ioq_selftest_midi(void (*say_fn)(const char* fmt, ...), void (*check_fn)(int ok, const char* what)) {
    say = say_fn;
    check = check_fn;
    test_parser();
#if defined(_WIN32)
    test_wms_link();
#endif
    if (ioq_midi_internal_has_sink()) {
        check(0, "midi: a sink is set (the library is in use): inject and swap skipped");
    } else {
        test_inject();
        test_refusing_sink();
        test_delivery_order();
        test_close_while_refused();
        test_swap_while_refused();
        test_slot_reuse();
        test_same_names();
        test_name_ids();
        test_stale_slot();
#if defined(__APPLE__)
        test_stamps();
#endif
        test_swap();
        test_ump();
        test_type2();
    }
    test_system();
    if (!ioq_midi_internal_has_sink()) test_ump_system();
}
