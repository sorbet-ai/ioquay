/* SPDX-FileCopyrightText: 2026 Sorbet AI
 * SPDX-License-Identifier: Apache-2.0
 *
 * The MIDI layer's byte-stream parser and its parts, shared with the self-test (selftest_midi.c)
 * and the Windows MIDI Services side (midi_wms.cpp). */
#ifndef NIO_MIDI_INTERNAL_H
#define NIO_MIDI_INTERNAL_H

#include <stdint.h>

/* One input's state: the running status and the data bytes of the message in progress. */
typedef struct nio_midi_parser {
    uint8_t status; /* running status (0x80..0xEF), 0: none */
    uint8_t have;   /* data bytes collected */
    uint8_t need;   /* data bytes the status takes (1 or 2) */
    uint8_t skip;   /* data bytes of a system common message still to swallow */
    uint8_t sysex;  /* inside F0 ... F7 */
    uint8_t data[2];
} nio_midi_parser;

void nio_midi_parser_reset(nio_midi_parser* p);

/* Parses bytes, writing one 4-byte USB-MIDI packet (cable 0) per complete channel message into
 * out, at most max_packets. Returns the packets written; *used (may be NULL) the bytes consumed
 * (less than n only when out filled up: call again with the rest). */
int nio_midi_parse(nio_midi_parser* p, const uint8_t* in, int n, uint8_t* out, int max_packets, int* used);

/* the self-test's MIDI part (selftest_midi.c); say/check are selftest.c's */
void nio_selftest_midi(void (*say)(const char* fmt, ...), void (*check)(int ok, const char* what));
int nio_midi_internal_inited(void);

/* MIDI 2.0: whole UMP words of one input (slot, session) to the UMP sink and the monitor; returns
 * the packets counted (the driver threads call it) */
int nio_midi_deliver_ump(int slot, uint32_t session, const uint32_t* words, int n, int64_t t);
/* the words of the UMP packet starting with word w (by its message type) */
int nio_ump_words(uint32_t w);

#if defined(_WIN32)
/* Windows MIDI Services (midi_wms.cpp) */
#define NIO_WMS_MIDI1_MAX 16
typedef struct {
    char id[256], name[256];
    /* the WinMM input ports the service makes for this endpoint: their WinMM device numbers and names */
    int midi1_count;
    int midi1_number[NIO_WMS_MIDI1_MAX];
    char midi1_name[NIO_WMS_MIDI1_MAX][64];
} nio_wms_endpoint;
int nio_wms_init(void); /* 1: there (its service and SDK), 0: not (nio_wms_status says why) */
void nio_wms_shutdown(void);
const char* nio_wms_status(void);
void nio_wms_diagnostic(int on); /* tests: list the diagnostic loopback's B too */
int nio_wms_enumerate(nio_wms_endpoint* out, int max);
int nio_wms_open(const char* id, int slot, uint32_t session);
void nio_wms_close(int slot);
int nio_wms_test_source(char* id_out, int max);
int nio_wms_test_send(const uint32_t* words, int n);
#endif
int nio_midi_internal_has_sink(void);
const char* nio_midi_internal_client(void); /* the app's name (nio_midi_init) */

#endif
