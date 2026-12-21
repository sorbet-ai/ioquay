/* SPDX-FileCopyrightText: 2026 Sorbet AI
 * SPDX-License-Identifier: Apache-2.0
 *
 * The operating-system bits of ioquay: see platform.h. */
#include "platform.h"
#include "ioquay.h"
#include "ioquay_util.h"

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

float ioq_p_endpoint_gain(float level_db, float scalar, int muted, int hw_volume, int hw_mute) {
    float g = 1.0f;
    /* the mixer attenuates a shared stream by the master level in dB (the slider's scalar is its
       taper onto that range); at the slider's 0 it is silent */
    if (!hw_volume) g = scalar <= 0.0f ? 0.0f : (level_db >= 0.0f ? 1.0f : powf(10.0f, level_db / 20.0f));
    if (!hw_mute && muted) g = 0.0f;
    return g;
}

static int hex4(const char* s, int32_t* out) {
    int32_t v = 0;
    for (int i = 0; i < 4; i++) {
        int c = tolower((unsigned char)s[i]);
        if (c >= '0' && c <= '9') v = v * 16 + (c - '0');
        else if (c >= 'a' && c <= 'f') v = v * 16 + (c - 'a' + 10);
        else return 0;
    }
    *out = v;
    return 1;
}

void ioq_p_copy(char* dst, const char* src, size_t cap) {
    if (cap == 0) return;
    size_t n = src ? strlen(src) : 0;
    if (n >= cap) {
        n = cap - 1;
        while (n > 0 && ((unsigned char)src[n] & 0xC0) == 0x80) n--; /* (src[n], the first left out, continues a character) */
    }
    if (n) memcpy(dst, src, n);
    dst[n] = 0;
}

void ioq_p_alsa_stable_id(const char* alsa, int (*card_id)(int card, char* out, int size), char* out, int size) {
    int card = -1, dev = -1;
    char tail = 0, cid[64];
    if (size <= 0) return;
    if (sscanf(alsa, ":%d,%d%c", &card, &dev, &tail) == 2 && card >= 0 && dev >= 0 && card_id(card, cid, (int)sizeof(cid))) {
        snprintf(out, (size_t)size, "CARD=%s,DEV=%d", cid, dev);
        return;
    }
    snprintf(out, (size_t)size, "%s", alsa);
}

/* ======================================================================== Windows */
#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define COBJMACROS
#include <windows.h>
#include <cfgmgr32.h>
#include <wchar.h>
#include <audioclient.h>
#include <audiopolicy.h>
#include <devicetopology.h>
#include <endpointvolume.h>
#include <mmdeviceapi.h>
#include <propsys.h>

/* the interface ids, here so no uuid library is needed */
static const GUID ioq_IID_IAudioClock = {0xCD63314F, 0x3FBA, 0x4A1B, {0x81, 0x2C, 0xEF, 0x96, 0x35, 0x87, 0x28, 0xE7}};
static const GUID ioq_IID_IAudioSessionManager2 = {0x77AA99A0, 0x1BD6, 0x484F, {0x8B, 0xC7, 0x2C, 0x65, 0x4C, 0x9A, 0x9B, 0x6F}};
static const GUID ioq_IID_IAudioSessionControl2 = {0xBFB7FF88, 0x7239, 0x4FC9, {0x8F, 0xA2, 0x07, 0xC9, 0x50, 0xBE, 0x9C, 0x6D}};
static const GUID ioq_CLSID_MMDeviceEnumerator = {0xBCDE0395, 0xE52F, 0x467C, {0x8E, 0x3D, 0xC4, 0x57, 0x92, 0x91, 0x69, 0x2E}};
static const GUID ioq_IID_IMMDeviceEnumerator = {0xA95664D2, 0x9614, 0x4F35, {0xA7, 0x46, 0xDE, 0x8D, 0xB6, 0x36, 0x17, 0xE6}};
static const GUID ioq_IID_IAudioEndpointVolume = {0x5CDF2C82, 0x841E, 0x4546, {0x97, 0x22, 0x0C, 0xF7, 0x40, 0x78, 0x22, 0x9A}};
static const GUID ioq_IID_IDeviceTopology = {0x2A07407E, 0x6497, 0x4A18, {0x97, 0x87, 0x32, 0xF7, 0x9B, 0xD0, 0xD9, 0x8F}};
static const GUID ioq_IID_IMMNotificationClient = {0x7991EEC9, 0x7E89, 0x4D85, {0x83, 0x90, 0x6C, 0x70, 0x3C, 0xEC, 0x60, 0xC0}};
static const GUID ioq_IID_IAudioEndpointVolumeCallback = {0x657804FA, 0xD6AD, 0x4496, {0x8A, 0x60, 0x35, 0x27, 0x52, 0xAF, 0x4F, 0x89}};
static const GUID ioq_IID_IUnknown = {0x00000000, 0x0000, 0x0000, {0xC0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46}};

int64_t ioq_clock_ns(void) {
    static LARGE_INTEGER freq;
    LARGE_INTEGER c;
    if (freq.QuadPart == 0) QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&c);
    uint64_t f = (uint64_t)freq.QuadPart, n = (uint64_t)c.QuadPart;
    return (int64_t)((n / f) * 1000000000u + (n % f) * 1000000000u / f);
}

void ioq_sleep_ms(int ms) { Sleep((DWORD)(ms < 0 ? 0 : ms)); }

/* WASAPI's QPC positions are QPC converted to 100 ns: the same clock as ioq_clock_us */
uint64_t ioq_p_device_time_us(uint64_t t) { return t / 10u; }

uint32_t ioq_thread_cpu_us(void) {
    FILETIME c, e, k, u;
    if (!GetThreadTimes(GetCurrentThread(), &c, &e, &k, &u)) return 0;
    uint64_t kk = ((uint64_t)k.dwHighDateTime << 32) | k.dwLowDateTime, uu = ((uint64_t)u.dwHighDateTime << 32) | u.dwLowDateTime;
    return (uint32_t)((kk + uu) / 10u);
}

int ioq_p_com_init(void) { return SUCCEEDED(CoInitializeEx(NULL, COINIT_MULTITHREADED)); }
void ioq_p_com_done(int c) {
    if (c) CoUninitialize();
}

typedef struct {
    IAudioClock* clock;
    uint64_t freq;
} ioq_wclock;

void* ioq_p_wasapi_clock_open(void* audio_client) {
    if (!audio_client) return NULL;
    IAudioClock* c = NULL;
    if (FAILED(IAudioClient_GetService((IAudioClient*)audio_client, &ioq_IID_IAudioClock, (void**)&c)) || !c) return NULL;
    UINT64 f = 0;
    if (FAILED(IAudioClock_GetFrequency(c, &f)) || f == 0) {
        IAudioClock_Release(c);
        return NULL;
    }
    ioq_wclock* w = (ioq_wclock*)malloc(sizeof(ioq_wclock));
    if (!w) {
        IAudioClock_Release(c);
        return NULL;
    }
    w->clock = c;
    w->freq = f;
    return w;
}

