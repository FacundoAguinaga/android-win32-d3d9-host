/* winmm waveOut: the FMOD output the game uses when its WASAPI/DirectSound
 * probes fail (Batman: Arkham Asylum links FMOD statically and asks for the
 * WinMM driver's device count during start-up).
 *
 * A mixer thread paces submitted WAVEHDRs in real time and reports them done
 * through the callback the caller chose, exactly like a sound device. PCM is
 * handed to the host's AAudio sink (48 kHz, 16-bit stereo) as-is when the
 * format matches and as paced silence otherwise, so streaming code advances
 * even for formats the sink cannot take yet. */
#include "host.h"
#include <pthread.h>
#include <string.h>
#include <time.h>

#define MMSYSERR_NOERROR_ 0u
#define MMSYSERR_INVALHANDLE_ 5u
#define MMSYSERR_NOTSUPPORTED_ 8u
#define WAVERR_BADFORMAT_ 32u
#define WAVERR_STILLPLAYING_ 33u
#define WAVERR_UNPREPARED_ 34u

#define WHDR_DONE_ 0x1u
#define WHDR_PREPARED_ 0x2u
#define WHDR_INQUEUE_ 0x10u
#define WOM_DONE_ 0x3BDu
#define CALLBACK_TYPEMASK_ 0x00070000u
#define CALLBACK_FUNCTION_ 0x00030000u
#define CALLBACK_EVENT_ 0x00050000u

#define WAVE_DEVICES 4
#define WAVE_HEADERS 64

typedef struct {
    uint32_t header;
    uint32_t remaining;    /* bytes not yet played */
} wave_header;

typedef struct {
    uint32_t handle;       /* guest HWO */
    uint32_t open;
    uint32_t rate, channels, bits, block_align;
    uint32_t callback, instance, callback_kind;
    uint32_t paused;
    uint64_t played_bytes;
    uint64_t now_us;
    wave_header headers[WAVE_HEADERS];
    uint32_t header_count;
    uint32_t completed[8];
    uint32_t writes;
    uint64_t fed_frames;
    int format_logged;
    int16_t carry[2];
    int has_carry;
    double phase;
} wave_device;

static wave_device devices[WAVE_DEVICES];
static pthread_mutex_t wave_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_t wave_thread;
static int wave_thread_started;

static uint64_t wave_now_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}

static wave_device *wave_find(uint32_t handle)
{
    for (uint32_t i = 0; i < WAVE_DEVICES; ++i)
        if (devices[i].open && devices[i].handle == handle) return &devices[i];
    return NULL;
}

static void wave_header_done(wave_device *device, uint32_t header)
{
    uint32_t flags = MEM32(header + 16);
    MEM32(header + 16) = (flags | WHDR_DONE_) & ~WHDR_INQUEUE_;
    if (device->callback_kind == CALLBACK_FUNCTION_ && device->callback) {
        void_machine_enter();
        uint32_t args[3] = { device->handle, WOM_DONE_, header };
        void_call_guest(device->callback, 3, args, 1);
        void_machine_leave();
    } else if (device->callback_kind == CALLBACK_EVENT_) {
        void_object *event = void_handle_get(device->callback, VOID_OBJ_EVENT);
        if (event) void_object_signal(event);
    }
}

/* Resamples one segment of the device's PCM to the sink's 48 kHz, 16-bit stereo.
 * The last source frame of each segment is carried into the next one, so linear
 * interpolation runs across WAVEHDR boundaries without a click. */
static void wave_convert(wave_device *device, const int16_t *src, uint32_t src_frames,
                         int16_t *out, uint32_t out_frames)
{
    if (!src_frames || !device->channels) return;
    uint32_t channels = device->channels;
    double step = (double)device->rate / 48000.0;
    double phase = device->phase;
    uint32_t i0 = 0;
    for (uint32_t i = 0; i < out_frames; ++i) {
        i0 = (uint32_t)phase;
        if (i0 + 1 >= src_frames) break;
        double fraction = phase - (double)i0;
        int32_t left0 = src[i0 * channels], right0 = src[i0 * channels + (channels == 2 ? 1u : 0u)];
        int32_t left1 = src[(i0 + 1) * channels], right1 = src[(i0 + 1) * channels + (channels == 2 ? 1u : 0u)];
        out[2 * i] = (int16_t)(left0 + (int32_t)((left1 - left0) * fraction));
        out[2 * i + 1] = (int16_t)(right0 + (int32_t)((right1 - right0) * fraction));
        phase += step;
    }
    if (i0 < src_frames) {
        device->carry[0] = src[i0 * channels];
        device->carry[1] = src[i0 * channels + (channels == 2 ? 1u : 0u)];
        device->has_carry = 1;
        device->phase = phase - (double)i0;
    } else {
        device->phase = 0.0;
    }
}

