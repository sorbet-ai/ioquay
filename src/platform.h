/* SPDX-FileCopyrightText: 2026 Sorbet AI
 * SPDX-License-Identifier: Apache-2.0
 *
 * The operating-system bits of native-io, kept apart from miniaudio's translation unit (windows.h,
 * cfgmgr32.h, objc): threads, real-time scheduling, how a device is connected and its USB IDs, the
 * output's clock and system volume, other sessions, the default output's changes, the audio input
 * permission. */
#ifndef NIO_PLATFORM_H
#define NIO_PLATFORM_H

#include <stdint.h>

typedef void* nio_thread;
nio_thread nio_p_thread_start(void (*fn)(void*), void* arg); /* NULL on failure */
void nio_p_thread_join(nio_thread t);
uint32_t nio_p_thread_id(void);

/* a device's own timestamp on nio_clock_us: Windows, a QPC position in 100 ns units; macOS, a host
 * time in mach ticks; ALSA, ns */
uint64_t nio_p_device_time_us(uint64_t t);

/* COM on the calling thread (Windows; multithreaded); 1 when it must be undone */
int nio_p_com_init(void);
void nio_p_com_done(int);

/* Real-time scheduling (Windows; elsewhere 0 or NIO_RT_HAL):
 *   device_thread  on an audio device thread, once: AVRT_PRIORITY_CRITICAL on the MMCSS task
 *                  miniaudio registered, or a registration of its own when there is none
 *   service_thread the library's service thread: MMCSS "Pro Audio" at normal priority (it opens
 *                  devices; it must never preempt the device threads)
 *   timer_1ms      timeBeginPeriod(1) on / off; 1 while held
 *   power_throttling_off  EcoQoS and Windows 11's timer-resolution throttling off; 1 if accepted */
int nio_p_rt_device_thread(void* mmcss_handle);
int nio_p_rt_service_thread(void);
int nio_p_timer_1ms(int on);
int nio_p_power_throttling_off(void);

/* How a device is connected (NIO_BUS_*) and the USB device it is on (vid, pid 0 when not known).
 *   Windows: id is a WASAPI endpoint id (wide); its device tree (BTHENUM, BTHHFENUM, BTHLEDevice,
 *            USB, HDAUDIO, ...) and, for Bluetooth, the kernel streaming filter it is connected to.
 *   macOS:   a Core Audio device UID; kAudioDevicePropertyTransportType, the model UID's IDs.
 *   Linux:   an ALSA device name; the card's /proc/asound entries. */
int nio_p_bus_w(const void* wasapi_id, int capture, int32_t* vid, int32_t* pid);
int nio_p_bus_uid(const char* coreaudio_uid, int32_t* vid, int32_t* pid);
int nio_p_bus_alsa(const char* alsa_id, const char* name, int32_t* vid, int32_t* pid);

void nio_p_wide_to_utf8(const void* wide, char* out, int size);

/* macOS: the device's IO buffer (frames) and what Core Audio adds: device latency + the first
 * stream's latency + safety offset (frames). 0 elsewhere. */
int nio_p_ca_latency(uint32_t device_object_id, int input, int32_t* buffer_frames, int32_t* latency_frames);

/* Windows: the output's IAudioClock from its IAudioClient (NULL elsewhere); read gives the play
 * position in frames at rate and its time (nio_clock_us) */
void* nio_p_wasapi_clock_open(void* audio_client);
int nio_p_wasapi_clock_read(void* clock, double rate, int64_t* pos_frames, int64_t* t_us);
void nio_p_wasapi_clock_close(void* clock);

/* Windows: other processes' active sessions on the output (endpoint id UTF-8, NULL or "": the
 * default); -1 unknown */
int nio_p_output_sessions_active(const char* endpoint_id_utf8);

/* Windows: an output endpoint's volume, for an exclusive stream (wide id, NULL or "": the default).
 * read: the linear gain the app applies for the stream to sound as a shared one at the same volume:
 * 1 for what the device applies itself, 0 muted; -1 unreadable. */
void* nio_p_endpoint_volume_open(const void* wasapi_id);
float nio_p_endpoint_volume_read(void* h);
void nio_p_endpoint_volume_close(void* h);
/* the gain a shared stream gets from the mixer at this endpoint setting */
float nio_p_endpoint_gain(float level_db, float scalar, int muted, int hw_volume, int hw_mute);

/* The system's outputs: a watch (Windows IMMNotificationClient, Core Audio's property listeners)
 * that sets flags[0] to 1 when the default output changes, flags[1] when a device comes or goes. */
void* nio_p_default_watch_start(volatile uint32_t* flags);
void nio_p_default_watch_stop(void* w);

/* macOS: AVAuthorizationStatus for audio (0..3), -1 elsewhere; the prompt */
int nio_p_mic_status(void);
void nio_p_mic_request(void);

#endif