int ioq_p_wasapi_clock_read(void* clock, double rate, int64_t* pos_frames, int64_t* t_us) {
    ioq_wclock* w = (ioq_wclock*)clock;
    if (!w) return 0;
    UINT64 pos = 0, qpc = 0;
    if (FAILED(IAudioClock_GetPosition(w->clock, &pos, &qpc))) return 0;
    /* the position is in the clock's units (bytes or frames per second: its frequency) */
    *pos_frames = (int64_t)((double)pos * rate / (double)w->freq + 0.5);
    *t_us = (int64_t)(qpc / 10u);
    return 1;
}

void ioq_p_wasapi_clock_close(void* clock) {
    ioq_wclock* w = (ioq_wclock*)clock;
    if (!w) return;
    IAudioClock_Release(w->clock);
    free(w);
}

static IMMDevice* get_device(const wchar_t* id, EDataFlow flow) {
    IMMDeviceEnumerator* en = NULL;
    IMMDevice* dev = NULL;
    if (FAILED(CoCreateInstance(&ioq_CLSID_MMDeviceEnumerator, NULL, CLSCTX_ALL, &ioq_IID_IMMDeviceEnumerator, (void**)&en))) return NULL;
    /* miniaudio's default device is the console role's */
    if (FAILED(id && id[0] ? IMMDeviceEnumerator_GetDevice(en, id, &dev) : IMMDeviceEnumerator_GetDefaultAudioEndpoint(en, flow, eConsole, &dev)))
        dev = NULL;
    IMMDeviceEnumerator_Release(en);
    return dev;
}

/* an exclusive output's volume: read once at open, then kept by the endpoint's notifications
 * (IAudioEndpointVolumeCallback, on a thread of the audio service's) in the stream's gain; the
 * object lives as long as a reference to it (the endpoint holds one while it is registered) */
typedef struct {
    IAudioEndpointVolumeCallbackVtbl* vt;
    volatile LONG ref;
    IAudioEndpointVolume* v;
    DWORD hw;                  /* ENDPOINT_HARDWARE_SUPPORT_*: what the device applies itself */
    SRWLOCK lock;              /* target: a notification's store against the close */
    volatile uint32_t* target; /* the stream's gain (float bits); NULL once closed */
} ioq_evol;

/* the gain now; -1 unreadable */
static float evol_read(ioq_evol* e) {
    const int hw_vol = (e->hw & ENDPOINT_HARDWARE_SUPPORT_VOLUME) != 0, hw_mute = (e->hw & ENDPOINT_HARDWARE_SUPPORT_MUTE) != 0;
    float db = 0, scalar = 0;
    BOOL mute = FALSE;
    if (!hw_vol && (FAILED(IAudioEndpointVolume_GetMasterVolumeLevel(e->v, &db)) || FAILED(IAudioEndpointVolume_GetMasterVolumeLevelScalar(e->v, &scalar))))
        return -1.0f;
    if (!hw_mute && FAILED(IAudioEndpointVolume_GetMute(e->v, &mute))) return -1.0f;
    return ioq_p_endpoint_gain(db, scalar, mute != FALSE, hw_vol, hw_mute);
}

/* the gain into the stream's, unless it is closed (unreadable: silent rather than loud); read and
 * stored under the lock, so a store is never older than the one before it (the open's catch-up
 * against a notification, two notifications), and once closed nothing reads the endpoint */
static void evol_store(ioq_evol* e) {
    AcquireSRWLockExclusive(&e->lock);
    if (e->target) {
        const float g = evol_read(e);
        ioq_stf(e->target, g < 0 ? 0.0f : g);
    }
    ReleaseSRWLockExclusive(&e->lock);
}

static HRESULT STDMETHODCALLTYPE ev_qi(IAudioEndpointVolumeCallback* t, REFIID iid, void** out) {
    if (IsEqualIID(iid, &ioq_IID_IUnknown) || IsEqualIID(iid, &ioq_IID_IAudioEndpointVolumeCallback)) {
        *out = t;
        InterlockedIncrement(&((ioq_evol*)t)->ref);
        return S_OK;
    }
    *out = NULL;
    return E_NOINTERFACE;
}
static ULONG STDMETHODCALLTYPE ev_addref(IAudioEndpointVolumeCallback* t) { return (ULONG)InterlockedIncrement(&((ioq_evol*)t)->ref); }
static ULONG STDMETHODCALLTYPE ev_release(IAudioEndpointVolumeCallback* t) {
    ioq_evol* e = (ioq_evol*)t;
    const LONG r = InterlockedDecrement(&e->ref);
    if (r == 0) {
        IAudioEndpointVolume_Release(e->v);
        free(e);
    }
    return (ULONG)r;
}
static HRESULT STDMETHODCALLTYPE ev_notify(IAudioEndpointVolumeCallback* t, PAUDIO_VOLUME_NOTIFICATION_DATA d) {
    (void)d; /* (its scalar and mute; the gain also needs the level in dB) */
    evol_store((ioq_evol*)t);
    return S_OK;
}
static IAudioEndpointVolumeCallbackVtbl ev_vtbl = {ev_qi, ev_addref, ev_release, ev_notify};

void* ioq_p_endpoint_volume_open(const void* wasapi_id, volatile uint32_t* gain) {
    IMMDevice* dev = get_device((const wchar_t*)wasapi_id, eRender);
    IAudioEndpointVolume* v = NULL;
    if (!dev) return NULL;
    const HRESULT hr = IMMDevice_Activate(dev, &ioq_IID_IAudioEndpointVolume, CLSCTX_ALL, NULL, (void**)&v);
    IMMDevice_Release(dev);
    if (FAILED(hr) || !v) return NULL;
    ioq_evol* e = (ioq_evol*)calloc(1, sizeof(ioq_evol));
    if (!e) {
        IAudioEndpointVolume_Release(v);
        return NULL;
    }
    e->vt = &ev_vtbl;
    e->ref = 1;
    e->v = v;
    InitializeSRWLock(&e->lock);
    if (FAILED(IAudioEndpointVolume_QueryHardwareSupport(v, &e->hw))) e->hw = 0;
    const float g = evol_read(e);
    if (g < 0 || FAILED(IAudioEndpointVolume_RegisterControlChangeNotify(v, (IAudioEndpointVolumeCallback*)e))) {
        ev_release((IAudioEndpointVolumeCallback*)e);
        return NULL;
    }
    ioq_stf(gain, g);
    AcquireSRWLockExclusive(&e->lock);
    e->target = gain;
    ReleaseSRWLockExclusive(&e->lock);
    evol_store(e); /* (a change between the read and the registration) */
    return e;
}