/* Plays one tick of the device's queued PCM into the host's AAudio sink (48 kHz,
 * 16-bit stereo) and returns the headers it completed. Called with wave_lock
 * held; completion callbacks run after unlocking (they may call waveOut again). */
static uint32_t wave_play_locked(wave_device *device, uint64_t elapsed, int16_t *out)
{
    enum { MAX_OUT = 1024, MAX_SRC = 2048 };
    int16_t source[2 * MAX_SRC];
    uint32_t src_frames = 0;
    uint32_t frames = (uint32_t)(elapsed * 48000u / 1000000u);
    if (frames > MAX_OUT) frames = MAX_OUT;
    memset(out, 0, (size_t)frames * 4u);
    if (!device->bits || device->bits != 16) {
        if (!device->format_logged) {
            device->format_logged = 1;
            void_log("[waveOut] %u Hz x %u ch x %u bits: paced as silence (16-bit only)",
                     device->rate, device->channels, device->bits);
        }
        frames = frames;   /* headers still complete below, so FMOD keeps streaming */
    }
    if (device->has_carry && device->bits == 16 && device->channels) {
        source[0] = device->carry[0];
        source[1] = device->carry[1];
        src_frames = 1;
    }
    uint64_t budget = (uint64_t)device->rate * device->block_align * elapsed / 1000000u;
    uint32_t completed = 0;
    while (budget && device->header_count && src_frames < MAX_SRC) {
        wave_header *h = &device->headers[0];
        uint32_t length = MEM32(h->header + 4);
        uint32_t offset = length - h->remaining;
        uint64_t take = h->remaining < budget ? h->remaining : budget;
        if (device->bits == 16 && device->channels && src_frames < MAX_SRC) {
            uint32_t frames_here = (uint32_t)take / (2u * device->channels);
            if (frames_here > MAX_SRC - src_frames) frames_here = MAX_SRC - src_frames;
            uint32_t bytes = frames_here * 2u * device->channels;
            if (bytes && void_vm_readable(MEM32(h->header) + offset, bytes))
                memcpy(source + src_frames * device->channels, RECOMP_GUEST_PTR(MEM32(h->header) + offset), bytes);
            src_frames += frames_here;
        }
        h->remaining -= (uint32_t)take;
        budget -= take;
        device->played_bytes += take;
        if (h->remaining) break;
        if (completed < 8) device->completed[completed++] = h->header;
        memmove(h, h + 1, (device->header_count - 1) * sizeof *h);
        --device->header_count;
    }
    wave_convert(device, source, src_frames, out, frames);
    return completed;
}

static void wave_tick(void)
{
    static int16_t feed[WAVE_DEVICES][2 * 1024];
    uint32_t frames[WAVE_DEVICES] = { 0 }, completed[WAVE_DEVICES] = { 0 };
    uint32_t done[WAVE_DEVICES][8];
    pthread_mutex_lock(&wave_lock);
    uint64_t now = wave_now_us();
    for (uint32_t i = 0; i < WAVE_DEVICES; ++i) {
        wave_device *device = &devices[i];
        if (!device->open) continue;
        uint64_t elapsed = now - device->now_us;
        device->now_us = now;
        if (device->paused) continue;
        completed[i] = wave_play_locked(device, elapsed, feed[i]);
        frames[i] = (uint32_t)(elapsed * 48000u / 1000000u);
        if (frames[i] > 1024) frames[i] = 1024;
        device->fed_frames += frames[i];
        if (device->fed_frames % 96000u < frames[i])
            void_log("[waveOut] fed %llu frames, played %llu bytes", (unsigned long long)device->fed_frames,
                     (unsigned long long)device->played_bytes);
        for (uint32_t k = 0; k < completed[i]; ++k) done[i][k] = device->completed[k];
    }
    pthread_mutex_unlock(&wave_lock);
    for (uint32_t i = 0; i < WAVE_DEVICES; ++i) {
        if (!devices[i].open) continue;
        if (frames[i]) void_audio_output(feed[i], frames[i]);
        for (uint32_t k = 0; k < completed[i]; ++k) wave_header_done(&devices[i], done[i][k]);
    }
}

