/* WASAPI (MMDeviceEnumerator / IMMDevice / IAudioClient) over the host's AAudio sink.
 *
 * FMOD Ex, which Batman: Arkham Asylum links statically, picks its output from the
 * Windows version and on Vista+ takes WASAPI. It then needs an audio endpoint and a
 * render client; without them FMOD's init fails and the game stays silent (the
 * DirectSound path the Arkham City port uses is never tried). These objects answer
 * that contract: one render endpoint whose client exposes a shared-mode 48 kHz float
 * stereo stream, drained to the host's existing AAudio output.
 *
 * The guest's feeder waits on the event FMOD passes to SetEventHandle, asks how many
 * frames fit (GetCurrentPadding), fills GetBuffer and calls ReleaseBuffer. A host
 * thread plays the ring in real time and signals that event when frames free up:
 * the event-driven WASAPI loop. */
#include "com.h"
#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <string.h>
#include <time.h>

#define WS_OK_ 0u
#define WS_S_FALSE_ 1u
#define WS_E_NOINTERFACE_ 0x80004002u
#define WS_E_POINTER_ 0x80004003u
#define WS_E_INVALIDARG_ 0x80070057u
#define WS_E_NOTFOUND_ 0x80070490u
#define AUDCLNT_E_NOT_INITIALIZED_ 0x88890001u
#define AUDCLNT_E_ALREADY_INITIALIZED_ 0x88890002u
#define AUDCLNT_E_UNSUPPORTED_FORMAT_ 0x88890008u
#define AUDCLNT_E_BUFFER_TOO_LARGE_ 0x88890006u
#define AUDCLNT_E_NOT_STOPPED_ 0x88890005u
#define DEVICE_STATE_ACTIVE_ 1u

static const uint8_t IID_IUnknown_[] = {0,0,0,0,0,0,0,0,0xC0,0,0,0,0,0,0,0x46};
static const uint8_t CLSID_MMDeviceEnumerator_[] = {0x95,0x03,0xDE,0xBC,0x2F,0xE5,0x7C,0x46,0x8E,0x3D,0xC4,0x57,0x92,0x91,0x69,0x2E};
static const uint8_t IID_IMMDeviceEnumerator_[] = {0xD2,0x64,0x56,0xA9,0x14,0x96,0x35,0x4F,0xA7,0x46,0xDE,0x8D,0xB6,0x36,0x17,0xE6};
static const uint8_t IID_IMMDevice_[] = {0x3F,0x06,0x66,0xD6,0x87,0x15,0x43,0x4E,0x81,0xF1,0xB9,0x48,0xE8,0x07,0x36,0x3F};
/* IMMEndpoint: the undocumented interface every IMMDevice answers on real
 * Windows; FMOD queries it for the endpoint's data flow while enumerating
 * and dereferences the result without checking the HRESULT. */
static const uint8_t IID_IMMEndpoint_[] = {0x88,0x97,0xE0,0x1B,0x94,0x68,0x89,0x40,0x85,0x86,0x9A,0x2A,0x6C,0x26,0x5A,0xC5};
static const uint8_t IID_IMMDeviceCollection_[] = {0xBE,0xA1,0xD7,0x0B,0x1A,0x7A,0xDB,0x44,0x83,0x97,0xCC,0x53,0x92,0x38,0x7B,0x5E};
static const uint8_t IID_IAudioClient_[] = {0x4C,0xAD,0xB9,0x1C,0xFA,0xDB,0x32,0x4C,0xB1,0x78,0xC2,0xF5,0x68,0xA7,0x03,0xB2};
static const uint8_t IID_IAudioRenderClient_[] = {0xFC,0xAC,0x94,0xF2,0x46,0x31,0x83,0x44,0xA7,0xBF,0xAD,0xDC,0xA7,0xC2,0x60,0xE2};
static const uint8_t IID_IPropertyStore_[] = {0xEB,0x8E,0x6D,0x88,0xF2,0x8C,0x46,0x44,0x8D,0x02,0xCD,0xBA,0x1D,0xBD,0xCF,0x99};

#define MAX_CLIENTS 4
#define RING_FRAMES 4096
#define PERIOD_100NS 100000u   /* 10 ms */

typedef struct {
    int channels, rate, is_float;
    uint32_t bytes_per_frame;
    uint32_t capacity, padding, read, write;
    uint32_t ring, staging;
    uint32_t event;
    int initialized, running;
    int want_channels, want_rate, want_float, have_want;   /* last format IsFormatSupported accepted */
} audio_stream;