void ioq_p_endpoint_volume_close(void* h) {
    ioq_evol* e = (ioq_evol*)h;
    if (!e) return;
    AcquireSRWLockExclusive(&e->lock);
    e->target = NULL; /* (a notification still on its way stores nothing) */
    ReleaseSRWLockExclusive(&e->lock);
    IAudioEndpointVolume_UnregisterControlChangeNotify(e->v, (IAudioEndpointVolumeCallback*)e);
    ev_release((IAudioEndpointVolumeCallback*)e);
}

static wchar_t* widen(const char* s) {
    int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, NULL, 0);
    if (n <= 0) return NULL;
    wchar_t* w = (wchar_t*)malloc(sizeof(wchar_t) * (size_t)n);
    if (w && MultiByteToWideChar(CP_UTF8, 0, s, -1, w, n) <= 0) {
        free(w);
        return NULL;
    }
    return w;
}

int ioq_p_output_sessions_active(const char* endpoint_id) {
    int out = -1;
    IMMDevice* dev = NULL;
    IAudioSessionManager2* mgr = NULL;
    IAudioSessionEnumerator* list = NULL;
    wchar_t* wid = endpoint_id && endpoint_id[0] ? widen(endpoint_id) : NULL;
    dev = get_device(wid, eRender);
    if (!dev) goto done;
    if (FAILED(IMMDevice_Activate(dev, &ioq_IID_IAudioSessionManager2, CLSCTX_ALL, NULL, (void**)&mgr))) goto done;
    if (FAILED(IAudioSessionManager2_GetSessionEnumerator(mgr, &list))) goto done;
    int n = 0;
    if (FAILED(IAudioSessionEnumerator_GetCount(list, &n))) goto done;
    out = 0;
    DWORD me = GetCurrentProcessId();
    for (int i = 0; i < n; i++) {
        IAudioSessionControl* s = NULL;
        IAudioSessionControl2* s2 = NULL;
        if (FAILED(IAudioSessionEnumerator_GetSession(list, i, &s)) || !s) continue;
        AudioSessionState state = AudioSessionStateInactive;
        DWORD pid = 0;
        if (SUCCEEDED(IAudioSessionControl_GetState(s, &state)) && state == AudioSessionStateActive &&
            SUCCEEDED(IAudioSessionControl_QueryInterface(s, &ioq_IID_IAudioSessionControl2, (void**)&s2)) && s2) {
            /* pid 0: the system sounds session, always there */
            if (SUCCEEDED(IAudioSessionControl2_GetProcessId(s2, &pid)) && pid != me && pid != 0) out++;
            IAudioSessionControl2_Release(s2);
        }
        IAudioSessionControl_Release(s);
    }
done:
    if (list) IAudioSessionEnumerator_Release(list);
    if (mgr) IAudioSessionManager2_Release(mgr);
    if (dev) IMMDevice_Release(dev);
    free(wid);
    return out;
}

uint32_t ioq_p_thread_id(void) { return (uint32_t)GetCurrentThreadId(); }

/* avrt.dll and winmm.dll are loaded when first needed (no import libraries, no load-time failure
 * on a system without them) */
typedef HANDLE(WINAPI* pf_AvSetMmThreadCharacteristicsW)(LPCWSTR, LPDWORD);
typedef BOOL(WINAPI* pf_AvSetMmThreadPriority)(HANDLE, int);
typedef UINT(WINAPI* pf_timePeriod)(UINT);
#define IOQ_AVRT_PRIORITY_NORMAL 0
#define IOQ_AVRT_PRIORITY_CRITICAL 2

static HMODULE avrt(void) {
    static HMODULE h;
    static int tried;
    if (!tried) {
        tried = 1;
        h = LoadLibraryW(L"avrt.dll");
    }
    return h;
}

int ioq_p_rt_device_thread(void* mmcss_handle) {
    int flags = 0;
    HMODULE a = avrt();
    if (a) {
        pf_AvSetMmThreadCharacteristicsW reg = (pf_AvSetMmThreadCharacteristicsW)(void*)GetProcAddress(a, "AvSetMmThreadCharacteristicsW");
        pf_AvSetMmThreadPriority prio = (pf_AvSetMmThreadPriority)(void*)GetProcAddress(a, "AvSetMmThreadPriority");
        HANDLE h = (HANDLE)mmcss_handle;
        if (!h && reg) {
            /* miniaudio registers the thread itself (wasapi.usage = pro_audio); only when that failed */
            DWORD idx = 0;
            h = reg(L"Pro Audio", &idx);
        }
        if (h) {
            flags |= IOQ_RT_MMCSS;
            if (prio && prio(h, IOQ_AVRT_PRIORITY_CRITICAL)) flags |= IOQ_RT_CRITICAL;
        }
    }
    if (GetThreadPriority(GetCurrentThread()) == THREAD_PRIORITY_TIME_CRITICAL) flags |= IOQ_RT_TIME_CRITICAL;
    return flags;
}

int ioq_p_rt_service_thread(void) {
    HMODULE a = avrt();
    if (!a) return 0;
    pf_AvSetMmThreadCharacteristicsW reg = (pf_AvSetMmThreadCharacteristicsW)(void*)GetProcAddress(a, "AvSetMmThreadCharacteristicsW");
    pf_AvSetMmThreadPriority prio = (pf_AvSetMmThreadPriority)(void*)GetProcAddress(a, "AvSetMmThreadPriority");
    if (!reg) return 0;
    DWORD idx = 0;
    HANDLE h = reg(L"Pro Audio", &idx);
    if (!h) return 0;
    if (prio) prio(h, IOQ_AVRT_PRIORITY_NORMAL);
    return IOQ_RT_MMCSS; /* reverted when the thread ends */
}

int ioq_p_timer_1ms(int on) {
    static HMODULE w;
    static int held;
    if (!w) w = LoadLibraryW(L"winmm.dll");
    if (!w) return 0;
    if (on && !held) {
        pf_timePeriod begin = (pf_timePeriod)(void*)GetProcAddress(w, "timeBeginPeriod");
        if (begin && begin(1) == 0) held = 1;
    } else if (!on && held) {
        pf_timePeriod end = (pf_timePeriod)(void*)GetProcAddress(w, "timeEndPeriod");
        if (end) end(1);
        held = 0;
    }
    return held;
}

