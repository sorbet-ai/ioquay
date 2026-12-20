// SPDX-FileCopyrightText: 2026 Sorbet AI
// SPDX-License-Identifier: Apache-2.0
//
// ioquay's MIDI 2.0 side on Windows: Windows MIDI Services (the in-box MIDI 2.0 service of
// Windows 11, midisrv, and its client SDK Windows.Devices.Midi2). UMP-native endpoints (MIDI 2.0
// devices) are listed next to WinMM's MIDI 1.0 inputs; their Universal MIDI Packets go from the
// service's callback thread, untouched, to the library's UMP delivery (the ump sink).
//
// The SDK's implementation (Windows.Devices.Midi2.dll) is app-local, next to the exe: C++/WinRT
// finds an activation factory there when the class is not registered (its reg-free fallback), and
// an in-box copy (once Windows ships one) is used when it is. Without the service or the DLL there
// is no MIDI 2.0 here (ioq_wms_init says why) and MIDI 1.0 goes through WinMM as before.
//
// Every SDK call runs on one thread of its own in the multi-threaded apartment (the caller may be
// an STA thread, e.g. Flutter's). That thread lives as long as the process: C++/WinRT caches the
// SDK's activation factories, which an apartment torn down and made again would leave dangling.

#include <windows.h>

#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Devices.Midi2.h>
#include <winrt/Windows.Devices.Midi2.Enumeration.h>
#include <winrt/Windows.Devices.Midi2.Enumeration.Legacy.h>

#include <condition_variable>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <thread>

extern "C" {
#include "midi_internal.h"
#include "platform.h"
#include "ioquay_util.h"
#include "ioquay_midi.h"
}

using namespace winrt;
using namespace winrt::Windows::Devices::Midi2;
using namespace winrt::Windows::Devices::Midi2::Enumeration;

namespace {

struct Worker {
    std::thread t;
    std::mutex m;
    std::condition_variable cv;
    std::deque<std::function<void()>> q;

    bool started = false;
    void start() {
        if (started) return;
        started = true;
        t = std::thread([this] {
            winrt::init_apartment(winrt::apartment_type::multi_threaded);
            for (;;) {
                std::function<void()> f;
                {
                    std::unique_lock<std::mutex> l(m);
                    cv.wait(l, [this] { return !q.empty(); });
                    f = std::move(q.front());
                    q.pop_front();
                }
                f();
            }
        });
        t.detach();
    }
    // runs f on the worker and waits for it
    void run(std::function<void()> f) {
        std::mutex dm;
        std::condition_variable dcv;
        bool done = false;
        {
            std::lock_guard<std::mutex> l(m);
            q.push_back([&] {
                f();
                std::lock_guard<std::mutex> l2(dm);
                done = true;
                dcv.notify_one();
            });
        }
        cv.notify_one();
        std::unique_lock<std::mutex> l(dm);
        dcv.wait(l, [&] { return done; });
    }
};

struct Conn {
    MidiEndpointConnection c{nullptr};
    winrt::event_token token{};
};

// never destroyed: its thread runs until the process ends
Worker& g_worker = *new Worker();
bool g_on = false;
// the service's timestamps: QPC ticks at this frequency (ioq_clock_us's clock)
uint64_t g_freq = 0;
// what the service said (ioq_wms_status): set on the worker, read on any thread
std::mutex g_why_m;
std::string g_why = "not started";
void set_why(std::string w) {
    std::lock_guard<std::mutex> l(g_why_m);
    g_why = std::move(w);
}
MidiSession g_session{nullptr};
Conn g_conn[IOQ_MIDI_MAX];
#ifdef IOQ_TESTING
int g_diagnostic = 0;
// the diagnostic loopback's sending side (ioq_test_ump_source)
MidiEndpointConnection g_test_out{nullptr};
#endif

std::string utf8(hstring const& s) {
    const int n = WideCharToMultiByte(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0, nullptr, nullptr);
    std::string out((size_t)(n > 0 ? n : 0), '\0');
    if (n > 0) WideCharToMultiByte(CP_UTF8, 0, s.c_str(), (int)s.size(), out.data(), n, nullptr, nullptr);
    return out;
}

hstring wide(const char* s) {
    const int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, nullptr, 0);
    std::wstring w((size_t)(n > 0 ? n - 1 : 0), L'\0');
    if (n > 1) MultiByteToWideChar(CP_UTF8, 0, s, -1, w.data(), n);
    return hstring(w);
}

const char* kPrefix = "ump:";

}  // namespace