typedef struct audio_client {
    void_com_object com;
    audio_stream stream;
    uint32_t render_guest;
} audio_client;

typedef struct render_client {
    void_com_object com;
    audio_client *client;
} render_client;

typedef struct { void_com_object com; int flow; } device_object;
typedef struct { void_com_object com; int flow; } collection_object;
typedef struct { void_com_object com; device_object *dev; int flow; } endpoint_object;
typedef struct { void_com_object com; } store_object;
typedef struct { void_com_object com; } enumerator_object;

static audio_client *clients[MAX_CLIENTS];
static pthread_mutex_t mm_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_t mm_thread;
static int mm_thread_started;

static void_com_class enumerator_class, device_class, collection_class, client_class, render_class, store_class, endpoint_class;

static void mm_signal(uint32_t handle)
{
    if (!handle) return;
    void_object *event = void_handle_get(handle, VOID_OBJ_EVENT);
    if (event) void_object_signal(event);
}

/* Plays up to one 10 ms chunk of each streaming client into the sink (48 kHz,
 * 16-bit stereo), then wakes the feeder when the ring has room again. */
static void *mm_mixer_main(void *unused)
{
    (void)unused;
    struct timespec next;
    clock_gettime(CLOCK_MONOTONIC, &next);
    for (;;) {
        next.tv_nsec += 10000000L;
        if (next.tv_nsec >= 1000000000L) { next.tv_nsec -= 1000000000L; next.tv_sec++; }
        while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &next, NULL) == EINTR) {}
        int16_t out[2 * 512];
        pthread_mutex_lock(&mm_lock);
        for (uint32_t i = 0; i < MAX_CLIENTS; ++i) {
            audio_client *client = clients[i];
            if (!client) continue;
            audio_stream *s = &client->stream;
            if (!s->initialized || !s->running) continue;
            uint32_t frames = (uint32_t)((uint64_t)(s->rate ? s->rate : 48000) * 10u / 1000u);
            if (frames > 512) frames = 512;
            uint32_t got = 0;
            while (got < frames && s->padding) {
                uint32_t index = s->read % s->capacity;
                uint32_t take = s->capacity - index;
                if (take > frames - got) take = frames - got;
                if (take > s->padding) take = s->padding;
                if (s->is_float) {
                    const float *src = (const float *)GPTR(s->ring + index * s->bytes_per_frame);
                    for (uint32_t k = 0; k < take; ++k) {
                        float l = src[s->channels * k], r = s->channels == 2 ? src[s->channels * k + 1] : l;
                        out[2 * (got + k)] = (int16_t)lrintf(fmaxf(-1.f, fminf(1.f, l)) * 32767.f);
                        out[2 * (got + k) + 1] = (int16_t)lrintf(fmaxf(-1.f, fminf(1.f, r)) * 32767.f);
                    }
                } else {
                    const int16_t *src = (const int16_t *)GPTR(s->ring + index * s->bytes_per_frame);
                    for (uint32_t k = 0; k < take; ++k) {
                        int16_t l = src[s->channels * k], r = s->channels == 2 ? src[s->channels * k + 1] : l;
                        out[2 * (got + k)] = l;
                        out[2 * (got + k) + 1] = r;
                    }
                }
                got += take;
                s->read = (s->read + take) % s->capacity;
                s->padding -= take;
            }
            if (got) void_audio_output(out, got);
            /* Event-driven WASAPI: wake the feeder whenever the ring has room, not
             * only after playing, or it would wait for a first event that never comes. */
            if (s->event && s->padding < s->capacity) mm_signal(s->event);
        }
        pthread_mutex_unlock(&mm_lock);
    }
    return NULL;
}

static void mm_ensure_thread(void)
{
    if (mm_thread_started) return;
    mm_thread_started = 1;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 8u << 20);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_create(&mm_thread, &attr, mm_mixer_main, NULL);
    pthread_attr_destroy(&attr);
}

static uint32_t mm_alloc_string(const char *text, int wide)
{
    size_t length = strlen(text);
    uint32_t bytes = wide ? (uint32_t)(2 * (length + 1)) : (uint32_t)(length + 1);
    uint32_t address = void_heap_alloc(void_process_heap(), bytes, 0);
    if (!address) return 0;
    if (wide) void_utf8_to_gw(text, address, (uint32_t)length + 1);
    else memcpy(GPTR(address), text, bytes);
    return address;
}