static void *wave_mixer(void *unused)
{
    (void)unused;
    for (;;) {
        struct timespec pause = { 0, 10 * 1000 * 1000 };
        nanosleep(&pause, NULL);
        wave_tick();
    }
    return NULL;
}

static void wave_start_thread(void)
{
    if (wave_thread_started) return;
    wave_thread_started = 1;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 8u << 20);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_create(&wave_thread, &attr, wave_mixer, NULL);
    pthread_attr_destroy(&attr);
}

WINAPI_EXPORT("winmm.dll", waveOutGetNumDevs, 0)
{
    static int said;
    if (!said++) void_log("[waveOut] GetNumDevs = 1");
    return 1;
}

/* WAVEOUTCAPS: A is 48 bytes (szPname[32] at 8), W is 80 (szPname[32] UTF-16
 * at 8). The game's FMOD output checks these before opening the device. */
WINAPI_EXPORT("winmm.dll", waveOutGetDevCapsW, 3)
{
    uint32_t caps = ARG(1), size = ARG(2);
    { static int said; if (!said++) void_log("[waveOut] GetDevCapsW called size %u", size); }
    if (!caps || size < 80 || !void_vm_writable(caps, 80)) return MMSYSERR_INVALHANDLE_;
    memset(RECOMP_GUEST_PTR(caps), 0, 80);
    MEM16(caps) = 1; MEM16(caps + 2) = 1;          /* wMid, wPid */
    MEM32(caps + 4) = 0x0100;                     /* vDriverVersion */
    void_utf8_to_gw("Android Audio", caps + 8, 32);
    MEM16(caps + 72) = 0xFFFF;                    /* wFormats: every PCM layout */
    MEM16(caps + 74) = 2;                         /* wChannels */
    MEM32(caps + 76) = 0x0002;                    /* dwSupport: volume control */
    { static int said; if (!said++) void_log("[waveOut] GetDevCapsW size %u", size); }
    return MMSYSERR_NOERROR_;
}

WINAPI_EXPORT("winmm.dll", waveOutGetDevCapsA, 3)
{
    uint32_t caps = ARG(1), size = ARG(2);
    { static int said; if (!said++) void_log("[waveOut] GetDevCapsA called size %u", size); }
    if (!caps || size < 48 || !void_vm_writable(caps, 48)) return MMSYSERR_INVALHANDLE_;
    memset(RECOMP_GUEST_PTR(caps), 0, 48);
    MEM16(caps) = 1; MEM16(caps + 2) = 1;
    MEM32(caps + 4) = 0x0100;
    void_utf8_to_ga("Android Audio", caps + 8, 32);
    MEM16(caps + 40) = 0xFFFF;
    MEM16(caps + 42) = 2;
    MEM32(caps + 44) = 0x0002;
    { static int said; if (!said++) void_log("[waveOut] GetDevCapsA size %u", size); }
    return MMSYSERR_NOERROR_;
}

WINAPI_EXPORT("winmm.dll", waveOutGetID, 2)
{
    if (ARG(1) && void_vm_writable(ARG(1), 4)) MEM32(ARG(1)) = 0;
    return MMSYSERR_NOERROR_;
}