int ioq_p_power_throttling_off(void) {
    /* SetProcessInformation(ProcessPowerThrottling): Windows 10 1709+; looked up so older systems load */
    typedef struct {
        ULONG Version, ControlMask, StateMask;
    } throttle_state;
    typedef BOOL(WINAPI * pf_spi)(HANDLE, int, LPVOID, DWORD);
    pf_spi spi = (pf_spi)(void*)GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "SetProcessInformation");
    if (!spi) return 0;
    throttle_state s;
    s.Version = 1;             /* PROCESS_POWER_THROTTLING_CURRENT_VERSION */
    s.ControlMask = 0x1 | 0x4; /* EXECUTION_SPEED | IGNORE_TIMER_RESOLUTION */
    s.StateMask = 0;           /* both off: never throttled */
    if (spi(GetCurrentProcess(), 4 /* ProcessPowerThrottling */, &s, sizeof(s))) return 1;
    s.ControlMask = 0x1; /* before Windows 11: execution speed only */
    return spi(GetCurrentProcess(), 4, &s, sizeof(s)) ? 1 : 0;
}

static void wide_to_utf8(const wchar_t* wide, char* out, int size) {
    if (size <= 0) return;
    out[0] = 0;
    if (!wide) return;
    int n = WideCharToMultiByte(CP_UTF8, 0, wide, -1, out, size, NULL, NULL);
    if (n <= 0) out[0] = 0;
    out[size - 1] = 0;
}

void ioq_p_id_text(const void* native_id, char* out, int size) { wide_to_utf8((const wchar_t*)native_id, out, size); }

typedef struct {
    void (*fn)(void*);
    void* arg;
} tramp;

static DWORD WINAPI thread_main(LPVOID p) {
    tramp t = *(tramp*)p;
    free(p);
    t.fn(t.arg);
    return 0;
}

ioq_thread ioq_p_thread_start(void (*fn)(void*), void* arg) {
    tramp* t = (tramp*)malloc(sizeof(tramp));
    if (!t) return NULL;
    t->fn = fn;
    t->arg = arg;
    HANDLE h = CreateThread(NULL, 0, thread_main, t, 0, NULL);
    if (!h) free(t);
    return (ioq_thread)h;
}

void ioq_p_thread_join(ioq_thread t) {
    if (!t) return;
    WaitForSingleObject((HANDLE)t, INFINITE);
    CloseHandle((HANDLE)t);
}

_Static_assert(sizeof(ioq_lock) == sizeof(SRWLOCK), "ioq_lock holds an SRWLOCK");
void ioq_p_lock(ioq_lock* l) { AcquireSRWLockExclusive((PSRWLOCK)l); }
void ioq_p_unlock(ioq_lock* l) { ReleaseSRWLockExclusive((PSRWLOCK)l); }

void* ioq_p_signal_new(void) { return CreateEventW(NULL, FALSE, FALSE, NULL); }
void ioq_p_signal_set(void* s) { SetEvent((HANDLE)s); }
void ioq_p_signal_wait(void* s, int ms) { WaitForSingleObject((HANDLE)s, ms < 0 ? INFINITE : (DWORD)ms); }

/* the USB IDs in a device instance id ("USB\VID_F055&PID_57C0\...", upper case) */
static void usb_ids(const char* did, int32_t* vid, int32_t* pid) {
    const char* v = strstr(did, "VID_");
    const char* p = strstr(did, "PID_");
    int32_t x = 0, y = 0;
    if (v && p && hex4(v + 4, &x) && hex4(p + 4, &y)) {
        *vid = x;
        *pid = y;
    }
}

/* a Bluetooth endpoint by its devnode's enumerator (PKEY_Device_EnumeratorName) and the device
 * interface path of the kernel streaming filter it is connected to ("\\?\bthenum#...",
 * "\\?\bthledevice#..."): the bus drivers' names */
static int bluetooth_by_topology(const wchar_t* id, int capture) {
    static const PROPERTYKEY kEnumeratorName = {{0xa45c254e, 0xdf1c, 0x4efd, {0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0}}, 24};
    IMMDevice* dev = get_device(id, capture ? eCapture : eRender);
    if (!dev) return 0;
    wchar_t text[1024];
    text[0] = 0;
    IPropertyStore* ps = NULL;
    if (SUCCEEDED(IMMDevice_OpenPropertyStore(dev, STGM_READ, &ps)) && ps) {
        PROPVARIANT v;
        PropVariantInit(&v);
        if (SUCCEEDED(IPropertyStore_GetValue(ps, &kEnumeratorName, &v)) && v.vt == VT_LPWSTR) wcsncat_s(text, 1024, v.pwszVal, _TRUNCATE);
        PropVariantClear(&v);
        IPropertyStore_Release(ps);
    }
    wcsncat_s(text, 1024, L"|", _TRUNCATE);
    IDeviceTopology* top = NULL;
    if (SUCCEEDED(IMMDevice_Activate(dev, &ioq_IID_IDeviceTopology, CLSCTX_ALL, NULL, (void**)&top)) && top) {
        IConnector* c = NULL;
        if (SUCCEEDED(IDeviceTopology_GetConnector(top, 0, &c)) && c) {
            LPWSTR to = NULL;
            if (SUCCEEDED(IConnector_GetDeviceIdConnectedTo(c, &to)) && to) wcsncat_s(text, 1024, to, _TRUNCATE);
            CoTaskMemFree(to);
            IConnector_Release(c);
        }
        IDeviceTopology_Release(top);
    }
    IMMDevice_Release(dev);
    char u[2048];
    wide_to_utf8(text, u, (int)sizeof(u));
    return ioq_bus_from_text(u) == IOQ_BUS_BLUETOOTH;
}

/* the endpoint's form factor (PKEY_AudioEndpoint_FormFactor, EndpointFormFactor), -1 unknown */
#define IOQ_FORM_DIGITAL_DISPLAY 9 /* DigitalAudioDisplayDevice: an HDMI or DisplayPort display */
static int form_factor(const wchar_t* id, int capture) {
    static const PROPERTYKEY kFormFactor = {{0x1da5d803, 0xd492, 0x4edd, {0x8c, 0x23, 0xe0, 0xc0, 0xff, 0xee, 0x7f, 0x0e}}, 0};
    IMMDevice* dev = get_device(id, capture ? eCapture : eRender);
    if (!dev) return -1;
    int ff = -1;
    IPropertyStore* ps = NULL;
    if (SUCCEEDED(IMMDevice_OpenPropertyStore(dev, STGM_READ, &ps)) && ps) {
        PROPVARIANT v;
        PropVariantInit(&v);
        if (SUCCEEDED(IPropertyStore_GetValue(ps, &kFormFactor, &v)) && v.vt == VT_UI4) ff = (int)v.ulVal;
        PropVariantClear(&v);
        IPropertyStore_Release(ps);
    }
    IMMDevice_Release(dev);
    return ff;
}