// the SDK's DLL may sit next to this library rather than next to the exe (a test runner's):
// its folder joins the DLL search path that C++/WinRT's fallback uses
static void search_next_to_this_library(void) {
    static bool done = false;
    if (done) return;
    done = true;
    HMODULE self = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCWSTR)&search_next_to_this_library, &self)) return;
    wchar_t path[MAX_PATH];
    const DWORD n = GetModuleFileNameW(self, path, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return;
    wchar_t* slash = wcsrchr(path, L'\\');
    if (!slash) return;
    *slash = 0;
    AddDllDirectory(path);
}

extern "C" int ioq_wms_init(void) {
    if (g_on) return 1;
    search_next_to_this_library();
    g_worker.start();
    g_worker.run([] {
        try {
            g_session = MidiSession::Create(winrt::to_hstring(ioq_midi_internal_client()));
            g_freq = MidiClock::TimestampFrequency();
            g_on = g_session != nullptr;
            set_why(g_on ? "" : "Windows MIDI Services did not open a session");
        } catch (hresult_error const& e) {
            g_on = false;
            set_why("Windows MIDI Services is not available (" + utf8(e.message()) + ")");
        } catch (...) {
            g_on = false;
            set_why("Windows MIDI Services is not available");
        }
    });
    return g_on ? 1 : 0;
}

extern "C" void ioq_wms_status(char* out, int max) {
    if (!out || max <= 0) return;
    std::lock_guard<std::mutex> l(g_why_m);
    const size_t n = g_why.size() < (size_t)max - 1 ? g_why.size() : (size_t)max - 1;
    memcpy(out, g_why.data(), n);
    out[n] = 0;
}

extern "C" void ioq_wms_shutdown(void) {
    if (!g_on) return;
    g_worker.run([] {
        try {
            for (auto& k : g_conn) {
                if (k.c) {
                    k.c.MessageReceived(k.token);
                    g_session.DisconnectEndpointConnection(k.c.ConnectionId());
                    k.c = nullptr;
                }
            }
#ifdef IOQ_TESTING
            if (g_test_out) {
                g_session.DisconnectEndpointConnection(g_test_out.ConnectionId());
                g_test_out = nullptr;
            }
#endif
            g_session.Close();
        } catch (...) {
        }
        g_session = nullptr;
    });
    g_on = false;
    set_why("not started");
}

extern "C" int ioq_wms_enumerate(ioq_wms_endpoint* out, int max) {
    if (!g_on) return 0;
    int k = 0;
    g_worker.run([&] {
        try {
            auto f = MidiEndpointDeviceInformationFilters::StandardNativeUniversalMidiPacketFormat;
#ifdef IOQ_TESTING
            if (g_diagnostic) f = f | MidiEndpointDeviceInformationFilters::DiagnosticLoopback;
#endif
            for (auto const& e : MidiEndpointDeviceInformation::FindAll(MidiEndpointDeviceInformationSortOrder::Name, f)) {
                if (k >= max) break;
                // the diagnostic loopback's A side only sends into B: B is the input
                if (e.EndpointPurpose() == MidiEndpointDevicePurpose::DiagnosticLoopback && utf8(e.EndpointDeviceId()).find("loopback_b") == std::string::npos) {
                    continue;
                }
                const std::string id = kPrefix + utf8(e.EndpointDeviceId());
                const std::string name = utf8(e.Name());
                if (id.size() >= sizeof(out[k].id)) continue;
                strncpy(out[k].id, id.c_str(), sizeof(out[k].id) - 1);
                out[k].id[sizeof(out[k].id) - 1] = 0;
                strncpy(out[k].name, name.empty() ? "MIDI 2.0 endpoint" : name.c_str(), sizeof(out[k].name) - 1);
                out[k].name[sizeof(out[k].name) - 1] = 0;
                // the WinMM ports the service makes for this endpoint (the same device twice otherwise)
                out[k].midi1_count = 0;
                try {
                    for (auto const& p : winrt::Windows::Devices::Midi2::Enumeration::Legacy::MidiLegacyPortDeviceInformation::FindAllForAssociatedEndpoint(
                             e.EndpointDeviceId(), Midi1PortFlow::MidiMessageSource)) {
                        if (out[k].midi1_count >= IOQ_WMS_MIDI1_MAX) break;
                        const int j = out[k].midi1_count++;
                        out[k].midi1_number[j] = (int)p.Number();
                        const std::string pn = utf8(p.Name());
                        strncpy(out[k].midi1_name[j], pn.c_str(), sizeof(out[k].midi1_name[j]) - 1);
                        out[k].midi1_name[j][sizeof(out[k].midi1_name[j]) - 1] = 0;
                    }
                } catch (...) {
                }
                k++;
            }
        } catch (...) {
        }
    });
    return k;
}