/* WAVEFORMATEXTENSIBLE, float32 stereo 48 kHz. */
static uint32_t mm_mix_format(void)
{
    uint32_t address = void_heap_alloc(void_process_heap(), 40, 0);
    if (!address) return 0;
    memset(GPTR(address), 0, 40);
    MEM16(address) = 0xFFFE;
    MEM16(address + 2) = 2;
    MEM32(address + 4) = 48000;
    MEM32(address + 8) = 48000u * 2u * 4u;
    MEM16(address + 12) = 8;
    MEM16(address + 14) = 32;
    MEM16(address + 16) = 22;
    MEM16(address + 18) = 32;
    MEM32(address + 20) = 3;
    const uint8_t ieee_float[16] = {0x03,0,0,0,0,0,0x10,0,0x80,0,0,0xAA,0,0x38,0x9B,0x71};
    memcpy(GPTR(address + 24), ieee_float, 16);
    return address;
}

static int mm_parse_format(uint32_t format, int *channels, int *rate, int *is_float)
{
    if (!format) return 0;
    /* FMOD's format struct sits in the guest CRT heap, whose pages are
     * committed lazily on guest faults: the VM tables still show RESERVE
     * (Initialize crashed reading guest 0x186A0 in host code). Commit the
     * range on demand (MEM_COMMIT | PAGE_READWRITE) before reading. */
    void_vm_alloc(format, 40, 0x1000u /* MEM_COMMIT */, 0x04u /* PAGE_READWRITE */);
    if (!void_vm_readable(format, 18)) return 0;
    uint32_t tag = MEM16(format);
    int ch = MEM16(format + 2), hz = (int)MEM32(format + 4), bits = MEM16(format + 14);
    if (tag == 1) *is_float = 0;
    else if (tag == 3) *is_float = 1;
    else if (tag == 0xFFFE && void_vm_readable(format, 40)) {
        static const uint8_t pcm[16] = {1,0,0,0,0,0,0x10,0,0x80,0,0,0xAA,0,0x38,0x9B,0x71};
        static const uint8_t flt[16] = {3,0,0,0,0,0,0x10,0,0x80,0,0,0xAA,0,0x38,0x9B,0x71};
        const uint8_t *sub = (const uint8_t *)GPTR(format + 24);
        if (!memcmp(sub, pcm, 16)) *is_float = 0;
        else if (!memcmp(sub, flt, 16)) *is_float = 1;
        else return 0;
    } else return 0;
    if (ch < 1 || ch > 2 || hz < 8000 || hz > 192000 || !(bits == 16 || (bits == 32 && *is_float))) return 0;
    *channels = ch; *rate = hz;
    return 1;
}

static uint32_t mm_qi(uint32_t this_guest, uint32_t iid, uint32_t out, const uint8_t *own)
{
    { char t[40]; void_guid_format(iid, t); void_log("[wasapi] QI this=%08X iid=%s", this_guest, t); }
    void_com_object *object = (void_com_object *)void_com_host(this_guest);
    if (out && void_vm_writable(out, 4) &&
        (void_guid_equal(iid, IID_IUnknown_) || void_guid_equal(iid, own))) {
        void_com_addref(object);
        MEM32(out) = this_guest;
        return WS_OK_;
    }
    if (out && void_vm_writable(out, 4)) MEM32(out) = 0;
    return WS_E_NOINTERFACE_;
}

/* ---------------------------------------------------------- property store */
COM_METHOD(store, QueryInterface, 3) { return mm_qi(THIS_, ARG(1), ARG(2), IID_IPropertyStore_); }
COM_METHOD(store, AddRef, 1) { return void_com_addref((void_com_object *)void_com_host(THIS_)); }
COM_METHOD(store, Release, 1) { return void_com_release((void_com_object *)void_com_host(THIS_)); }
COM_METHOD(store, GetCount, 2) { if (ARG(1) && void_vm_writable(ARG(1), 4)) MEM32(ARG(1)) = 0; return WS_OK_; }
COM_METHOD(store, GetAt, 3) { (void)ARG(1); return WS_E_INVALIDARG_; }
COM_METHOD(store, GetValue, 3)
{
    void_log("[wasapi] IPropertyStore::GetValue key=%08X", ARG(1));
    uint32_t value = ARG(2);
    if (!value || !void_vm_writable(value, 16)) return WS_E_POINTER_;
    memset(GPTR(value), 0, 16);
    MEM16(value) = 31;   /* VT_LPWSTR */
    MEM32(value + 8) = mm_alloc_string("Android Audio", 1);
    return WS_OK_;
}
COM_METHOD(store, SetValue, 3) { return WS_OK_; }
COM_METHOD(store, Commit, 1) { return WS_OK_; }
static const void_fn store_methods[] = {
    store_QueryInterface, store_AddRef, store_Release, store_GetCount, store_GetAt, store_GetValue,
    store_SetValue, store_Commit,
};
static void_com_class store_class = { "IPropertyStore", 8, store_methods, 0 };

