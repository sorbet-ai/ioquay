/* SPDX-FileCopyrightText: 2026 Sorbet AI
 * SPDX-License-Identifier: Apache-2.0
 *
 * The operating-system bits of ioquay, kept apart from miniaudio's translation unit (windows.h,
 * cfgmgr32.h, objc): threads, real-time scheduling, how a device is connected and its USB IDs, the
 * output's clock and system volume, other sessions, the default output's changes, the audio input
 * permission. */
#ifndef IOQ_PLATFORM_H
#define IOQ_PLATFORM_H

#include <stdint.h>

#include <stddef.h>

/* src (UTF-8; NULL: "") into dst of cap bytes, NUL terminated, cut at a character's start */
void ioq_p_copy(char* dst, const char* src, size_t cap);

/* A lock (a mutex), static: IOQ_LOCK_INIT, nothing to make or free. Windows: an SRWLOCK. */
#if defined(_WIN32)
typedef struct {
    void* p;
} ioq_lock;
#define IOQ_LOCK_INIT {0}
#else
#include <pthread.h>
typedef pthread_mutex_t ioq_lock;
#define IOQ_LOCK_INIT PTHREAD_MUTEX_INITIALIZER
#endif
void ioq_p_lock(ioq_lock* l);
void ioq_p_unlock(ioq_lock* l);

typedef void* ioq_thread;
ioq_thread ioq_p_thread_start(void (*fn)(void*), void* arg); /* NULL on failure */
void ioq_p_thread_join(ioq_thread t);
uint32_t ioq_p_thread_id(void);

/* A signal between two threads (auto-reset): wait returns once it is set, clearing it, or after ms
 * (ms < 0: no limit). new: NULL on failure. A signal is kept for the process (never freed: a
 * system's callback may still set it after its user is done). */
void* ioq_p_signal_new(void);
void ioq_p_signal_set(void* s);
void ioq_p_signal_wait(void* s, int ms);

/* a device's own timestamp on ioq_clock_us: Windows, a QPC position in 100 ns units; macOS, a host
 * time in mach ticks; ALSA, ns */
uint64_t ioq_p_device_time_us(uint64_t t);

/* COM on the calling thread (Windows; multithreaded); 1 when it must be undone */
int ioq_p_com_init(void);
void ioq_p_com_done(int);

/* Real-time scheduling (Windows; elsewhere 0 or IOQ_RT_HAL):
 *   device_thread  on an audio device thread, once: AVRT_PRIORITY_CRITICAL on the MMCSS task
 *                  miniaudio registered, or a registration of its own when there is none
 *   service_thread the library's service thread: MMCSS "Pro Audio" at normal priority (it opens
 *                  devices; it must never preempt the device threads)
 *   timer_1ms      timeBeginPeriod(1) on / off; 1 while held
 *   power_throttling_off  EcoQoS and Windows 11's timer-resolution throttling off; 1 if accepted */
int ioq_p_rt_device_thread(void* mmcss_handle);
int ioq_p_rt_service_thread(void);
int ioq_p_timer_1ms(int on);
int ioq_p_power_throttling_off(void);

/* A device's own id (native_id), as miniaudio holds it: Windows, a WASAPI endpoint id (wide);
 * macOS, a Core Audio device UID; Linux, an ALSA device name. */
/* the id as text (UTF-8): stable across restarts and replugs (Linux: ioq_p_alsa_stable_id) */
void ioq_p_id_text(const void* native_id, char* out, int size);
/* An ALSA id of miniaudio's enumeration as stable text: ":<card>,<dev>" (the card's index, which
 * follows the order the cards came in) as "CARD=<the card's id>,DEV=<dev>" (card_id: the card's
 * id, /proc/asound/card<N>/id; 0 when unknown), any other id as it is. */
void ioq_p_alsa_stable_id(const char* alsa, int (*card_id)(int card, char* out, int size), char* out, int size);
/* How the device is connected (IOQ_BUS_*) and the USB device it is on (vid, pid 0 when not known).
 *   Windows: its device tree (BTHENUM, BTHHFENUM, BTHLEDevice, USB, HDAUDIO, ...) and, for
 *            Bluetooth, the kernel streaming filter it is connected to.
 *   macOS:   kAudioDevicePropertyTransportType, the model UID's IDs.
 *   Linux:   the name, and the card's /proc/asound entries. */
int ioq_p_bus(const void* native_id, const char* name, int capture, int32_t* vid, int32_t* pid);

#if defined(__APPLE__)
/* the device's IO buffer (frames) and what Core Audio adds: device latency + the first stream's
 * latency + safety offset (frames) */
int ioq_p_ca_latency(uint32_t device_object_id, int input, int32_t* buffer_frames, int32_t* latency_frames);
#endif

/* Windows: the output's IAudioClock from its IAudioClient (NULL elsewhere); read gives the play
 * position in frames at rate and its time (ioq_clock_us) */
void* ioq_p_wasapi_clock_open(void* audio_client);
int ioq_p_wasapi_clock_read(void* clock, double rate, int64_t* pos_frames, int64_t* t_us);
void ioq_p_wasapi_clock_close(void* clock);

/* Windows: other processes' active sessions on the output (endpoint id UTF-8, NULL or "": the
 * default); -1 unknown */
int ioq_p_output_sessions_active(const char* endpoint_id_utf8);

/* Windows: an output endpoint's volume, for an exclusive stream (wide id, NULL or "": the default):
 * the linear gain the app applies for the stream to sound as a shared one at the same volume (1 for
 * what the device applies itself, 0 muted), stored into *gain (float bits) at open and at every
 * change the endpoint notifies (on the audio service's thread; unreadable then: 0) until closed.
 * NULL when it cannot be read (or elsewhere). After close returns, nothing is stored. */
void* ioq_p_endpoint_volume_open(const void* wasapi_id, volatile uint32_t* gain);
void ioq_p_endpoint_volume_close(void* h);
/* the gain a shared stream gets from the mixer at this endpoint setting */
float ioq_p_endpoint_gain(float level_db, float scalar, int muted, int hw_volume, int hw_mute);

/* The system's devices: a watch (Windows IMMNotificationClient, Core Audio's property listeners)
 * that counts in gens[0] the default output's changes, in gens[1] the default input's, in gens[2]
 * the devices that came or went, and sets the signal wake at each (Linux: none, NULL). */
void* ioq_p_default_watch_start(volatile uint32_t* gens, void* wake);
void ioq_p_default_watch_stop(void* w);

/* macOS: AVAuthorizationStatus for audio (0..3), -1 elsewhere; the prompt */
int ioq_p_mic_status(void);
void ioq_p_mic_request(void);

#endif