/* the bus a device node's instance id names (upper case): its bus driver's (ioq_bus_from_text:
 * BTHENUM, BTHHFENUM, BTHLEDevice / BTHLE, USB\, HDAUDIO, INTELAUDIO), else a virtual or PCI one */
static int bus_of_node(const char* did) {
    char t[MAX_DEVICE_ID_LEN + 2];
    snprintf(t, sizeof(t), "|%s", did);
    const int bus = ioq_bus_from_text(t);
    if (bus != IOQ_BUS_UNKNOWN) return bus;
    if (strncmp(did, "ROOT\\", 5) == 0 || strncmp(did, "SWD\\DRIVERENUM", 14) == 0) return IOQ_BUS_VIRTUAL;
    if (strncmp(did, "PCI\\", 4) == 0) return IOQ_BUS_PCI;
    return IOQ_BUS_UNKNOWN;
}

/* Walks up from the endpoint's device node: the first bus it hangs on says how it is connected (an
 * A2DP or hands-free endpoint under BTHENUM / BTHHFENUM, a Bluetooth LE Audio one under BTHLEDevice
 * / BTHLE, a USB DAC under USB\, onboard codecs under HDAUDIO or INTELAUDIO, and a graphics card's
 * under PCI); USB IDs from any node on the way. Where the tree says nothing, a Bluetooth endpoint is
 * told by its topology. An HDMI or DisplayPort output (a codec function under HDAUDIO, INTELAUDIO
 * or a graphics card) is told by its form factor, a digital display. (The name is not needed. On
 * the service thread: COM is there.) */
int ioq_p_bus(const void* native_id, const char* name, int capture, int32_t* vid, int32_t* pid) {
    (void)name;
    const wchar_t* id = (const wchar_t*)native_id;
    wchar_t inst[400];
    DEVINST dn;
    int bus = IOQ_BUS_UNKNOWN;
    *vid = *pid = 0;
    if (!id || !id[0] || wcslen(id) > 300) return IOQ_BUS_UNKNOWN;
    wcscpy_s(inst, 400, L"SWD\\MMDEVAPI\\");
    wcscat_s(inst, 400, id);
    if (CM_Locate_DevNodeW(&dn, inst, CM_LOCATE_DEVNODE_NORMAL) == CR_SUCCESS) {
        for (int depth = 0; depth < 8; depth++) {
            wchar_t wdid[MAX_DEVICE_ID_LEN];
            if (depth > 0 && CM_Get_Device_IDW(dn, wdid, MAX_DEVICE_ID_LEN, 0) == CR_SUCCESS) {
                char did[MAX_DEVICE_ID_LEN];
                _wcsupr_s(wdid, MAX_DEVICE_ID_LEN);
                wide_to_utf8(wdid, did, (int)sizeof(did));
                if (!*vid) usb_ids(did, vid, pid);
                if (bus == IOQ_BUS_UNKNOWN) bus = bus_of_node(did);
            }
            DEVINST parent;
            if (CM_Get_Parent(&parent, dn, 0) != CR_SUCCESS) break;
            dn = parent;
        }
    }
    if ((bus == IOQ_BUS_UNKNOWN || bus == IOQ_BUS_VIRTUAL) && bluetooth_by_topology(id, capture)) bus = IOQ_BUS_BLUETOOTH;
    if ((bus == IOQ_BUS_BUILTIN || bus == IOQ_BUS_PCI || bus == IOQ_BUS_UNKNOWN) && form_factor(id, capture) == IOQ_FORM_DIGITAL_DISPLAY) bus = IOQ_BUS_HDMI;
    if (bus != IOQ_BUS_USB) *vid = *pid = 0; /* (a Bluetooth device's would be its radio's) */
    return bus;
}

/* the defaults' changes, the devices that come and go: an IMMNotificationClient in C */
typedef struct {
    IMMNotificationClientVtbl* vt;
    volatile LONG ref;
    volatile uint32_t* gens;
    void* wake;
    IMMDeviceEnumerator* en;
} ioq_watch;

static void w_count(IMMNotificationClient* t, int which) {
    ioq_watch* w = (ioq_watch*)t;
    ioq_inc(w->gens + which);
    ioq_p_signal_set(w->wake);
}