/* ------------------------------------------------------ IAudioRenderClient */
COM_METHOD(render, QueryInterface, 3) { return mm_qi(THIS_, ARG(1), ARG(2), IID_IAudioRenderClient_); }
COM_METHOD(render, AddRef, 1) { return void_com_addref((void_com_object *)void_com_host(THIS_)); }
COM_METHOD(render, Release, 1) { return void_com_release((void_com_object *)void_com_host(THIS_)); }
COM_METHOD(render, GetBuffer, 3)
{
    audio_stream *s = &((render_client *)void_com_host(THIS_))->client->stream;
    uint32_t frames = ARG(1), out = ARG(2);
    if (!s->initialized) return AUDCLNT_E_NOT_INITIALIZED_;
    if (!out || !void_vm_writable(out, 4)) return WS_E_POINTER_;
    if (frames > s->capacity - s->padding) return AUDCLNT_E_BUFFER_TOO_LARGE_;
    MEM32(out) = s->staging;
    return WS_OK_;
}
COM_METHOD(render, ReleaseBuffer, 3)
{
    audio_stream *s = &((render_client *)void_com_host(THIS_))->client->stream;
    uint32_t frames = ARG(1);
    if (!s->initialized) return AUDCLNT_E_NOT_INITIALIZED_;
    if (frames > s->capacity - s->padding) return AUDCLNT_E_BUFFER_TOO_LARGE_;
    pthread_mutex_lock(&mm_lock);
    uint32_t done = 0;
    while (done < frames) {
        uint32_t index = (s->write + done) % s->capacity;
        uint32_t take = s->capacity - index;
        if (take > frames - done) take = frames - done;
        memcpy(GPTR(s->ring + index * s->bytes_per_frame), GPTR(s->staging + done * s->bytes_per_frame),
               take * s->bytes_per_frame);
        done += take;
    }
    s->write = (s->write + frames) % s->capacity;
    s->padding += frames;
    pthread_mutex_unlock(&mm_lock);
    return WS_OK_;
}
static const void_fn render_methods[] = {
    render_QueryInterface, render_AddRef, render_Release, render_GetBuffer, render_ReleaseBuffer,
};
static void_com_class render_class = { "IAudioRenderClient", 5, render_methods, 0 };

/* ------------------------------------------------------------ IAudioClient */
static void client_destroy(void_com_object *object)
{
    audio_client *client = (audio_client *)object;
    pthread_mutex_lock(&mm_lock);
    for (uint32_t i = 0; i < MAX_CLIENTS; ++i) if (clients[i] == client) clients[i] = NULL;
    pthread_mutex_unlock(&mm_lock);
    if (client->render_guest) void_com_release((void_com_object *)void_com_host(client->render_guest));
    if (client->stream.ring) void_gfree(client->stream.ring);
    if (client->stream.staging) void_gfree(client->stream.staging);
    free(client);
}