extern "C" int ioq_wms_open(const char* id, int slot, uint32_t session, int32_t* hresult) {
    *hresult = 0;
    if (!g_on || slot < 0 || slot >= IOQ_MIDI_MAX || strncmp(id, kPrefix, strlen(kPrefix)) != 0) return IOQ_ERR_NOT_FOUND;
    int32_t r = IOQ_ERR_MIDI_OPEN;
    g_worker.run([&] {
        try {
            Conn& k = g_conn[slot];
            if (k.c) {
                k.c.MessageReceived(k.token);
                g_session.DisconnectEndpointConnection(k.c.ConnectionId());
                k.c = nullptr;
            }
            auto c = g_session.CreateEndpointConnection(wide(id + strlen(kPrefix)));
            if (!c) {
                r = IOQ_ERR_NOT_FOUND;
                return;
            }
            k.token = c.MessageReceived([slot, session](IMidiMessageReceivedEventSource const&, MidiMessageReceivedEventArgs const& args) {
                uint32_t w[4] = {0, 0, 0, 0};
                const uint8_t n = args.FillWords(w[0], w[1], w[2], w[3]);
                // when the service received it (its QPC timestamp), on ioq_clock_us
                const uint64_t ts = args.Timestamp();
                const int64_t t = ts && g_freq ? (int64_t)(ts / g_freq * 1000000u + ts % g_freq * 1000000u / g_freq) : (int64_t)ioq_clock_us();
                if (n > 0 && n <= 4) ioq_midi_deliver_ump(slot, session, w, n, t);
            });
            if (!c.Open()) {
                c.MessageReceived(k.token);
                g_session.DisconnectEndpointConnection(c.ConnectionId());
                return;
            }
            k.c = c;
            r = IOQ_OK;
        } catch (hresult_error const& e) {
            *hresult = (int32_t)e.code();
            r = IOQ_ERR_MIDI_OPEN;
        } catch (...) {
            r = IOQ_ERR_MIDI_OPEN;
        }
    });
    return r;
}

extern "C" void ioq_wms_close(int slot) {
    if (!g_on || slot < 0 || slot >= IOQ_MIDI_MAX) return;
    g_worker.run([slot] {
        try {
            Conn& k = g_conn[slot];
            if (!k.c) return;
            k.c.MessageReceived(k.token);
            g_session.DisconnectEndpointConnection(k.c.ConnectionId());
            k.c = nullptr;
        } catch (...) {
        }
    });
}

#ifdef IOQ_TESTING
extern "C" void ioq_wms_diagnostic(int on) { g_diagnostic = on; }

// the diagnostic loopback (Service Test Loopback A sends, B receives): the id of B as an input, and
// A opened to send
extern "C" int ioq_wms_test_source(char* id_out, int max) {
    if (!g_on) return IOQ_ERR_MIDI_SYSTEM;
    int32_t r = IOQ_ERR_NOT_FOUND;
    g_worker.run([&] {
        try {
            hstring a, b;
            for (auto const& e : MidiEndpointDeviceInformation::FindAll(MidiEndpointDeviceInformationSortOrder::Name, MidiEndpointDeviceInformationFilters::DiagnosticLoopback)) {
                const std::string s = utf8(e.EndpointDeviceId());
                if (s.find("loopback_a") != std::string::npos) a = e.EndpointDeviceId();
                if (s.find("loopback_b") != std::string::npos) b = e.EndpointDeviceId();
            }
            if (a.empty() || b.empty()) return;
            if (!g_test_out) {
                g_test_out = g_session.CreateEndpointConnection(a);
                if (!g_test_out || !g_test_out.Open()) {
                    g_test_out = nullptr;
                    r = IOQ_ERR_MIDI_OPEN;
                    return;
                }
            }
            const std::string id = kPrefix + utf8(b);
            if ((int)id.size() >= max) return;
            strcpy(id_out, id.c_str());
            r = IOQ_OK;
        } catch (...) {
            r = IOQ_ERR_MIDI_OPEN;
        }
    });
    return r;
}

extern "C" int ioq_wms_test_send(const uint32_t* words, int n) {
    if (!g_on || !g_test_out) return IOQ_ERR_NOT_FOUND;
    int32_t r = IOQ_OK;
    g_worker.run([&] {
        try {
            const auto res = g_test_out.SendMultipleMessagesWordArray(0, 0, (uint32_t)n, array_view<uint32_t const>(words, words + n));
            if ((static_cast<uint32_t>(res) & 0x80000000u) == 0) r = IOQ_ERR_MIDI_OPEN;
        } catch (...) {
            r = IOQ_ERR_MIDI_OPEN;
        }
    });
    return r;
}
#endif