static HRESULT STDMETHODCALLTYPE w_qi(IMMNotificationClient* t, REFIID iid, void** out) {
    if (IsEqualIID(iid, &ioq_IID_IUnknown) || IsEqualIID(iid, &ioq_IID_IMMNotificationClient)) {
        *out = t;
        InterlockedIncrement(&((ioq_watch*)t)->ref);
        return S_OK;
    }
    *out = NULL;
    return E_NOINTERFACE;
}
static ULONG STDMETHODCALLTYPE w_addref(IMMNotificationClient* t) { return (ULONG)InterlockedIncrement(&((ioq_watch*)t)->ref); }
static ULONG STDMETHODCALLTYPE w_release(IMMNotificationClient* t) {
    LONG r = InterlockedDecrement(&((ioq_watch*)t)->ref);
    if (r == 0) free(t);
    return (ULONG)r;
}
/* (the console role's: miniaudio's default, and the one a stream on "" follows) */
static HRESULT STDMETHODCALLTYPE w_default(IMMNotificationClient* t, EDataFlow flow, ERole role, LPCWSTR id) {
    (void)id;
    if (role == eConsole && (flow == eRender || flow == eCapture)) w_count(t, flow == eRender ? 0 : 1);
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE w_state(IMMNotificationClient* t, LPCWSTR id, DWORD s) {
    (void)id;
    (void)s;
    w_count(t, 2);
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE w_added(IMMNotificationClient* t, LPCWSTR id) {
    (void)id;
    w_count(t, 2);
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE w_prop(IMMNotificationClient* t, LPCWSTR id, const PROPERTYKEY k) {
    (void)t;
    (void)id;
    (void)k;
    return S_OK;
}
static IMMNotificationClientVtbl w_vtbl = {w_qi, w_addref, w_release, w_state, w_added, w_added, w_default, w_prop};

void* ioq_p_default_watch_start(volatile uint32_t* gens, void* wake) {
    ioq_watch* w = (ioq_watch*)calloc(1, sizeof(ioq_watch));
    if (!w) return NULL;
    w->vt = &w_vtbl;
    w->ref = 1;
    w->gens = gens;
    w->wake = wake;
    if (FAILED(CoCreateInstance(&ioq_CLSID_MMDeviceEnumerator, NULL, CLSCTX_ALL, &ioq_IID_IMMDeviceEnumerator, (void**)&w->en)) ||
        FAILED(IMMDeviceEnumerator_RegisterEndpointNotificationCallback(w->en, (IMMNotificationClient*)w))) {
        if (w->en) IMMDeviceEnumerator_Release(w->en);
        free(w);
        return NULL;
    }
    return w;
}

void ioq_p_default_watch_stop(void* h) {
    ioq_watch* w = (ioq_watch*)h;
    if (!w) return;
    IMMDeviceEnumerator* en = w->en;
    IMMDeviceEnumerator_UnregisterEndpointNotificationCallback(en, (IMMNotificationClient*)w);
    IMMDeviceEnumerator_Release(en);
    w_release((IMMNotificationClient*)w);
}

int ioq_p_mic_status(void) { return -1; }
void ioq_p_mic_request(void) {}

/* ======================================================================== POSIX */
#else
#include <pthread.h>
#include <time.h>
#include <unistd.h>

#if defined(__APPLE__)
/* mach_absolute_time (CLOCK_UPTIME_RAW): the clock of Core Audio's and CoreMIDI's host times, so a
 * device's own timestamps convert exactly (ioq_p_device_time_us) */
#include <mach/mach_time.h>
#define IOQ_MONO CLOCK_UPTIME_RAW
#else
#define IOQ_MONO CLOCK_MONOTONIC
#endif

int64_t ioq_clock_ns(void) {
    struct timespec ts;
    clock_gettime(IOQ_MONO, &ts);
    return (int64_t)ts.tv_sec * 1000000000 + (int64_t)ts.tv_nsec;
}

#if defined(__APPLE__)
/* (the device threads and CoreMIDI's call it first, at once: one initialisation) */
static mach_timebase_info_data_t g_tb;
static pthread_once_t g_tb_once = PTHREAD_ONCE_INIT;
static void tb_init(void) { mach_timebase_info(&g_tb); }
#endif

uint64_t ioq_p_device_time_us(uint64_t t) {
#if defined(__APPLE__)
    pthread_once(&g_tb_once, tb_init);
    return (uint64_t)((double)t * g_tb.numer / g_tb.denom / 1000.0);
#else
    return t / 1000u;
#endif
}

uint32_t ioq_thread_cpu_us(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts) != 0) return 0;
    return (uint32_t)((uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u);
}

int ioq_p_com_init(void) { return 0; }
void ioq_p_com_done(int c) { (void)c; }

void* ioq_p_wasapi_clock_open(void* audio_client) {
    (void)audio_client;
    return NULL;
}
int ioq_p_wasapi_clock_read(void* clock, double rate, int64_t* pos_frames, int64_t* t_us) {
    (void)clock;
    (void)rate;
    (void)pos_frames;
    (void)t_us;
    return 0;
}
void ioq_p_wasapi_clock_close(void* clock) { (void)clock; }
void* ioq_p_endpoint_volume_open(const void* wasapi_id, volatile uint32_t* gain) {
    (void)wasapi_id;
    (void)gain;
    return NULL;
}
void ioq_p_endpoint_volume_close(void* h) { (void)h; }
int ioq_p_output_sessions_active(const char* endpoint_id) {
    (void)endpoint_id;
    return -1;
}

void ioq_sleep_ms(int ms) {
    struct timespec ts;
    if (ms < 0) ms = 0;
    ts.tv_sec = ms / 1000;
    ts.tv_nsec = (long)(ms % 1000) * 1000000L;
    nanosleep(&ts, NULL);
}

typedef struct {
    void (*fn)(void*);
    void* arg;
} tramp;

static void* thread_main(void* p) {
    tramp t = *(tramp*)p;
    free(p);
    t.fn(t.arg);
    return NULL;
}

ioq_thread ioq_p_thread_start(void (*fn)(void*), void* arg) {
    pthread_t* th = (pthread_t*)malloc(sizeof(pthread_t));
    tramp* t = (tramp*)malloc(sizeof(tramp));
    if (!th || !t) {
        free(th);
        free(t);
        return NULL;
    }
    t->fn = fn;
    t->arg = arg;
    if (pthread_create(th, NULL, thread_main, t) != 0) {
        free(th);
        free(t);
        return NULL;
    }
    return (ioq_thread)th;
}

void ioq_p_thread_join(ioq_thread t) {
    if (!t) return;
    pthread_join(*(pthread_t*)t, NULL);
    free(t);
}

void ioq_p_lock(ioq_lock* l) { pthread_mutex_lock(l); }
void ioq_p_unlock(ioq_lock* l) { pthread_mutex_unlock(l); }

typedef struct {
    pthread_mutex_t m;
    pthread_cond_t c;
    int set;
} ioq_sig;

void* ioq_p_signal_new(void) {
    ioq_sig* s = (ioq_sig*)calloc(1, sizeof(ioq_sig));
    if (!s) return NULL;
    pthread_mutex_init(&s->m, NULL);
#if defined(__APPLE__)
    pthread_cond_init(&s->c, NULL); /* (its timed waits are relative: pthread_cond_timedwait_relative_np) */
#else
    pthread_condattr_t a;
    pthread_condattr_init(&a);
    pthread_condattr_setclock(&a, CLOCK_MONOTONIC);
    pthread_cond_init(&s->c, &a);
    pthread_condattr_destroy(&a);
#endif
    return s;
}

void ioq_p_signal_set(void* h) {
    ioq_sig* s = (ioq_sig*)h;
    pthread_mutex_lock(&s->m);
    s->set = 1;
    pthread_cond_signal(&s->c);
    pthread_mutex_unlock(&s->m);
}

void ioq_p_signal_wait(void* h, int ms) {
    ioq_sig* s = (ioq_sig*)h;
    pthread_mutex_lock(&s->m);
    if (ms < 0) {
        while (!s->set) pthread_cond_wait(&s->c, &s->m);
    } else {
        /* on the monotonic clock (ioq_clock_ns): a step of the wall clock neither stretches nor
           cuts the wait */
        const int64_t until = ioq_clock_ns() + (int64_t)ms * 1000000;
        for (int64_t left; !s->set && (left = until - ioq_clock_ns()) > 0;) {
#if defined(__APPLE__)
            struct timespec rel = {(time_t)(left / 1000000000), (long)(left % 1000000000)};
            pthread_cond_timedwait_relative_np(&s->c, &s->m, &rel);
#else
            struct timespec t;
            clock_gettime(CLOCK_MONOTONIC, &t);
            const int64_t ns = (int64_t)t.tv_nsec + left % 1000000000;
            t.tv_sec += (time_t)(left / 1000000000 + ns / 1000000000);
            t.tv_nsec = (long)(ns % 1000000000);
            pthread_cond_timedwait(&s->c, &s->m, &t);
#endif
        }
    }
    s->set = 0;
    pthread_mutex_unlock(&s->m);
}


uint32_t ioq_p_thread_id(void) { return (uint32_t)(uintptr_t)pthread_self(); }

#if defined(__APPLE__)
void ioq_p_id_text(const void* native_id, char* out, int size) {
    if (size <= 0) return;
    snprintf(out, (size_t)size, "%s", (const char*)native_id);
}
#else
/* /proc/asound/card<N>/id: the card's own name for itself ("PCH", "Device", "Device_1") */
static int proc_card_id(int card, char* out, int size) {
    char path[64];
    snprintf(path, sizeof(path), "/proc/asound/card%d/id", card);
    FILE* f = fopen(path, "r");
    if (!f) return 0;
    const int ok = fgets(out, size, f) != NULL;
    fclose(f);
    if (!ok) return 0;
    out[strcspn(out, "\r\n")] = 0;
    return out[0] != 0;
}

void ioq_p_id_text(const void* native_id, char* out, int size) { ioq_p_alsa_stable_id((const char*)native_id, proc_card_id, out, size); }
#endif

/* Core Audio's HAL IO thread is real time already (time-constraint policy); ALSA's thread runs at
 * the priority miniaudio gives it */
int ioq_p_rt_device_thread(void* mmcss_handle) {
    (void)mmcss_handle;
#if defined(__APPLE__)
    return IOQ_RT_HAL;
#else
    return 0;
#endif
}
int ioq_p_rt_service_thread(void) { return 0; }
int ioq_p_timer_1ms(int on) {
    (void)on;
    return 0;
}
int ioq_p_power_throttling_off(void) { return 0; }

#if defined(__APPLE__)
#include <CoreAudio/CoreAudio.h>
#include <CoreFoundation/CoreFoundation.h>
#include <objc/message.h>
#include <objc/runtime.h>

static AudioObjectID device_for_uid(const char* uid) {
    AudioObjectID dev = kAudioObjectUnknown;
    if (!uid || !uid[0]) return dev;
    CFStringRef cfuid = CFStringCreateWithCString(NULL, uid, kCFStringEncodingUTF8);
    if (!cfuid) return dev;
    AudioValueTranslation t;
    t.mInputData = &cfuid;
    t.mInputDataSize = sizeof(CFStringRef);
    t.mOutputData = &dev;
    t.mOutputDataSize = sizeof(dev);
    AudioObjectPropertyAddress a = {kAudioHardwarePropertyDeviceForUID, kAudioObjectPropertyScopeGlobal, 0};
    UInt32 size = sizeof(t);
    if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &a, 0, NULL, &size, &t) != noErr) dev = kAudioObjectUnknown;
    CFRelease(cfuid);
    return dev;
}