COM_METHOD(client, QueryInterface, 3) { return mm_qi(THIS_, ARG(1), ARG(2), IID_IAudioClient_); }
COM_METHOD(client, AddRef, 1) { return void_com_addref((void_com_object *)void_com_host(THIS_)); }
COM_METHOD(client, Release, 1) { return void_com_release((void_com_object *)void_com_host(THIS_)); }
COM_METHOD(client, Initialize, 7)
{
    audio_client *client = (audio_client *)void_com_host(THIS_);
    audio_stream *s = &client->stream;
    if (s->initialized) return AUDCLNT_E_ALREADY_INITIALIZED_;
    int channels, rate, is_float;
    void_log("[wasapi] Initialize: share %u, flags %X, buffer %u, ARG4 %08X, format %08X, ARG6 %08X", ARG(1), ARG(2), ARG(3), ARG(4), ARG(5), ARG(6));
    if (!mm_parse_format(ARG(5), &channels, &rate, &is_float)) {
        if (!void_vm_readable(ARG(5), 18)) {
            /* FMOD's copy of the format lives on a lazily-committed CRT heap
             * page the host cannot read; it already validated this format
             * through IsFormatSupported, whose channels/rate/depth we cache. */
            if (s->have_want) {
                channels = s->want_channels; rate = s->want_rate; is_float = s->want_float;
            } else {
                channels = 2; rate = 48000; is_float = 1;
            }
            void_log("[wasapi] Initialize: format %08X unreadable, using %d Hz x %d ch x %s",
                     ARG(5), rate, channels, is_float ? "float32" : "pcm16");
        } else {
            void_log("[wasapi] Initialize: format %08X refused", ARG(5));
            return AUDCLNT_E_UNSUPPORTED_FORMAT_;
        }
    }
    s->channels = channels; s->rate = rate; s->is_float = is_float;
    s->bytes_per_frame = (uint32_t)(channels * (is_float ? 4 : 2));
    s->capacity = RING_FRAMES;
    s->read = s->write = s->padding = 0;
    s->ring = void_galloc(s->capacity * s->bytes_per_frame);
    s->staging = void_galloc(s->capacity * s->bytes_per_frame);
    if (!s->ring || !s->staging) return WS_E_POINTER_;
    s->initialized = 1;
    pthread_mutex_lock(&mm_lock);
    for (uint32_t i = 0; i < MAX_CLIENTS; ++i) if (!clients[i]) { clients[i] = client; break; }
    pthread_mutex_unlock(&mm_lock);
    mm_ensure_thread();
    void_log("[wasapi] stream open: %d Hz x %d ch x %s, %u-frame ring", rate, channels, is_float ? "float32" : "pcm16",
             s->capacity);
    return WS_OK_;
}
COM_METHOD(client, GetBufferSize, 2)
{
    void_log("[wasapi] IAudioClient::GetBufferSize");
    if (!ARG(1) || !void_vm_writable(ARG(1), 4)) return WS_E_POINTER_;
    MEM32(ARG(1)) = ((audio_client *)void_com_host(THIS_))->stream.capacity;
    return WS_OK_;
}
COM_METHOD(client, GetStreamLatency, 2)
{
    if (!ARG(1) || !void_vm_writable(ARG(1), 8)) return WS_E_POINTER_;
    MEM64(ARG(1)) = PERIOD_100NS;
    return WS_OK_;
}
COM_METHOD(client, GetCurrentPadding, 2)
{
    audio_client *client = (audio_client *)void_com_host(THIS_);
    if (!client->stream.initialized) return AUDCLNT_E_NOT_INITIALIZED_;
    if (!ARG(1) || !void_vm_writable(ARG(1), 4)) return WS_E_POINTER_;
    pthread_mutex_lock(&mm_lock);
    MEM32(ARG(1)) = client->stream.padding;
    pthread_mutex_unlock(&mm_lock);
    return WS_OK_;
}
COM_METHOD(client, IsFormatSupported, 4)
{
    void_log("[wasapi] IAudioClient::IsFormatSupported share=%u format=%08X closest=%08X", ARG(1), ARG(2), ARG(3));
    int channels, rate, is_float;
    if (mm_parse_format(ARG(2), &channels, &rate, &is_float)) {
        audio_stream *s = &((audio_client *)void_com_host(THIS_))->stream;
        s->want_channels = channels; s->want_rate = rate; s->want_float = is_float; s->have_want = 1;
        void_log("[wasapi] IAudioClient::IsFormatSupported: %d Hz x %d ch x %s supported", rate, channels, is_float ? "float32" : "pcm16");
        return WS_OK_;
    }
    if (ARG(3) && void_vm_writable(ARG(3), 4)) MEM32(ARG(3)) = mm_mix_format();
    return WS_S_FALSE_;
}
COM_METHOD(client, GetMixFormat, 2)
{
    void_log("[wasapi] IAudioClient::GetMixFormat");
    if (!ARG(1) || !void_vm_writable(ARG(1), 4)) return WS_E_POINTER_;
    MEM32(ARG(1)) = mm_mix_format();
    void_log("[wasapi] IAudioClient::GetMixFormat -> %08X", MEM32(ARG(1)));
    return MEM32(ARG(1)) ? WS_OK_ : WS_E_POINTER_;
}
COM_METHOD(client, GetDevicePeriod, 3)
{
    if (ARG(1) && void_vm_writable(ARG(1), 8)) MEM64(ARG(1)) = PERIOD_100NS;
    if (ARG(2) && void_vm_writable(ARG(2), 8)) MEM64(ARG(2)) = 30000;
    return WS_OK_;
}
COM_METHOD(client, Start, 1)
{
    audio_client *client = (audio_client *)void_com_host(THIS_);
    void_log("[wasapi] IAudioClient::Start");
    if (!client->stream.initialized) return AUDCLNT_E_NOT_INITIALIZED_;
    client->stream.running = 1;
    mm_ensure_thread();
    mm_signal(client->stream.event);   /* the feeder's first fill */
    return WS_OK_;
}
COM_METHOD(client, Stop, 1)
{
    audio_client *client = (audio_client *)void_com_host(THIS_);
    if (!client->stream.initialized) return AUDCLNT_E_NOT_INITIALIZED_;
    client->stream.running = 0;
    return WS_OK_;
}
COM_METHOD(client, Reset, 1)
{
    audio_client *client = (audio_client *)void_com_host(THIS_);
    if (!client->stream.initialized) return AUDCLNT_E_NOT_INITIALIZED_;
    if (client->stream.running) return AUDCLNT_E_NOT_STOPPED_;
    pthread_mutex_lock(&mm_lock);
    client->stream.padding = client->stream.read = client->stream.write = 0;
    pthread_mutex_unlock(&mm_lock);
    return WS_OK_;
}
COM_METHOD(client, SetEventHandle, 2)
{
    void_log("[wasapi] IAudioClient::SetEventHandle event=%08X", ARG(1));
    audio_client *client = (audio_client *)void_com_host(THIS_);
    if (!client->stream.initialized) return AUDCLNT_E_NOT_INITIALIZED_;
    client->stream.event = ARG(1);
    return WS_OK_;
}
COM_METHOD(client, GetService, 3)
{
    audio_client *client = (audio_client *)void_com_host(THIS_);
    uint32_t out = ARG(2);
    char text[40];
    void_guid_format(ARG(1), text);
    void_log("[wasapi] IAudioClient::GetService %s", text);
    if (!out || !void_vm_writable(out, 4)) return WS_E_POINTER_;
    MEM32(out) = 0;
    if (!void_guid_equal(ARG(1), IID_IAudioRenderClient_)) return WS_E_NOINTERFACE_;
    if (!client->render_guest) {
        render_client *render = (render_client *)calloc(1, sizeof *render);
        if (!render) return WS_E_POINTER_;
        render->client = client;
        client->render_guest = void_com_wrap(&render->com, &render_class, 0);
    }
    MEM32(out) = client->render_guest;
    void_com_addref((void_com_object *)void_com_host(client->render_guest));
    return WS_OK_;
}
static const void_fn client_methods[] = {
    client_QueryInterface, client_AddRef, client_Release, client_Initialize, client_GetBufferSize,
    client_GetStreamLatency, client_GetCurrentPadding, client_IsFormatSupported, client_GetMixFormat,
    client_GetDevicePeriod, client_Start, client_Stop, client_Reset, client_SetEventHandle, client_GetService,
};
static void_com_class client_class = { "IAudioClient", 15, client_methods, 0 };