WINAPI_EXPORT("winmm.dll", waveOutOpen, 6)
{
    uint32_t out = ARG(0), format = ARG(2), callback = ARG(3), flags = ARG(5);
    void_log("[waveOut] open called: out %08X format %08X callback %08X flags %X", out, format, callback, flags);
    if (!out || !void_vm_writable(out, 4) || !format || !void_vm_readable(format, 18))
        return MMSYSERR_INVALHANDLE_;
    uint32_t tag = MEM16(format), channels = MEM16(format + 2), rate = MEM32(format + 4);
    uint32_t block_align = MEM16(format + 12), bits = MEM16(format + 14);
    /* FMOD opens WAVE_FORMAT_EXTENSIBLE (0xFFFE) around the same PCM format. */
    if ((tag != 1 && tag != 0xFFFE) || !channels || channels > 2 || !rate || !block_align) {
        void_log("[waveOut] open rejected: tag %X, %u ch, %u Hz, %u bits", tag, channels, rate, bits);
        return WAVERR_BADFORMAT_;
    }
    pthread_mutex_lock(&wave_lock);
    wave_device *device = NULL;
    for (uint32_t i = 0; i < WAVE_DEVICES; ++i) if (!devices[i].open) { device = &devices[i]; break; }
    if (!device) { pthread_mutex_unlock(&wave_lock); return MMSYSERR_NOTSUPPORTED_; }
    uint32_t previous = device->handle;
    memset(device, 0, sizeof *device);
    device->handle = previous ? previous : void_galloc(16);
    if (!device->handle) { pthread_mutex_unlock(&wave_lock); return MMSYSERR_NOTSUPPORTED_; }
    device->open = 1;
    device->rate = rate; device->channels = channels; device->bits = bits; device->block_align = block_align;
    device->callback = callback;
    device->callback_kind = flags & CALLBACK_TYPEMASK_;
    device->now_us = wave_now_us();
    MEM32(out) = device->handle;
    pthread_mutex_unlock(&wave_lock);
    void_log("[waveOut] open %u Hz x %u ch x %u bits (tag %X), callback type %X",
             rate, channels, bits, tag, flags & CALLBACK_TYPEMASK_);
    wave_start_thread();
    return MMSYSERR_NOERROR_;
}

WINAPI_EXPORT("winmm.dll", waveOutPrepareHeader, 3)
{
    wave_device *device = wave_find(ARG(0));
    uint32_t header = ARG(2);
    if (!device || !header || !void_vm_readable(header, 32)) return MMSYSERR_INVALHANDLE_;
    MEM32(header + 16) = (MEM32(header + 16) & ~(WHDR_DONE_ | WHDR_INQUEUE_)) | WHDR_PREPARED_;
    return MMSYSERR_NOERROR_;
}

WINAPI_EXPORT("winmm.dll", waveOutUnprepareHeader, 3)
{
    wave_device *device = wave_find(ARG(0));
    uint32_t header = ARG(2);
    if (!device || !header) return MMSYSERR_INVALHANDLE_;
    if (MEM32(header + 16) & WHDR_INQUEUE_) return WAVERR_STILLPLAYING_;
    if (!(MEM32(header + 16) & WHDR_PREPARED_)) return WAVERR_UNPREPARED_;
    MEM32(header + 16) &= ~WHDR_PREPARED_;
    return MMSYSERR_NOERROR_;
}

WINAPI_EXPORT("winmm.dll", waveOutWrite, 3)
{
    wave_device *device = wave_find(ARG(0));
    uint32_t header = ARG(2);
    if (!device || !header || !void_vm_readable(header, 32)) return MMSYSERR_INVALHANDLE_;
    pthread_mutex_lock(&wave_lock);
    if (device->header_count >= WAVE_HEADERS) { pthread_mutex_unlock(&wave_lock); return MMSYSERR_NOTSUPPORTED_; }
    uint32_t length = MEM32(header + 4);
    wave_header *h = &device->headers[device->header_count++];
    h->header = header;
    h->remaining = length;
    MEM32(header + 16) = (MEM32(header + 16) & ~WHDR_DONE_) | WHDR_INQUEUE_;
    ++device->writes;
    if (device->writes == 1 || device->writes % 500 == 0)
        void_log("[waveOut] write #%u: %u bytes", device->writes, length);
    pthread_mutex_unlock(&wave_lock);
    return MMSYSERR_NOERROR_;
}

WINAPI_EXPORT("winmm.dll", waveOutReset, 1)
{
    wave_device *device = wave_find(ARG(0));
    if (!device) return MMSYSERR_INVALHANDLE_;
    for (;;) {
        pthread_mutex_lock(&wave_lock);
        if (!device->header_count) { pthread_mutex_unlock(&wave_lock); break; }
        uint32_t header = device->headers[0].header;
        memmove(&device->headers[0], &device->headers[1], (device->header_count - 1) * sizeof device->headers[0]);
        --device->header_count;
        pthread_mutex_unlock(&wave_lock);
        wave_header_done(device, header);
    }
    return MMSYSERR_NOERROR_;
}