/* USB audio devices carry their IDs in the model UID ("<product>:<vid>:<pid>", hex) */
static void usb_ids_model(AudioObjectID dev, const char* uid, int32_t* vid, int32_t* pid) {
    char buf[512];
    buf[0] = 0;
    CFStringRef model = NULL;
    AudioObjectPropertyAddress m = {kAudioDevicePropertyModelUID, kAudioObjectPropertyScopeGlobal, 0};
    UInt32 size = sizeof(model);
    if (AudioObjectGetPropertyData(dev, &m, 0, NULL, &size, &model) == noErr && model) {
        CFStringGetCString(model, buf, sizeof(buf), kCFStringEncodingUTF8);
        CFRelease(model);
    }
    const char* srcs[2] = {buf, uid};
    for (int k = 0; k < 2; k++) {
        const char* s = srcs[k];
        if (!s) continue;
        /* the last two ":xxxx" fields */
        const char* last = strrchr(s, ':');
        if (!last || last == s) continue;
        const char* prev = last - 1;
        while (prev > s && *prev != ':') prev--;
        if (*prev != ':') continue;
        int32_t v = 0, p = 0;
        if (last - prev - 1 == 4 && strlen(last + 1) >= 4 && hex4(prev + 1, &v) && hex4(last + 1, &p)) {
            *vid = v;
            *pid = p;
            return;
        }
    }
}

int ioq_p_bus(const void* native_id, const char* name, int capture, int32_t* vid, int32_t* pid) {
    (void)name;
    (void)capture;
    const char* uid = (const char*)native_id;
    *vid = *pid = 0;
    AudioObjectID dev = device_for_uid(uid);
    if (dev == kAudioObjectUnknown) return IOQ_BUS_UNKNOWN;
    UInt32 tt = 0, size = sizeof(tt);
    AudioObjectPropertyAddress a = {kAudioDevicePropertyTransportType, kAudioObjectPropertyScopeGlobal, 0};
    if (AudioObjectGetPropertyData(dev, &a, 0, NULL, &size, &tt) != noErr) return IOQ_BUS_UNKNOWN;
    switch (tt) {
        case kAudioDeviceTransportTypeBluetooth:
        case kAudioDeviceTransportTypeBluetoothLE: return IOQ_BUS_BLUETOOTH;
        case kAudioDeviceTransportTypeUSB: usb_ids_model(dev, uid, vid, pid); return IOQ_BUS_USB;
        case kAudioDeviceTransportTypeBuiltIn: return IOQ_BUS_BUILTIN;
        case kAudioDeviceTransportTypeHDMI:
        case kAudioDeviceTransportTypeDisplayPort: return IOQ_BUS_HDMI;
        case kAudioDeviceTransportTypeThunderbolt: return IOQ_BUS_THUNDERBOLT;
        case kAudioDeviceTransportTypePCI: return IOQ_BUS_PCI;
        case kAudioDeviceTransportTypeAggregate:
        case kAudioDeviceTransportTypeAutoAggregate:
        case kAudioDeviceTransportTypeVirtual:
        case kAudioDeviceTransportTypeAirPlay: return IOQ_BUS_VIRTUAL;
        default: return IOQ_BUS_UNKNOWN;
    }
}

static UInt32 ca_u32(AudioObjectID obj, AudioObjectPropertySelector sel, AudioObjectPropertyScope scope) {
    UInt32 v = 0, size = sizeof(v);
    AudioObjectPropertyAddress a = {sel, scope, 0};
    if (AudioObjectGetPropertyData(obj, &a, 0, NULL, &size, &v) != noErr) return 0;
    return v;
}

int ioq_p_ca_latency(uint32_t device_object_id, int input, int32_t* buffer_frames, int32_t* latency_frames) {
    *buffer_frames = 0;
    *latency_frames = 0;
    if (!device_object_id) return 0;
    AudioObjectPropertyScope scope = input ? kAudioObjectPropertyScopeInput : kAudioObjectPropertyScopeOutput;
    AudioObjectID dev = (AudioObjectID)device_object_id;
    UInt32 buf = ca_u32(dev, kAudioDevicePropertyBufferFrameSize, scope);
    UInt32 lat = ca_u32(dev, kAudioDevicePropertyLatency, scope) + ca_u32(dev, kAudioDevicePropertySafetyOffset, scope);
    /* the first stream's own latency */
    AudioObjectPropertyAddress sa = {kAudioDevicePropertyStreams, scope, 0};
    UInt32 size = 0;
    if (AudioObjectGetPropertyDataSize(dev, &sa, 0, NULL, &size) == noErr && size >= sizeof(AudioStreamID)) {
        AudioStreamID streams[16];
        if (size > sizeof(streams)) size = sizeof(streams);
        if (AudioObjectGetPropertyData(dev, &sa, 0, NULL, &size, streams) == noErr && size >= sizeof(AudioStreamID))
            lat += ca_u32(streams[0], kAudioStreamPropertyLatency, kAudioObjectPropertyScopeGlobal);
    }
    *buffer_frames = (int32_t)buf;
    *latency_frames = (int32_t)lat;
    return 1;
}