/* -------------------------------------------------------------- IMMDevice */
/* ------------------------------------------------------------- IMMEndpoint */
static void endpoint_destroy(void_com_object *object)
{
    endpoint_object *endpoint = (endpoint_object *)object;
    if (endpoint->dev) void_com_release(&endpoint->dev->com);
}
COM_METHOD(endpoint, QueryInterface, 3) { return mm_qi(THIS_, ARG(1), ARG(2), IID_IMMEndpoint_); }
COM_METHOD(endpoint, AddRef, 1) { return void_com_addref((void_com_object *)void_com_host(THIS_)); }
COM_METHOD(endpoint, Release, 1) { return void_com_release((void_com_object *)void_com_host(THIS_)); }
COM_METHOD(endpoint, GetDataFlow, 2)
{
    uint32_t out = ARG(1);
    endpoint_object *endpoint = (endpoint_object *)void_com_host(THIS_);
    void_log("[wasapi] IMMEndpoint::GetDataFlow -> %d", endpoint->flow);
    if (!out || !void_vm_writable(out, 4)) return WS_E_POINTER_;
    MEM32(out) = (uint32_t)endpoint->flow;
    return WS_OK_;
}
COM_METHOD(endpoint, GetVisibility, 2)
{
    uint32_t out = ARG(1);
    void_log("[wasapi] IMMEndpoint::GetVisibility -> visible");
    if (!out || !void_vm_writable(out, 4)) return WS_E_POINTER_;
    MEM32(out) = 1;
    return WS_OK_;
}
static const void_fn endpoint_methods[] = {
    endpoint_QueryInterface, endpoint_AddRef, endpoint_Release, endpoint_GetDataFlow, endpoint_GetVisibility,
};
static void_com_class endpoint_class = { "IMMEndpoint", 5, endpoint_methods, 0 };

