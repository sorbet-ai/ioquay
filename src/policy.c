/* SPDX-FileCopyrightText: 2026 Sorbet AI
 * SPDX-License-Identifier: Apache-2.0
 *
 * The period, exclusive and Bluetooth policy (see policy.h), and the buses' and the errors' names. */
#include "policy.h"
#include "ioquay.h"
#include "ioquay_midi.h"

#include <ctype.h>
#include <string.h>

static int imax(int a, int b) { return a > b ? a : b; }

static void copy_id(char* to, const char* id) {
    size_t n = strlen(id);
    if (n >= sizeof(((ioq_policy*)0)->id)) n = sizeof(((ioq_policy*)0)->id) - 1;
    memcpy(to, id, n);
    to[n] = 0;
}

/* the kept entry of id, or NULL */
static int* kept_of(ioq_policy* p, const char* id) {
    for (int i = 0; i < p->kept_n; i++)
        if (strcmp(p->kept[i].id, id) == 0) return &p->kept[i].learned;
    return NULL;
}

/* keeps what was learned on id (full: the oldest goes) */
static void keep(ioq_policy* p, const char* id, int learned) {
    int* k = kept_of(p, id);
    if (!k) {
        if (p->kept_n == IOQ_POLICY_DEVICES) {
            memmove(&p->kept[0], &p->kept[1], sizeof(p->kept[0]) * (IOQ_POLICY_DEVICES - 1));
            p->kept_n--;
        }
        copy_id(p->kept[p->kept_n].id, id);
        k = &p->kept[p->kept_n++].learned;
    }
    *k = learned;
}

void ioq_policy_learned(ioq_policy* p, const char* id, int learned) {
    if (id[0] && learned != 0) keep(p, id, learned);
}

void ioq_policy_device(ioq_policy* p, const char* id, int bus) {
    if (strcmp(id, p->id) != 0 || bus != p->bus) {
        if (p->bus == IOQ_BUS_BLUETOOTH) keep(p, p->id, p->learned); /* the device left: what was learned on it, kept */
        copy_id(p->id, id);
        p->bus = bus;
        const int* k = kept_of(p, id);
        p->learned = bus == IOQ_BUS_BLUETOOTH && k ? *k : 0;
        p->tried = 0;
    }
    p->n = 0;
}

int ioq_policy_frames(ioq_policy* p, int asked, int dev_min, int dev_default) {
    int a = asked > 0 ? imax(asked, 16) : dev_min;
    a = imax(a, dev_min);
    if (a <= 0) a = 16;
    p->ceiling = 2 * imax(dev_default, dev_min);
    if (p->bus != IOQ_BUS_BLUETOOTH) return a;
    return imax(imax(a, dev_default), p->learned);
}

int ioq_policy_shared_only(const ioq_policy* p) { return p->bus == IOQ_BUS_BLUETOOTH && p->learned < 0; }

int ioq_policy_glitch(ioq_policy* p, int64_t t, int frames) {
    if (p->bus != IOQ_BUS_BLUETOOTH) return IOQ_POLICY_NONE;
    p->t[p->n++ % IOQ_POLICY_GLITCHES] = t;
    if (p->n < IOQ_POLICY_GLITCHES || t - p->t[p->n % IOQ_POLICY_GLITCHES] > IOQ_POLICY_WINDOW_NS) return IOQ_POLICY_NONE;
    p->n = 0;
    p->tried = frames;
    if (frames * 2 > p->ceiling) {
        p->learned = -1;
        return IOQ_POLICY_SHARED;
    }
    p->learned = frames * 2;
    return IOQ_POLICY_STEP_UP;
}

int ioq_policy_note(const ioq_policy* p, int exclusive_wanted) {
    if (p->bus != IOQ_BUS_BLUETOOTH || !exclusive_wanted) return IOQ_NOTE_NONE;
    if (p->learned < 0) return IOQ_NOTE_BT_SHARED;
    if (p->learned > 0) return IOQ_NOTE_BT_RAISED;
    return IOQ_NOTE_BT_FLOOR;
}