/* one listener per watched property: its count and the thread to wake */
typedef struct {
    volatile uint32_t* gen;
    void* wake;
} ioq_watched;

static OSStatus watch_changed(AudioObjectID obj, UInt32 n, const AudioObjectPropertyAddress* a, void* user) {
    (void)obj;
    (void)n;
    (void)a;
    const ioq_watched* w = (const ioq_watched*)user;
    ioq_inc(w->gen);
    ioq_p_signal_set(w->wake);
    return noErr;
}

/* gens[0], gens[1], gens[2] */
static const AudioObjectPropertyAddress kWatched[3] = {{kAudioHardwarePropertyDefaultOutputDevice, kAudioObjectPropertyScopeGlobal, 0},
                                                       {kAudioHardwarePropertyDefaultInputDevice, kAudioObjectPropertyScopeGlobal, 0},
                                                       {kAudioHardwarePropertyDevices, kAudioObjectPropertyScopeGlobal, 0}};

/* (static: one watch at a time, and a listener's call still on its way after the removal finds
   it, with a count and a signal that outlive every init) */
static ioq_watched g_watched[3];

static void watch_remove(int n) {
    for (int k = 0; k < n; k++) AudioObjectRemovePropertyListener(kAudioObjectSystemObject, &kWatched[k], watch_changed, &g_watched[k]);
}

void ioq_p_default_watch_stop(void* w) {
    if (w) watch_remove(3);
}

void* ioq_p_default_watch_start(volatile uint32_t* gens, void* wake) {
    for (int i = 0; i < 3; i++) {
        g_watched[i].gen = gens + i;
        g_watched[i].wake = wake;
        if (AudioObjectAddPropertyListener(kAudioObjectSystemObject, &kWatched[i], watch_changed, &g_watched[i]) != noErr) {
            watch_remove(i);
            return NULL;
        }
    }
    return g_watched;
}

/* AVCaptureDevice through the Objective-C runtime (this library is C). */
extern id const AVMediaTypeAudio;
static volatile uint32_t g_mic_answer = 0; /* 0 none yet, else status + 10 */

int ioq_p_mic_status(void) {
    Class c = (Class)objc_getClass("AVCaptureDevice");
    if (!c) return -1;
    uint32_t ans = ioq_ld(&g_mic_answer);
    SEL s = sel_registerName("authorizationStatusForMediaType:");
    long v = ((long (*)(id, SEL, id))objc_msgSend)((id)c, s, AVMediaTypeAudio);
    if (v == 0 && ans >= 10) return (int)ans - 10;
    return (int)v;
}

void ioq_p_mic_request(void) {
    Class c = (Class)objc_getClass("AVCaptureDevice");
    if (!c) return;
    SEL s = sel_registerName("requestAccessForMediaType:completionHandler:");
    void (^done)(BOOL) = ^(BOOL granted) {
      ioq_st(&g_mic_answer, granted ? 13u : 12u);
    };
    ((void (*)(id, SEL, id, void (^)(BOOL)))objc_msgSend)((id)c, s, AVMediaTypeAudio, done);
}

#else /* Linux and other POSIX */

/* the card number in an ALSA name ("hw:1,0", "plughw:CARD=1,DEV=0", "front:CARD=2"): -1 none */
static int alsa_card(const char* id) {
    const char* p = strstr(id, "CARD=");
    if (p) p += 5;
    else if ((p = strchr(id, ':')) != NULL) p += 1;
    if (!p || *p < '0' || *p > '9') return -1;
    return atoi(p);
}

int ioq_p_bus(const void* native_id, const char* name, int capture, int32_t* vid, int32_t* pid) {
    (void)capture;
    const char* alsa_id = (const char*)native_id;
    *vid = *pid = 0;
    char low[512];
    size_t i = 0;
    for (; name && name[i] && i < sizeof(low) - 1; i++) low[i] = (char)tolower((unsigned char)name[i]);
    low[i] = 0;
    if (strstr(low, "bluez") || ioq_bus_from_text(low) == IOQ_BUS_BLUETOOTH || ioq_bus_from_text(alsa_id) == IOQ_BUS_BLUETOOTH) return IOQ_BUS_BLUETOOTH;
    int card = alsa_id ? alsa_card(alsa_id) : -1;
    if (card < 0) return IOQ_BUS_UNKNOWN;
    char path[96], line[64];
    snprintf(path, sizeof(path), "/proc/asound/card%d/usbid", card);
    FILE* f = fopen(path, "r");
    if (f) {
        int32_t v = 0, p = 0;
        if (fgets(line, sizeof(line), f) && strlen(line) >= 9 && line[4] == ':' && hex4(line, &v) && hex4(line + 5, &p)) {
            *vid = v;
            *pid = p;
        }
        fclose(f);
        return IOQ_BUS_USB;
    }
    snprintf(path, sizeof(path), "/proc/asound/card%d/id", card);
    f = fopen(path, "r");
    if (f) {
        int bus = IOQ_BUS_UNKNOWN;
        if (fgets(line, sizeof(line), f)) {
            for (char* c = line; *c; c++) *c = (char)tolower((unsigned char)*c);
            if (strstr(line, "hdmi")) bus = IOQ_BUS_HDMI;
            else if (strncmp(line, "pch", 3) == 0 || strstr(line, "intel") || strstr(line, "generic")) bus = IOQ_BUS_BUILTIN;
            else if (strstr(line, "loopback") || strstr(line, "dummy")) bus = IOQ_BUS_VIRTUAL;
        }
        fclose(f);
        return bus;
    }
    return IOQ_BUS_UNKNOWN;
}

void* ioq_p_default_watch_start(volatile uint32_t* gens, void* wake) {
    (void)gens;
    (void)wake;
    return NULL;
}
void ioq_p_default_watch_stop(void* w) { (void)w; }

int ioq_p_mic_status(void) { return -1; }
void ioq_p_mic_request(void) {}
#endif
#endif

int64_t ioq_clock_us(void) { return ioq_clock_ns() / 1000; }
uint32_t ioq_now_us32(void) { return (uint32_t)ioq_clock_us(); }