COM_METHOD(device, QueryInterface, 3)
{
    void_log("[wasapi] IMMDevice::QueryInterface this=%08X", THIS_);
    if (ARG(2) && void_vm_writable(ARG(2), 4) && void_guid_equal(ARG(1), IID_IMMEndpoint_)) {
        device_object *dev = (device_object *)void_com_host(THIS_);
        endpoint_object *endpoint = (endpoint_object *)calloc(1, sizeof *endpoint);
        if (!endpoint) return WS_E_POINTER_;
        endpoint->com.destroy = endpoint_destroy;
        endpoint->dev = dev;
        endpoint->flow = dev->flow;
        void_com_addref(&dev->com);
        MEM32(ARG(2)) = void_com_wrap(&endpoint->com, &endpoint_class, 0);
        return WS_OK_;
    }
    return mm_qi(THIS_, ARG(1), ARG(2), IID_IMMDevice_);
}
COM_METHOD(device, AddRef, 1) { return void_com_addref((void_com_object *)void_com_host(THIS_)); }
COM_METHOD(device, Release, 1) { void_log("[wasapi] IMMDevice::Release this=%08X", THIS_); return void_com_release((void_com_object *)void_com_host(THIS_)); }
COM_METHOD(device, Activate, 5)
{
    uint32_t out = ARG(4);
    char text[40];
    void_guid_format(ARG(1), text);
    void_log("[wasapi] IMMDevice::Activate %s", text);
    if (!out || !void_vm_writable(out, 4)) return WS_E_POINTER_;
    MEM32(out) = 0;
    if (!void_guid_equal(ARG(1), IID_IAudioClient_) && !void_guid_equal(ARG(1), IID_IUnknown_))
        return WS_E_NOINTERFACE_;
    audio_client *client = (audio_client *)calloc(1, sizeof *client);
    if (!client) return WS_E_POINTER_;
    client->com.destroy = client_destroy;
    MEM32(out) = void_com_wrap(&client->com, &client_class, 0);
    return WS_OK_;
}
COM_METHOD(device, OpenPropertyStore, 3)
{
    uint32_t out = ARG(2);
    void_log("[wasapi] IMMDevice::OpenPropertyStore access=%u", ARG(1));
    if (!out || !void_vm_writable(out, 4)) return WS_E_POINTER_;
    store_object *store = (store_object *)calloc(1, sizeof *store);
    if (!store) return WS_E_POINTER_;
    MEM32(out) = void_com_wrap(&store->com, &store_class, 0);
    return WS_OK_;
}
COM_METHOD(device, GetId, 2)
{
    void_log("[wasapi] IMMDevice::GetId this=%08X", THIS_);
    if (!ARG(1) || !void_vm_writable(ARG(1), 4)) return WS_E_POINTER_;
    MEM32(ARG(1)) = mm_alloc_string("{0.0.0.00000000}.{android-audio}", 1);
    return WS_OK_;
}
COM_METHOD(device, GetState, 2)
{
    void_log("[wasapi] IMMDevice::GetState this=%08X", THIS_);
    if (!ARG(1) || !void_vm_writable(ARG(1), 4)) return WS_E_POINTER_;
    MEM32(ARG(1)) = DEVICE_STATE_ACTIVE_;
    return WS_OK_;
}
static const void_fn device_methods[] = {
    device_QueryInterface, device_AddRef, device_Release, device_Activate, device_OpenPropertyStore,
    device_GetId, device_GetState,
};
static void_com_class device_class = { "IMMDevice", 7, device_methods, 0 };

/* ---------------------------------------------------- IMMDeviceCollection */
COM_METHOD(collection, QueryInterface, 3) { return mm_qi(THIS_, ARG(1), ARG(2), IID_IMMDeviceCollection_); }
COM_METHOD(collection, AddRef, 1) { return void_com_addref((void_com_object *)void_com_host(THIS_)); }
COM_METHOD(collection, Release, 1) { return void_com_release((void_com_object *)void_com_host(THIS_)); }
COM_METHOD(collection, GetCount, 2)
{
    if (!ARG(1) || !void_vm_writable(ARG(1), 4)) return WS_E_POINTER_;
    MEM32(ARG(1)) = 1;
    return WS_OK_;
}
COM_METHOD(collection, Item, 3)
{
    void_log("[wasapi] IMMDeviceCollection::Item index=%u", ARG(1));
    uint32_t out = ARG(2);
    if (!out || !void_vm_writable(out, 4)) return WS_E_POINTER_;
    MEM32(out) = 0;
    if (ARG(1) != 0) return WS_E_INVALIDARG_;
    device_object *device = (device_object *)calloc(1, sizeof *device);
    { collection_object *collection = (collection_object *)void_com_host(THIS_); device->flow = collection && collection->flow == 1 ? 1 : 0; }
    if (!device) return WS_E_POINTER_;
    MEM32(out) = void_com_wrap(&device->com, &device_class, 0);
    return WS_OK_;
}
static const void_fn collection_methods[] = {
    collection_QueryInterface, collection_AddRef, collection_Release, collection_GetCount, collection_Item,
};
static void_com_class collection_class = { "IMMDeviceCollection", 5, collection_methods, 0 };