IOQ_API int32_t ioq_shared_period(int32_t asked, int32_t fundamental, int32_t min, int32_t max) {
    if (fundamental <= 0 || asked <= min) return min;
    /* k steps: enough for asked, at most as many as fit under max (64-bit: no overflow) */
    int64_t k = ((int64_t)asked - min + fundamental - 1) / fundamental;
    const int64_t fit = max > min ? ((int64_t)max - min) / fundamental : 0;
    if (k > fit) k = fit;
    return (int32_t)(min + k * fundamental);
}

/* IOQ_BUS_* in order */
static const char* const bus_names[] = {"unknown", "usb", "bluetooth", "builtin", "hdmi", "virtual", "thunderbolt", "pci"};
static const char* const bus_labels[] = {"unknown", "USB", "Bluetooth", "built-in", "HDMI", "virtual", "Thunderbolt", "PCI"};

IOQ_API const char* ioq_bus_name(int32_t bus) { return bus >= 0 && bus <= IOQ_BUS_PCI ? bus_names[bus] : NULL; }
IOQ_API const char* ioq_bus_label(int32_t bus) { return bus >= 0 && bus <= IOQ_BUS_PCI ? bus_labels[bus] : NULL; }

IOQ_API const char* ioq_error_name(int32_t error) {
#define IOQ_NAME(e) \
    case e: return #e
    switch (error) {
        IOQ_NAME(IOQ_OK);
        IOQ_NAME(IOQ_ERR_NO_CONTEXT);
        IOQ_NAME(IOQ_ERR_NOT_FOUND);
        IOQ_NAME(IOQ_ERR_OPEN);
        IOQ_NAME(IOQ_ERR_PERMISSION);
        IOQ_NAME(IOQ_ERR_LOST);
        IOQ_NAME(IOQ_ERR_BAD_ARG);
        IOQ_NAME(IOQ_ERR_NOT_INITIALISED);
        IOQ_NAME(IOQ_ERR_MIDI_IN_USE);
        IOQ_NAME(IOQ_ERR_MIDI_OPEN);
        IOQ_NAME(IOQ_ERR_MIDI_GONE);
        IOQ_NAME(IOQ_ERR_MIDI_SYSTEM);
        IOQ_NAME(IOQ_ERR_MIDI_FULL);
        default: return NULL;
    }
#undef IOQ_NAME
}

IOQ_API int32_t ioq_bus_from_text(const char* text) {
    char s[2048];
    size_t n = 0;
    s[n++] = '|';
    for (; text && text[n - 1] && n < sizeof(s) - 2; n++) s[n] = (char)toupper((unsigned char)text[n - 1]);
    s[n] = 0;
    static const char* bt[] = {"BTHENUM", "BTHHFENUM", "BTHLE", "BLUETOOTH", "BLUEALSA"};
    for (size_t k = 0; k < sizeof(bt) / sizeof(bt[0]); k++)
        if (strstr(s, bt[k])) return IOQ_BUS_BLUETOOTH;
    if (strstr(s, "|USB|") || strstr(s, "|USB\\") || strstr(s, "\\USB#")) return IOQ_BUS_USB;
    if (strstr(s, "HDAUDIO") || strstr(s, "INTELAUDIO")) return IOQ_BUS_BUILTIN;
    return IOQ_BUS_UNKNOWN;
}

IOQ_API int32_t ioq_exclusive_period(int32_t asked, int32_t period_min, int32_t period_default, int32_t bus, int32_t learned) {
    ioq_policy p;
    memset(&p, 0, sizeof(p));
    p.bus = bus;
    p.learned = bus == IOQ_BUS_BLUETOOTH ? learned : 0;
    return ioq_policy_frames(&p, asked, period_min, period_default);
}