WINAPI_EXPORT("winmm.dll", waveOutClose, 1)
{
    uint32_t handle = ARG(0);
    wave_device *device = wave_find(handle);
    if (!device) return MMSYSERR_INVALHANDLE_;
    for (;;) {
        pthread_mutex_lock(&wave_lock);
        if (!device->header_count) { pthread_mutex_unlock(&wave_lock); break; }
        uint32_t header = device->headers[0].header;
        memmove(&device->headers[0], &device->headers[1], (device->header_count - 1) * sizeof device->headers[0]);
        --device->header_count;
        pthread_mutex_unlock(&wave_lock);
        wave_header_done(device, header);
    }
    pthread_mutex_lock(&wave_lock);
    device->open = 0;
    pthread_mutex_unlock(&wave_lock);
    return MMSYSERR_NOERROR_;
}

WINAPI_EXPORT("winmm.dll", waveOutPause, 1)
{
    wave_device *device = wave_find(ARG(0));
    if (!device) return MMSYSERR_INVALHANDLE_;
    pthread_mutex_lock(&wave_lock);
    device->paused = 1;
    device->now_us = wave_now_us();
    pthread_mutex_unlock(&wave_lock);
    return MMSYSERR_NOERROR_;
}

WINAPI_EXPORT("winmm.dll", waveOutRestart, 1)
{
    wave_device *device = wave_find(ARG(0));
    if (!device) return MMSYSERR_INVALHANDLE_;
    pthread_mutex_lock(&wave_lock);
    device->paused = 0;
    device->now_us = wave_now_us();
    pthread_mutex_unlock(&wave_lock);
    return MMSYSERR_NOERROR_;
}

WINAPI_EXPORT("winmm.dll", waveOutGetPosition, 3)
{
    wave_device *device = wave_find(ARG(0));
    uint32_t time = ARG(1), size = ARG(2);
    if (!device || !time || size < 8 || !void_vm_writable(time, 8)) return MMSYSERR_INVALHANDLE_;
    pthread_mutex_lock(&wave_lock);
    uint64_t bytes = device->played_bytes;
    uint32_t kind = MEM32(time);
    uint64_t value = bytes;
    if (kind == 2u /* TIME_SAMPLES */ && device->block_align) value = bytes / device->block_align;
    else if (kind == 1u /* TIME_MS */ && device->block_align && device->rate)
        value = bytes * 1000u / ((uint64_t)device->rate * device->block_align);
    pthread_mutex_unlock(&wave_lock);
    MEM32(time) = kind;
    MEM32(time + 4) = (uint32_t)value;
    return MMSYSERR_NOERROR_;
}

WINAPI_EXPORT("winmm.dll", waveOutSetVolume, 2) { return MMSYSERR_NOERROR_; }

/* Recording: no waveIn devices, so FMOD's input probe finds none and moves on. */
WINAPI_EXPORT("winmm.dll", waveInGetNumDevs, 0)
{
    static int said;
    if (!said++) void_log("[waveIn] GetNumDevs = 0");
    return 0;
}
WINAPI_EXPORT("winmm.dll", waveInOpen, 6) { return MMSYSERR_NOTSUPPORTED_; }
WINAPI_EXPORT("winmm.dll", waveInClose, 1) { return MMSYSERR_INVALHANDLE_; }
WINAPI_EXPORT("winmm.dll", waveInPrepareHeader, 3) { return MMSYSERR_INVALHANDLE_; }
WINAPI_EXPORT("winmm.dll", waveInUnprepareHeader, 3) { return MMSYSERR_INVALHANDLE_; }
WINAPI_EXPORT("winmm.dll", waveInAddBuffer, 3) { return MMSYSERR_INVALHANDLE_; }
WINAPI_EXPORT("winmm.dll", waveInStart, 1) { return MMSYSERR_INVALHANDLE_; }
WINAPI_EXPORT("winmm.dll", waveInStop, 1) { return MMSYSERR_INVALHANDLE_; }
WINAPI_EXPORT("winmm.dll", waveInReset, 1) { return MMSYSERR_INVALHANDLE_; }
WINAPI_EXPORT("winmm.dll", waveOutGetVolume, 2)
{
    if (ARG(1) && void_vm_writable(ARG(1), 4)) MEM32(ARG(1)) = 0xFFFFFFFFu;
    return MMSYSERR_NOERROR_;
}