/* ------------------------------------------------- IMMDeviceEnumerator */
static uint32_t mm_new_device(void)
{
    device_object *device = (device_object *)calloc(1, sizeof *device);
    if (!device) return 0;
    return void_com_wrap(&device->com, &device_class, 0);
}

COM_METHOD(enumerator, QueryInterface, 3) { return mm_qi(THIS_, ARG(1), ARG(2), IID_IMMDeviceEnumerator_); }
COM_METHOD(enumerator, AddRef, 1) { return void_com_addref((void_com_object *)void_com_host(THIS_)); }
COM_METHOD(enumerator, Release, 1) { void_log("[wasapi] IMMDeviceEnumerator::Release this=%08X", THIS_); return void_com_release((void_com_object *)void_com_host(THIS_)); }
COM_METHOD(enumerator, EnumAudioEndpoints, 4)
{
    uint32_t out = ARG(3);
    if (!out || !void_vm_writable(out, 4)) return WS_E_POINTER_;
    collection_object *collection = (collection_object *)calloc(1, sizeof *collection);
    if (!collection) return WS_E_POINTER_;
    collection->flow = (int)ARG(1);
    MEM32(out) = void_com_wrap(&collection->com, &collection_class, 0);
    return WS_OK_;
}
COM_METHOD(enumerator, GetDefaultAudioEndpoint, 4)
{
    uint32_t out = ARG(3);
    void_log("[wasapi] GetDefaultAudioEndpoint flow=%u role=%u", ARG(1), ARG(2));
    if (!out || !void_vm_writable(out, 4)) return WS_E_POINTER_;
    MEM32(out) = 0;
    /* Capture (flow 1): we have no microphone. Answering with the render
     * device made FMOD write through a null guest pointer right after this
     * call; not-found is the answer a device without a mic gives. */
    if (ARG(1) != 0) {
        void_log("[wasapi] GetDefaultAudioEndpoint: capture refused (not found)");
        return WS_E_NOTFOUND_;
    }
    MEM32(out) = mm_new_device();
    void_log("[wasapi] GetDefaultAudioEndpoint: render guest=%08X", MEM32(out));
    return MEM32(out) ? WS_OK_ : WS_E_POINTER_;
}
COM_METHOD(enumerator, GetDevice, 3)
{
    uint32_t out = ARG(2);
    if (!out || !void_vm_writable(out, 4)) return WS_E_POINTER_;
    MEM32(out) = mm_new_device();
    return MEM32(out) ? WS_OK_ : WS_E_POINTER_;
}
COM_METHOD(enumerator, RegisterEndpointNotificationCallback, 2) { return WS_OK_; }
COM_METHOD(enumerator, UnregisterEndpointNotificationCallback, 2) { return WS_OK_; }
static const void_fn enumerator_methods[] = {
    enumerator_QueryInterface, enumerator_AddRef, enumerator_Release, enumerator_EnumAudioEndpoints,
    enumerator_GetDefaultAudioEndpoint, enumerator_GetDevice, enumerator_RegisterEndpointNotificationCallback,
    enumerator_UnregisterEndpointNotificationCallback,
};
static void_com_class enumerator_class = { "IMMDeviceEnumerator", 8, enumerator_methods, 0 };

uint32_t void_wasapi_create(uint32_t iid, uint32_t out)
{
    if (!out || !void_vm_writable(out, 4)) return WS_E_POINTER_;
    MEM32(out) = 0;
    if (iid && !void_guid_equal(iid, IID_IUnknown_) && !void_guid_equal(iid, IID_IMMDeviceEnumerator_)) {
        void_log("[wasapi] CoCreateInstance: unsupported iid");
        return WS_E_NOINTERFACE_;
    }
    enumerator_object *object = (enumerator_object *)calloc(1, sizeof *object);
    if (!object) return WS_E_POINTER_;
    MEM32(out) = void_com_wrap(&object->com, &enumerator_class, 0);
    void_log("[wasapi] MMDeviceEnumerator ready");
    return WS_OK_;
}

int void_wasapi_is_enumerator(uint32_t clsid)
{
    return void_guid_equal(clsid, CLSID_MMDeviceEnumerator_);
}
