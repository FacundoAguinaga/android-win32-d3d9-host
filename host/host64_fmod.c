/* FMOD (the low-level API, C++ symbols of fmod.dll) for the 64-bit host, without an audio device.
 *
 * Nothing is mixed or heard: the objects behave as FMOD's do so that a game's audio code runs and finishes its work.
 * A sound has a length (read from the file or memory image: WAV and Ogg Vorbis), a channel plays it against a clock, a
 * channel that reaches the end of a non-looping sound ends, its handle becomes invalid and the end callback is called
 * from System::update, as FMOD does. Objects are 16 bytes of guest memory, [index][magic]; the guest only passes them
 * back. A real output (OpenAL) would hook playSound / the mixer here.
 *
 * Member functions: `this` in rcx, then the Win64 argument slots. A float passed by value in argument position p < 4 is in
 * xmm_p (position counts `this`). FMOD_RESULT comes back in eax. */
#include "host64.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#undef A0
#undef A1
#undef A2
#undef A3
#define A0(c) ((c)->rdx)            /* the first argument after this */
#define A1(c) ((c)->r8)
#define A2(c) ((c)->r9)
#define A3(c) fm_stack((c), 4)
#define A4(c) fm_stack((c), 5)
#define A5(c) fm_stack((c), 6)
#define A6(c) fm_stack((c), 7)

#define FM_OK 0
/* What System::getVersion reports: the library's own version (2.01.10, the fmod.dll a game ships), never less than the
 * headers the game was built with. A game compares it against the minimum it needs and gives up on sound below it. */
#define FM_LIBRARY_VERSION 0x00020110u
#define FM_ERR_INVALID_HANDLE 36
#define FM_ERR_INVALID_PARAM 31
#define FM_ERR_FILE_NOTFOUND 23
#define FM_ERR_MEMORY 38

#define FM_MODE_LOOP_NORMAL 0x2u
#define FM_MODE_OPENMEMORY 0x800u
#define FM_TIMEUNIT_MS 1u
#define FM_TIMEUNIT_PCM 2u
#define FM_TIMEUNIT_PCMBYTES 4u

extern uint8_t *void_files64_read(const char *guest, size_t *size);

static uint64_t fm_stack(CPU *c, int i) {
    const uint64_t *w = (const uint64_t *)void_guest64_mapped(c->rsp + 8 + 8ull * (uint64_t)i, 8);
    return w ? *w : 0;
}
static float fm_xmm(CPU *c, int i) { return c->xmm[i].f32[0]; }
static void *fm_ptr(uint64_t va, uint64_t n) { return va ? void_guest64_mapped(va, n) : NULL; }
static void fm_put32(uint64_t va, uint32_t v) { uint32_t *p = (uint32_t *)fm_ptr(va, 4); if (p) *p = v; }
static void fm_put64(uint64_t va, uint64_t v) { uint64_t *p = (uint64_t *)fm_ptr(va, 8); if (p) *p = v; }
static void fm_putf(uint64_t va, float v) { float *p = (float *)fm_ptr(va, 4); if (p) *p = v; }
static void fm_put8(uint64_t va, int v) { uint8_t *p = (uint8_t *)fm_ptr(va, 1); if (p) *p = (uint8_t)(v != 0); }
static uint64_t fm_now_ms(void) { return qpc() / (qpf() / 1000); }

enum { K_NONE, K_SYSTEM, K_SOUND, K_CHANNEL, K_GROUP, K_REVERB };

typedef struct fm_obj {
    int kind, dead;
    uint64_t va, died_ms;
    /* ChannelControl state (channels and groups) */
    float volume, pitch, pan, level3d, cone[3], mindist, maxdist, occl[2], spread, pos[3], vel[3], coneori[3];
    int mute, paused, stop_channels;
    uint32_t mode;
    uint64_t userdata, callback, delay_start, delay_end;
    int ended_pending;
    /* Channel */
    struct fm_obj *sound, *group;
    uint64_t base_ms;               /* wall clock at base_pos */
    uint32_t base_pos;              /* position in ms when last started, paused or moved */
    float freq;
    int priority, loopcount, index;
    /* Sound */
    uint32_t length_ms, length_pcm, length_bytes, loop_points[4];
    int channels, bits, ntype, nformat;
    float def_freq; int def_priority;
    int nsync; struct { uint32_t offset; char name[64]; } sync[32];
    uint8_t *lock_buf;
    /* ChannelGroup */
    char name[64]; struct fm_obj *parent;
    /* Reverb3D */
    int active;
    /* System */
    uint32_t header_version; int maxch, rate, speakermode;
    float listener_pos[8][12];
    float doppler, distfactor, rolloff;
} fm_obj;

#define MAXOBJ 16384
static fm_obj *g_fm[MAXOBJ];
static int g_fm_hint = 1;
static fm_obj *g_fm_system, *g_fm_master;
static fm_obj *g_chan_slot[4096];   /* getChannel(index) */

static fm_obj *fm_new(int kind) {
    for (int n = 0; n < MAXOBJ; n++) {
        int i = (g_fm_hint + n) % MAXOBJ;
        if (!i || g_fm[i]) continue;
        fm_obj *o = (fm_obj *)calloc(1, sizeof *o);
        uint64_t va = void_heap64_alloc(16, 1);
        uint64_t *h = (uint64_t *)fm_ptr(va, 16);
        if (!o || !h) { free(o); return NULL; }
        h[0] = (uint64_t)i; h[1] = 0x464D4F44ull;
        o->kind = kind; o->va = va;
        o->volume = 1.0f; o->pitch = 1.0f; o->level3d = 1.0f; o->cone[0] = o->cone[1] = 360.0f; o->cone[2] = 1.0f;
        o->mindist = 1.0f; o->maxdist = 10000.0f;
        o->mode = 0x1u | 0x8u;                                                          /* FMOD_LOOP_OFF | FMOD_2D */
        o->loopcount = -1; o->freq = 44100.0f; o->def_freq = 44100.0f; o->def_priority = 128; o->priority = 128;
        o->index = -1;
        g_fm[i] = o; g_fm_hint = i + 1;
        return o;
    }
    return NULL;
}
static fm_obj *fm_get(uint64_t va, int kind) {
    const uint64_t *h = (const uint64_t *)fm_ptr(va, 16);
    if (!h || h[1] != 0x464D4F44ull || h[0] == 0 || h[0] >= MAXOBJ) return NULL;
    fm_obj *o = g_fm[h[0]];
    if (!o || o->va != va || o->dead) return NULL;
    if (kind == K_NONE) return o;
    if (kind == -1) return o->kind == K_CHANNEL || o->kind == K_GROUP ? o : NULL;     /* a ChannelControl */
    return o->kind == kind ? o : NULL;
}
static void fm_free(fm_obj *o) {
    uint64_t *h = (uint64_t *)fm_ptr(o->va, 16);
    int i = h ? (int)h[0] : 0;
    if (h) memset(h, 0, 16);
    void_heap64_free(o->va);
    if (i > 0 && i < MAXOBJ && g_fm[i] == o) g_fm[i] = NULL;
    free(o->lock_buf);
    free(o);
}

/* ---- sound lengths ---- */
static uint32_t rd32le(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static uint16_t rd16le(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
/* head: the first bytes, tail: the last bytes (may be the same buffer), total: the size of the whole. */
static void probe(fm_obj *s, const uint8_t *head, size_t hn, const uint8_t *tail, size_t tn, uint64_t total) {
    s->length_bytes = (uint32_t)total;
    if (hn >= 44 && !memcmp(head, "RIFF", 4) && !memcmp(head + 8, "WAVE", 4)) {
        uint32_t rate = 0, data = 0; int ch = 0, bits = 0;
        for (size_t p = 12; p + 8 <= hn;) {
            uint32_t sz = rd32le(head + p + 4);
            if (!memcmp(head + p, "fmt ", 4) && p + 24 <= hn) { ch = rd16le(head + p + 10); rate = rd32le(head + p + 12); bits = rd16le(head + p + 22); }
            if (!memcmp(head + p, "data", 4)) { data = sz; if ((uint64_t)p + 8 + sz > total) data = (uint32_t)(total - p - 8); break; }
            p += 8 + sz + (sz & 1);
        }
        if (rate && ch && bits >= 8) {
            s->channels = ch; s->bits = bits; s->def_freq = (float)rate;
            s->length_pcm = data / (uint32_t)(ch * bits / 8);
            s->length_ms = (uint32_t)((uint64_t)s->length_pcm * 1000 / rate);
            s->nformat = 2; s->ntype = 12;                                          /* PCM16 (approx), WAV */
            return;
        }
    }
    if (hn >= 64 && !memcmp(head, "OggS", 4)) {
        uint32_t rate = 0; int ch = 0;
        size_t nseg = head[26], off = 27 + nseg;
        if (off + 16 <= hn && !memcmp(head + off + 1, "vorbis", 6)) { ch = head[off + 11]; rate = rd32le(head + off + 12); }
        int64_t gp = -1;
        for (size_t i = tn >= 14 ? tn - 14 : 0; i > 0 && gp < 0; i--)
            if (!memcmp(tail + i, "OggS", 4)) { uint64_t g = 0; for (int k = 7; k >= 0; k--) g = g << 8 | tail[i + 6 + k]; gp = (int64_t)g; }
        if (rate && gp > 0) {
            s->channels = ch; s->bits = 16; s->def_freq = (float)rate;
            s->length_pcm = (uint32_t)gp;
            s->length_ms = (uint32_t)((uint64_t)gp * 1000 / rate);
            s->nformat = 2; s->ntype = 9;                                           /* OGGVORBIS */
            return;
        }
    }
    s->channels = 2; s->bits = 16; s->length_ms = 1000; s->length_pcm = 44100;     /* unknown format: a second of stereo */
}

/* ---- channel clock ---- */
static uint32_t chan_pos(fm_obj *ch) {
    uint32_t p = ch->base_pos;
    if (!ch->paused) p += (uint32_t)((double)(fm_now_ms() - ch->base_ms) * (ch->pitch > 0 ? ch->pitch : 1.0f));
    return p;
}
static void chan_set_pos(fm_obj *ch, uint32_t ms) { ch->base_pos = ms; ch->base_ms = fm_now_ms(); }
static int chan_looping(fm_obj *ch) { return (ch->mode & FM_MODE_LOOP_NORMAL) && ch->loopcount != 0; }
static int chan_finished(fm_obj *ch) {
    if (ch->dead) return 0;
    if (ch->ended_pending) return 1;
    if (!ch->sound || ch->paused || chan_looping(ch)) return 0;
    return chan_pos(ch) >= ch->sound->length_ms;
}
static void chan_end(fm_obj *ch) {                              /* the channel's life is over; the callback follows in update */
    ch->ended_pending = 1;
}

/* ---- shims ---- */
#define SHIM(name) static void name(CPU *c)
#define RET(v) do { c->rax = (uint32_t)(v); } while (0)

SHIM(fm_Memory_Initialize) { RET(FM_OK); }
SHIM(fm_Thread_SetAttributes) { RET(FM_OK); }
SHIM(fm_System_Create) {                                         /* FMOD_SYSTEM **system, unsigned headerversion */
    fm_obj *s = fm_new(K_SYSTEM);
    if (!s) { RET(FM_ERR_MEMORY); return; }
    s->header_version = (uint32_t)c->rdx; s->rate = 48000; s->speakermode = 3; s->maxch = 64;
    s->doppler = 1.0f; s->distfactor = 1.0f; s->rolloff = 1.0f;
    fm_put64(c->rcx, s->va);
    g_fm_system = s;
    g_fm_master = fm_new(K_GROUP);
    if (g_fm_master) strcpy(g_fm_master->name, "master");
    RET(FM_OK);
}

/* System */
SHIM(sys_release) { fm_obj *s = fm_get(c->rcx, K_SYSTEM); if (s == g_fm_system) g_fm_system = NULL; RET(s ? FM_OK : FM_ERR_INVALID_HANDLE); }
SHIM(sys_init) { fm_obj *s = fm_get(c->rcx, K_SYSTEM); if (!s) { RET(FM_ERR_INVALID_HANDLE); return; } s->maxch = (int)A0(c); RET(FM_OK); }
SHIM(sys_getVersion) { fm_obj *s = fm_get(c->rcx, K_SYSTEM); if (!s) { RET(FM_ERR_INVALID_HANDLE); return; } fm_put32(A0(c), s->header_version > FM_LIBRARY_VERSION ? s->header_version : FM_LIBRARY_VERSION); RET(FM_OK); }
SHIM(sys_getOutput) { fm_put32(A0(c), 2); RET(FM_OK); }                                   /* FMOD_OUTPUTTYPE_NOSOUND */
SHIM(sys_getSoftwareChannels) { fm_put32(A0(c), 64); RET(FM_OK); }
SHIM(sys_getSoftwareFormat) { fm_obj *s = fm_get(c->rcx, K_SYSTEM); fm_put32(A0(c), s ? (uint32_t)s->rate : 48000); fm_put32(A1(c), s ? (uint32_t)s->speakermode : 3); fm_put32(A2(c), 0); RET(FM_OK); }
SHIM(sys_setSoftwareFormat) { fm_obj *s = fm_get(c->rcx, K_SYSTEM); if (s) { s->rate = (int)A0(c); s->speakermode = (int)A1(c); } RET(FM_OK); }
SHIM(sys_getAdvancedSettings) { uint32_t *p = (uint32_t *)fm_ptr(A0(c), 4); if (p) { uint32_t sz = *p; void *q = fm_ptr(A0(c), sz); if (q && sz >= 4 && sz < 4096) { memset(q, 0, sz); *(uint32_t *)q = sz; } } RET(FM_OK); }
SHIM(sys_getDriverInfo) {                                        /* id, name, namelen, guid, rate, speakermode, channels */
    int len = (int)A2(c);
    char *n = (char *)fm_ptr(A1(c), len > 0 ? (uint64_t)len : 1);
    if (n && len > 0) snprintf(n, (size_t)len, "No sound");
    uint8_t *g = (uint8_t *)fm_ptr(A3(c), 16); if (g) memset(g, 0, 16);
    fm_put32(A4(c), 48000); fm_put32(A5(c), 3); fm_put32(A6(c), 2);
    RET(FM_OK);
}
SHIM(sys_set3DSettings) { fm_obj *s = fm_get(c->rcx, K_SYSTEM); if (s) { s->doppler = fm_xmm(c, 1); s->distfactor = fm_xmm(c, 2); s->rolloff = fm_xmm(c, 3); } RET(s ? FM_OK : FM_ERR_INVALID_HANDLE); }
SHIM(sys_setGeometrySettings) { RET(FM_OK); }
SHIM(sys_set3DListenerAttributes) {                              /* listener, pos, vel, forward, up */
    fm_obj *s = fm_get(c->rcx, K_SYSTEM);
    int l = (int)A0(c);
    if (!s || l < 0 || l >= 8) { RET(s ? FM_ERR_INVALID_PARAM : FM_ERR_INVALID_HANDLE); return; }
    uint64_t v[4] = { A1(c), A2(c), A3(c), A4(c) };
    for (int i = 0; i < 4; i++) { const float *f = (const float *)fm_ptr(v[i], 12); if (f) memcpy(&s->listener_pos[l][i * 3], f, 12); }
    RET(FM_OK);
}
SHIM(sys_get3DListenerAttributes) {
    fm_obj *s = fm_get(c->rcx, K_SYSTEM);
    int l = (int)A0(c);
    if (!s || l < 0 || l >= 8) { RET(s ? FM_ERR_INVALID_PARAM : FM_ERR_INVALID_HANDLE); return; }
    uint64_t v[4] = { A1(c), A2(c), A3(c), A4(c) };
    for (int i = 0; i < 4; i++) { float *f = (float *)fm_ptr(v[i], 12); if (f) memcpy(f, &s->listener_pos[l][i * 3], 12); }
    RET(FM_OK);
}
SHIM(sys_getMasterChannelGroup) { fm_put64(A0(c), g_fm_master ? g_fm_master->va : 0); RET(g_fm_master ? FM_OK : FM_ERR_INVALID_HANDLE); }
SHIM(sys_createChannelGroup) {
    fm_obj *g = fm_new(K_GROUP);
    if (!g) { RET(FM_ERR_MEMORY); return; }
    const char *n = (const char *)fm_ptr(A0(c), 1);
    if (n) snprintf(g->name, sizeof g->name, "%s", n);
    g->parent = g_fm_master;
    fm_put64(A1(c), g->va);
    RET(FM_OK);
}
SHIM(sys_createReverb3D) { fm_obj *r = fm_new(K_REVERB); if (!r) { RET(FM_ERR_MEMORY); return; } r->active = 1; fm_put64(A0(c), r->va); RET(FM_OK); }
SHIM(sys_createSound) {                                          /* name or data, mode, exinfo, sound** */
    fm_obj *sys = fm_get(c->rcx, K_SYSTEM);
    if (!sys) { RET(FM_ERR_INVALID_HANDLE); return; }
    uint32_t mode = (uint32_t)A1(c);
    fm_obj *s = fm_new(K_SOUND);
    if (!s) { RET(FM_ERR_MEMORY); return; }
    s->mode = mode;
    const uint8_t *exinfo = (const uint8_t *)fm_ptr(A2(c), 8);
    uint32_t exlen = exinfo ? rd32le(exinfo + 4) : 0;            /* FMOD_CREATESOUNDEXINFO: cbsize, length */
    if (mode & FM_MODE_OPENMEMORY) {
        const uint8_t *d = (const uint8_t *)fm_ptr(A0(c), exlen ? exlen : 1);
        if (!d) { fm_free(s); RET(FM_ERR_INVALID_PARAM); return; }
        probe(s, d, exlen, d, exlen, exlen);
    } else {
        const char *guest = (const char *)fm_ptr(A0(c), 1);
        size_t total = 0;
        uint8_t *d = guest ? void_files64_read(guest, &total) : NULL;   /* the folder, or the game's stored ZIP */
        if (!d) { fm_free(s); RET(FM_ERR_FILE_NOTFOUND); return; }
        size_t hn = total < 4096 ? total : 4096, tn = total < 65536 ? total : 65536;
        probe(s, d, hn, d + total - tn, tn, (uint64_t)total);
        free(d);
    }
    if (mode & FM_MODE_LOOP_NORMAL) s->loopcount = -1;
    fm_put64(A3(c), s->va);
    RET(FM_OK);
}
SHIM(sys_playSound) {                                            /* sound, channelgroup, paused, channel** */
    fm_obj *snd = fm_get(A0(c), K_SOUND);
    if (!snd) { RET(FM_ERR_INVALID_HANDLE); return; }
    fm_obj *ch = fm_new(K_CHANNEL);
    if (!ch) { RET(FM_ERR_MEMORY); return; }
    ch->sound = snd; ch->group = fm_get(A1(c), K_GROUP); ch->paused = (A2(c) & 0xFF) != 0;
    ch->mode = snd->mode; ch->loopcount = snd->loopcount; ch->freq = snd->def_freq; ch->priority = snd->def_priority;
    ch->mindist = snd->mindist; ch->maxdist = snd->maxdist;
    chan_set_pos(ch, 0);
    for (int i = 0; i < 4096; i++) if (!g_chan_slot[i] || g_chan_slot[i]->dead) { g_chan_slot[i] = ch; ch->index = i; break; }
    fm_put64(A3(c), ch->va);
    RET(FM_OK);
}
SHIM(sys_getChannel) {
    int i = (int)A0(c);
    fm_obj *ch = i >= 0 && i < 4096 ? g_chan_slot[i] : NULL;
    if (!ch || ch->dead) { fm_put64(A1(c), 0); RET(FM_ERR_INVALID_HANDLE); return; }
    fm_put64(A1(c), ch->va); RET(FM_OK);
}
SHIM(sys_getChannelsPlaying) {
    int n = 0;
    for (int i = 0; i < 4096; i++) { fm_obj *ch = g_chan_slot[i]; if (ch && !ch->dead && !ch->ended_pending) n++; }
    fm_put32(A0(c), (uint32_t)n); fm_put32(A1(c), (uint32_t)n); RET(FM_OK);
}
SHIM(sys_getCPUUsage) { fm_putf(A0(c), 0); fm_putf(A1(c), 0); fm_putf(A2(c), 0); fm_putf(A3(c), 0); fm_putf(A4(c), 0); RET(FM_OK); }
SHIM(sys_update) {
    uint64_t now = fm_now_ms();
    for (int i = 0; i < 4096; i++) {                             /* natural ends */
        fm_obj *ch = g_chan_slot[i];
        if (ch && !ch->dead && chan_finished(ch)) chan_end(ch);
    }
    for (int i = 1; i < MAXOBJ; i++) {                           /* end callbacks, then the handle dies */
        fm_obj *ch = g_fm[i];
        if (!ch || ch->kind != K_CHANNEL || ch->dead || !ch->ended_pending) continue;
        ch->dead = 1; ch->died_ms = now;
        if (ch->index >= 0 && g_chan_slot[ch->index] == ch) g_chan_slot[ch->index] = NULL;
        if (ch->callback) {
            uint64_t args[5] = { ch->va, 0 /* CHANNEL */, 0 /* END */, 0, 0 };
            void_thread64_t *t = void_thread64_current();
            if (t) void_call_guest64(t->cpu, ch->callback, args, 5, 0);
        }
    }
    for (int i = 1; i < MAXOBJ; i++) {                           /* dead handles are kept a few seconds: a stale one fails, not crashes */
        fm_obj *o = g_fm[i];
        if (o && o->dead && now - o->died_ms > 5000) fm_free(o);
    }
    RET(FM_OK);
}

/* Sound */
#define SOUND(o) fm_obj *o = fm_get(c->rcx, K_SOUND); if (!o) { RET(FM_ERR_INVALID_HANDLE); return; }
SHIM(snd_release) { SOUND(s) for (int i = 1; i < MAXOBJ; i++) if (g_fm[i] && g_fm[i]->kind == K_CHANNEL && g_fm[i]->sound == s) { g_fm[i]->sound = NULL; chan_end(g_fm[i]); } s->dead = 1; s->died_ms = fm_now_ms(); RET(FM_OK); }
SHIM(snd_getSystemObject) { SOUND(s) (void)s; fm_put64(A0(c), g_fm_system ? g_fm_system->va : 0); RET(FM_OK); }
SHIM(snd_getLength) { SOUND(s) uint32_t u = (uint32_t)A1(c); fm_put32(A0(c), u == FM_TIMEUNIT_PCM ? s->length_pcm : u == FM_TIMEUNIT_PCMBYTES ? s->length_pcm * (uint32_t)(s->channels * s->bits / 8) : u == 0x80000000u ? s->length_bytes : s->length_ms); RET(FM_OK); }
SHIM(snd_getFormat) { SOUND(s) fm_put32(A0(c), (uint32_t)s->ntype); fm_put32(A1(c), (uint32_t)s->nformat); fm_put32(A2(c), (uint32_t)s->channels); fm_put32(A3(c), (uint32_t)s->bits); RET(FM_OK); }
SHIM(snd_getMode) { SOUND(s) fm_put32(A0(c), s->mode); RET(FM_OK); }
SHIM(snd_setMode) { SOUND(s) s->mode = (uint32_t)A0(c); RET(FM_OK); }
SHIM(snd_getLoopCount) { SOUND(s) fm_put32(A0(c), (uint32_t)s->loopcount); RET(FM_OK); }
SHIM(snd_setLoopCount) { SOUND(s) s->loopcount = (int)A0(c); RET(FM_OK); }
SHIM(snd_setLoopPoints) { SOUND(s) s->loop_points[0] = (uint32_t)A0(c); s->loop_points[1] = (uint32_t)A1(c); s->loop_points[2] = (uint32_t)A2(c); s->loop_points[3] = (uint32_t)A3(c); RET(FM_OK); }
SHIM(snd_getDefaults) { SOUND(s) fm_putf(A0(c), s->def_freq); fm_put32(A1(c), (uint32_t)s->def_priority); RET(FM_OK); }
SHIM(snd_setDefaults) { SOUND(s) s->def_freq = fm_xmm(c, 1); s->def_priority = (int)A1(c); RET(FM_OK); }
SHIM(snd_get3DConeSettings) { SOUND(s) fm_putf(A0(c), s->cone[0]); fm_putf(A1(c), s->cone[1]); fm_putf(A2(c), s->cone[2]); RET(FM_OK); }
SHIM(snd_set3DConeSettings) { SOUND(s) s->cone[0] = fm_xmm(c, 1); s->cone[1] = fm_xmm(c, 2); s->cone[2] = fm_xmm(c, 3); RET(FM_OK); }
SHIM(snd_get3DMinMaxDistance) { SOUND(s) fm_putf(A0(c), s->mindist); fm_putf(A1(c), s->maxdist); RET(FM_OK); }
SHIM(snd_set3DMinMaxDistance) { SOUND(s) s->mindist = fm_xmm(c, 1); s->maxdist = fm_xmm(c, 2); RET(FM_OK); }
SHIM(snd_getNumSyncPoints) { SOUND(s) fm_put32(A0(c), (uint32_t)s->nsync); RET(FM_OK); }
SHIM(snd_getSyncPoint) { SOUND(s) int i = (int)A0(c); if (i < 0 || i >= s->nsync) { RET(FM_ERR_INVALID_PARAM); return; } fm_put64(A1(c), (uint64_t)(i + 1)); RET(FM_OK); }
SHIM(snd_getSyncPointInfo) {                                     /* point, name, namelen, offset, offsettype */
    SOUND(s)
    int i = (int)A0(c) - 1;
    if (i < 0 || i >= s->nsync) { RET(FM_ERR_INVALID_PARAM); return; }
    int len = (int)A2(c);
    char *n = (char *)fm_ptr(A1(c), len > 0 ? (uint64_t)len : 1);
    if (n && len > 0) snprintf(n, (size_t)len, "%s", s->sync[i].name);
    fm_put32(A3(c), s->sync[i].offset);
    RET(FM_OK);
}
SHIM(snd_addSyncPoint) {                                         /* offset, offsettype, name, point** */
    SOUND(s)
    if (s->nsync >= 32) { RET(FM_ERR_MEMORY); return; }
    s->sync[s->nsync].offset = (uint32_t)A0(c);
    const char *n = (const char *)fm_ptr(A2(c), 1);
    snprintf(s->sync[s->nsync].name, sizeof s->sync[0].name, "%s", n ? n : "");
    s->nsync++;
    fm_put64(A3(c), (uint64_t)s->nsync);
    RET(FM_OK);
}
SHIM(snd_deleteSyncPoint) { SOUND(s) int i = (int)A0(c) - 1; if (i >= 0 && i < s->nsync) { memmove(&s->sync[i], &s->sync[i + 1], (size_t)(s->nsync - i - 1) * sizeof s->sync[0]); s->nsync--; } RET(FM_OK); }
SHIM(snd_lock) {                                                 /* offset, length, ptr1, ptr2, len1, len2 */
    SOUND(s)
    uint32_t len = (uint32_t)A1(c);
    uint64_t va = void_heap64_alloc(len ? len : 1, 1);           /* scratch the caller fills; nothing consumes it */
    s->lock_buf = NULL;
    fm_put64(A2(c), va); fm_put64(A3(c), 0); fm_put32(A4(c), len); fm_put32(A5(c), 0);
    RET(va ? FM_OK : FM_ERR_MEMORY);
}
SHIM(snd_unlock) { SOUND(s) (void)s; if (A0(c)) void_heap64_free(A0(c)); RET(FM_OK); }

/* ChannelControl: channels and groups */
#define CC(o) fm_obj *o = fm_get(c->rcx, -1); if (!o) { RET(FM_ERR_INVALID_HANDLE); return; }
SHIM(cc_stop) { CC(o) if (o->kind == K_CHANNEL) chan_end(o); else for (int i = 1; i < MAXOBJ; i++) if (g_fm[i] && g_fm[i]->kind == K_CHANNEL && g_fm[i]->group == o) chan_end(g_fm[i]); RET(FM_OK); }
SHIM(cc_getSystemObject) { CC(o) (void)o; fm_put64(A0(c), g_fm_system ? g_fm_system->va : 0); RET(FM_OK); }
SHIM(cc_isPlaying) { CC(o) fm_put8(A0(c), o->kind == K_CHANNEL ? !chan_finished(o) && !o->ended_pending : 0); RET(FM_OK); }
SHIM(cc_getAudibility) { CC(o) fm_putf(A0(c), o->mute || o->paused ? 0.0f : o->volume); RET(FM_OK); }
SHIM(cc_getVolume) { CC(o) fm_putf(A0(c), o->volume); RET(FM_OK); }
SHIM(cc_setVolume) { CC(o) o->volume = fm_xmm(c, 1); RET(FM_OK); }
SHIM(cc_getPitch) { CC(o) fm_putf(A0(c), o->pitch); RET(FM_OK); }
SHIM(cc_setPitch) {
    CC(o)
    if (o->kind == K_CHANNEL) chan_set_pos(o, chan_pos(o));      /* keep the position across the rate change */
    o->pitch = fm_xmm(c, 1);
    RET(FM_OK);
}
SHIM(cc_setPan) { CC(o) o->pan = fm_xmm(c, 1); RET(FM_OK); }
SHIM(cc_getMute) { CC(o) fm_put8(A0(c), o->mute); RET(FM_OK); }
SHIM(cc_setMute) { CC(o) o->mute = (c->rdx & 0xFF) != 0; RET(FM_OK); }
SHIM(cc_getPaused) { CC(o) fm_put8(A0(c), o->paused); RET(FM_OK); }
SHIM(cc_setPaused) {
    CC(o)
    int p = (c->rdx & 0xFF) != 0;
    if (o->kind == K_CHANNEL && p != o->paused) { chan_set_pos(o, chan_pos(o)); }
    o->paused = p;
    if (o->kind == K_CHANNEL && !p) o->base_ms = fm_now_ms();
    RET(FM_OK);
}
SHIM(cc_getMode) { CC(o) fm_put32(A0(c), o->mode); RET(FM_OK); }
SHIM(cc_setMode) { CC(o) o->mode = (uint32_t)A0(c); RET(FM_OK); }
SHIM(cc_getUserData) { CC(o) fm_put64(A0(c), o->userdata); RET(FM_OK); }
SHIM(cc_setUserData) { CC(o) o->userdata = A0(c); RET(FM_OK); }
SHIM(cc_setCallback) { CC(o) o->callback = A0(c); RET(FM_OK); }
SHIM(cc_getDelay) { CC(o) fm_put64(A0(c), o->delay_start); fm_put64(A1(c), o->delay_end); fm_put8(A2(c), o->stop_channels); RET(FM_OK); }
SHIM(cc_setDelay) { CC(o) o->delay_start = A0(c); o->delay_end = A1(c); o->stop_channels = (A2(c) & 0xFF) != 0; RET(FM_OK); }
SHIM(cc_getDSPClock) { CC(o) (void)o; uint64_t t = fm_now_ms() * 48; fm_put64(A0(c), t); fm_put64(A1(c), t); RET(FM_OK); }
SHIM(cc_setMixLevelsInput) { CC(o) (void)o; RET(FM_OK); }
SHIM(cc_get3DAttributes) { CC(o) float *p = (float *)fm_ptr(A0(c), 12), *v = (float *)fm_ptr(A1(c), 12); if (p) memcpy(p, o->pos, 12); if (v) memcpy(v, o->vel, 12); RET(FM_OK); }
SHIM(cc_set3DAttributes) { CC(o) const float *p = (const float *)fm_ptr(A0(c), 12), *v = (const float *)fm_ptr(A1(c), 12); if (p) memcpy(o->pos, p, 12); if (v) memcpy(o->vel, v, 12); RET(FM_OK); }
SHIM(cc_get3DConeOrientation) { CC(o) float *p = (float *)fm_ptr(A0(c), 12); if (p) memcpy(p, o->coneori, 12); RET(FM_OK); }
SHIM(cc_set3DConeOrientation) { CC(o) const float *p = (const float *)fm_ptr(A0(c), 12); if (p) memcpy(o->coneori, p, 12); RET(FM_OK); }
SHIM(cc_get3DConeSettings) { CC(o) fm_putf(A0(c), o->cone[0]); fm_putf(A1(c), o->cone[1]); fm_putf(A2(c), o->cone[2]); RET(FM_OK); }
SHIM(cc_set3DConeSettings) { CC(o) o->cone[0] = fm_xmm(c, 1); o->cone[1] = fm_xmm(c, 2); o->cone[2] = fm_xmm(c, 3); RET(FM_OK); }
SHIM(cc_get3DLevel) { CC(o) fm_putf(A0(c), o->level3d); RET(FM_OK); }
SHIM(cc_set3DLevel) { CC(o) o->level3d = fm_xmm(c, 1); RET(FM_OK); }
SHIM(cc_get3DMinMaxDistance) { CC(o) fm_putf(A0(c), o->mindist); fm_putf(A1(c), o->maxdist); RET(FM_OK); }
SHIM(cc_set3DMinMaxDistance) { CC(o) o->mindist = fm_xmm(c, 1); o->maxdist = fm_xmm(c, 2); RET(FM_OK); }
SHIM(cc_get3DOcclusion) { CC(o) fm_putf(A0(c), o->occl[0]); fm_putf(A1(c), o->occl[1]); RET(FM_OK); }
SHIM(cc_set3DOcclusion) { CC(o) o->occl[0] = fm_xmm(c, 1); o->occl[1] = fm_xmm(c, 2); RET(FM_OK); }
SHIM(cc_set3DSpread) { CC(o) o->spread = fm_xmm(c, 1); RET(FM_OK); }

/* Channel */
#define CH(o) fm_obj *o = fm_get(c->rcx, K_CHANNEL); if (!o) { RET(FM_ERR_INVALID_HANDLE); return; }
SHIM(ch_getChannelGroup) { CH(o) fm_put64(A0(c), o->group ? o->group->va : (g_fm_master ? g_fm_master->va : 0)); RET(FM_OK); }
SHIM(ch_setChannelGroup) { CH(o) o->group = fm_get(A0(c), K_GROUP); RET(FM_OK); }
SHIM(ch_getCurrentSound) { CH(o) fm_put64(A0(c), o->sound ? o->sound->va : 0); RET(o->sound ? FM_OK : FM_ERR_INVALID_HANDLE); }
SHIM(ch_getFrequency) { CH(o) fm_putf(A0(c), o->freq); RET(FM_OK); }
SHIM(ch_setFrequency) { CH(o) o->freq = fm_xmm(c, 1); RET(FM_OK); }
SHIM(ch_getLoopCount) { CH(o) fm_put32(A0(c), (uint32_t)o->loopcount); RET(FM_OK); }
SHIM(ch_setLoopCount) { CH(o) o->loopcount = (int)A0(c); RET(FM_OK); }
SHIM(ch_getPosition) {
    CH(o)
    uint32_t ms = chan_pos(o), u = (uint32_t)A1(c);
    if (o->sound && ms > o->sound->length_ms) ms = o->sound->length_ms;
    fm_put32(A0(c), u == FM_TIMEUNIT_PCM && o->sound ? (uint32_t)((uint64_t)ms * (uint32_t)o->sound->def_freq / 1000) : ms);
    RET(FM_OK);
}
SHIM(ch_setPosition) {
    CH(o)
    uint32_t p = (uint32_t)A0(c), u = (uint32_t)A1(c);
    if (u == FM_TIMEUNIT_PCM && o->sound && o->sound->def_freq > 0) p = (uint32_t)((uint64_t)p * 1000 / (uint32_t)o->sound->def_freq);
    chan_set_pos(o, p);
    RET(FM_OK);
}
SHIM(ch_getPriority) { CH(o) fm_put32(A0(c), (uint32_t)o->priority); RET(FM_OK); }
SHIM(ch_setPriority) { CH(o) o->priority = (int)A0(c); RET(FM_OK); }
SHIM(ch_isVirtual) { CH(o) (void)o; fm_put8(A0(c), 0); RET(FM_OK); }

/* ChannelGroup */
#define GR(o) fm_obj *o = fm_get(c->rcx, K_GROUP); if (!o) { RET(FM_ERR_INVALID_HANDLE); return; }
SHIM(grp_release) { GR(o) o->dead = 1; o->died_ms = fm_now_ms(); RET(FM_OK); }
SHIM(grp_addGroup) { GR(o) (void)o; fm_obj *g = fm_get(A0(c), K_GROUP); if (g) g->parent = o; fm_put64(A2(c), 0); RET(FM_OK); }
SHIM(grp_getName) { GR(o) int len = (int)A1(c); char *n = (char *)fm_ptr(A0(c), len > 0 ? (uint64_t)len : 1); if (n && len > 0) snprintf(n, (size_t)len, "%s", o->name); RET(FM_OK); }
SHIM(grp_getParentGroup) { GR(o) fm_put64(A0(c), o->parent ? o->parent->va : 0); RET(FM_OK); }

/* Reverb3D */
#define RV(o) fm_obj *o = fm_get(c->rcx, K_REVERB); if (!o) { RET(FM_ERR_INVALID_HANDLE); return; }
SHIM(rev_release) { RV(o) o->dead = 1; o->died_ms = fm_now_ms(); RET(FM_OK); }
SHIM(rev_getActive) { RV(o) fm_put8(A0(c), o->active); RET(FM_OK); }
SHIM(rev_setActive) { RV(o) o->active = (c->rdx & 0xFF) != 0; RET(FM_OK); }
SHIM(rev_set3DAttributes) { RV(o) const float *p = (const float *)fm_ptr(A0(c), 12); if (p) memcpy(o->pos, p, 12); o->mindist = fm_xmm(c, 2); o->maxdist = fm_xmm(c, 3); RET(FM_OK); }
SHIM(rev_setProperties) { RV(o) (void)o; RET(FM_OK); }

#define M(cls, name) "?" #name "@" #cls "@FMOD@@QEAA?AW4FMOD_RESULT@@"
void void_fmod64_register(void) {
    static const struct { const char *name; void_shim64_fn fn; } t[] = {
        {"FMOD_Memory_Initialize", fm_Memory_Initialize}, {"FMOD_Thread_SetAttributes", fm_Thread_SetAttributes}, {"FMOD_System_Create", fm_System_Create},
        /* System */
        {M(System, release) "XZ", sys_release}, {M(System, init) "HIPEAX@Z", sys_init}, {M(System, getVersion) "PEAI@Z", sys_getVersion},
        {M(System, getOutput) "PEAW4FMOD_OUTPUTTYPE@@@Z", sys_getOutput}, {M(System, getSoftwareChannels) "PEAH@Z", sys_getSoftwareChannels},
        {M(System, getSoftwareFormat) "PEAHPEAW4FMOD_SPEAKERMODE@@0@Z", sys_getSoftwareFormat},
        {M(System, setSoftwareFormat) "HW4FMOD_SPEAKERMODE@@H@Z", sys_setSoftwareFormat},
        {M(System, getAdvancedSettings) "PEAUFMOD_ADVANCEDSETTINGS@@@Z", sys_getAdvancedSettings},
        {M(System, getDriverInfo) "HPEADHPEAUFMOD_GUID@@PEAHPEAW4FMOD_SPEAKERMODE@@2@Z", sys_getDriverInfo},
        {M(System, set3DSettings) "MMM@Z", sys_set3DSettings}, {M(System, setGeometrySettings) "M@Z", sys_setGeometrySettings},
        {M(System, set3DListenerAttributes) "HPEBUFMOD_VECTOR@@000@Z", sys_set3DListenerAttributes},
        {M(System, get3DListenerAttributes) "HPEAUFMOD_VECTOR@@000@Z", sys_get3DListenerAttributes},
        {M(System, getMasterChannelGroup) "PEAPEAVChannelGroup@2@@Z", sys_getMasterChannelGroup},
        {M(System, createChannelGroup) "PEBDPEAPEAVChannelGroup@2@@Z", sys_createChannelGroup},
        {M(System, createReverb3D) "PEAPEAVReverb3D@2@@Z", sys_createReverb3D},
        {M(System, createSound) "PEBDIPEAUFMOD_CREATESOUNDEXINFO@@PEAPEAVSound@2@@Z", sys_createSound},
        {M(System, playSound) "PEAVSound@2@PEAVChannelGroup@2@_NPEAPEAVChannel@2@@Z", sys_playSound},
        {M(System, getChannel) "HPEAPEAVChannel@2@@Z", sys_getChannel}, {M(System, getChannelsPlaying) "PEAH0@Z", sys_getChannelsPlaying},
        {M(System, getCPUUsage) "PEAM0000@Z", sys_getCPUUsage}, {M(System, update) "XZ", sys_update},
        /* Sound */
        {M(Sound, release) "XZ", snd_release}, {M(Sound, getSystemObject) "PEAPEAVSystem@2@@Z", snd_getSystemObject},
        {M(Sound, getLength) "PEAII@Z", snd_getLength}, {M(Sound, getFormat) "PEAW4FMOD_SOUND_TYPE@@PEAW4FMOD_SOUND_FORMAT@@PEAH2@Z", snd_getFormat},
        {M(Sound, getMode) "PEAI@Z", snd_getMode}, {M(Sound, setMode) "I@Z", snd_setMode},
        {M(Sound, getLoopCount) "PEAH@Z", snd_getLoopCount}, {M(Sound, setLoopCount) "H@Z", snd_setLoopCount},
        {M(Sound, setLoopPoints) "IIII@Z", snd_setLoopPoints}, {M(Sound, getDefaults) "PEAMPEAH@Z", snd_getDefaults},
        {M(Sound, setDefaults) "MH@Z", snd_setDefaults}, {M(Sound, get3DConeSettings) "PEAM00@Z", snd_get3DConeSettings},
        {M(Sound, set3DConeSettings) "MMM@Z", snd_set3DConeSettings}, {M(Sound, get3DMinMaxDistance) "PEAM0@Z", snd_get3DMinMaxDistance},
        {M(Sound, set3DMinMaxDistance) "MM@Z", snd_set3DMinMaxDistance}, {M(Sound, getNumSyncPoints) "PEAH@Z", snd_getNumSyncPoints},
        {M(Sound, getSyncPoint) "HPEAPEAUFMOD_SYNCPOINT@@@Z", snd_getSyncPoint},
        {M(Sound, getSyncPointInfo) "PEAUFMOD_SYNCPOINT@@PEADHPEAII@Z", snd_getSyncPointInfo},
        {M(Sound, addSyncPoint) "IIPEBDPEAPEAUFMOD_SYNCPOINT@@@Z", snd_addSyncPoint},
        {M(Sound, deleteSyncPoint) "PEAUFMOD_SYNCPOINT@@@Z", snd_deleteSyncPoint},
        {M(Sound, lock) "IIPEAPEAX0PEAI1@Z", snd_lock}, {M(Sound, unlock) "PEAX0II@Z", snd_unlock},
        /* ChannelControl */
        {M(ChannelControl, stop) "XZ", cc_stop}, {M(ChannelControl, getSystemObject) "PEAPEAVSystem@2@@Z", cc_getSystemObject},
        {M(ChannelControl, isPlaying) "PEA_N@Z", cc_isPlaying}, {M(ChannelControl, getAudibility) "PEAM@Z", cc_getAudibility},
        {M(ChannelControl, getVolume) "PEAM@Z", cc_getVolume}, {M(ChannelControl, setVolume) "M@Z", cc_setVolume},
        {M(ChannelControl, getPitch) "PEAM@Z", cc_getPitch}, {M(ChannelControl, setPitch) "M@Z", cc_setPitch},
        {M(ChannelControl, setPan) "M@Z", cc_setPan}, {M(ChannelControl, getMute) "PEA_N@Z", cc_getMute},
        {M(ChannelControl, setMute) "_N@Z", cc_setMute}, {M(ChannelControl, getPaused) "PEA_N@Z", cc_getPaused},
        {M(ChannelControl, setPaused) "_N@Z", cc_setPaused}, {M(ChannelControl, getMode) "PEAI@Z", cc_getMode},
        {M(ChannelControl, setMode) "I@Z", cc_setMode}, {M(ChannelControl, getUserData) "PEAPEAX@Z", cc_getUserData},
        {M(ChannelControl, setUserData) "PEAX@Z", cc_setUserData},
        {"?setCallback@ChannelControl@FMOD@@QEAA?AW4FMOD_RESULT@@P6A?AW43@PEAUFMOD_CHANNELCONTROL@@W4FMOD_CHANNELCONTROL_TYPE@@W4FMOD_CHANNELCONTROL_CALLBACK_TYPE@@PEAX3@Z@Z", cc_setCallback},
        {M(ChannelControl, getDelay) "PEA_K0PEA_N@Z", cc_getDelay}, {M(ChannelControl, setDelay) "_K0_N@Z", cc_setDelay},
        {M(ChannelControl, getDSPClock) "PEA_K0@Z", cc_getDSPClock}, {M(ChannelControl, setMixLevelsInput) "PEAMH@Z", cc_setMixLevelsInput},
        {M(ChannelControl, get3DAttributes) "PEAUFMOD_VECTOR@@0@Z", cc_get3DAttributes},
        {M(ChannelControl, set3DAttributes) "PEBUFMOD_VECTOR@@0@Z", cc_set3DAttributes},
        {M(ChannelControl, get3DConeOrientation) "PEAUFMOD_VECTOR@@@Z", cc_get3DConeOrientation},
        {M(ChannelControl, set3DConeOrientation) "PEAUFMOD_VECTOR@@@Z", cc_set3DConeOrientation},
        {M(ChannelControl, get3DConeSettings) "PEAM00@Z", cc_get3DConeSettings}, {M(ChannelControl, set3DConeSettings) "MMM@Z", cc_set3DConeSettings},
        {M(ChannelControl, get3DLevel) "PEAM@Z", cc_get3DLevel}, {M(ChannelControl, set3DLevel) "M@Z", cc_set3DLevel},
        {M(ChannelControl, get3DMinMaxDistance) "PEAM0@Z", cc_get3DMinMaxDistance}, {M(ChannelControl, set3DMinMaxDistance) "MM@Z", cc_set3DMinMaxDistance},
        {M(ChannelControl, get3DOcclusion) "PEAM0@Z", cc_get3DOcclusion}, {M(ChannelControl, set3DOcclusion) "MM@Z", cc_set3DOcclusion},
        {M(ChannelControl, set3DSpread) "M@Z", cc_set3DSpread},
        /* Channel */
        {M(Channel, getChannelGroup) "PEAPEAVChannelGroup@2@@Z", ch_getChannelGroup}, {M(Channel, setChannelGroup) "PEAVChannelGroup@2@@Z", ch_setChannelGroup},
        {M(Channel, getCurrentSound) "PEAPEAVSound@2@@Z", ch_getCurrentSound}, {M(Channel, getFrequency) "PEAM@Z", ch_getFrequency},
        {M(Channel, setFrequency) "M@Z", ch_setFrequency}, {M(Channel, getLoopCount) "PEAH@Z", ch_getLoopCount},
        {M(Channel, setLoopCount) "H@Z", ch_setLoopCount}, {M(Channel, getPosition) "PEAII@Z", ch_getPosition},
        {M(Channel, setPosition) "II@Z", ch_setPosition}, {M(Channel, getPriority) "PEAH@Z", ch_getPriority},
        {M(Channel, setPriority) "H@Z", ch_setPriority}, {M(Channel, isVirtual) "PEA_N@Z", ch_isVirtual},
        /* ChannelGroup */
        {M(ChannelGroup, release) "XZ", grp_release}, {M(ChannelGroup, addGroup) "PEAV12@_NPEAPEAVDSPConnection@2@@Z", grp_addGroup},
        {M(ChannelGroup, getName) "PEADH@Z", grp_getName}, {M(ChannelGroup, getParentGroup) "PEAPEAV12@@Z", grp_getParentGroup},
        /* Reverb3D */
        {M(Reverb3D, release) "XZ", rev_release}, {M(Reverb3D, getActive) "PEA_N@Z", rev_getActive}, {M(Reverb3D, setActive) "_N@Z", rev_setActive},
        {M(Reverb3D, set3DAttributes) "PEBUFMOD_VECTOR@@MM@Z", rev_set3DAttributes},
        {M(Reverb3D, setProperties) "PEBUFMOD_REVERB_PROPERTIES@@@Z", rev_setProperties},
    };
    for (size_t i = 0; i < sizeof t / sizeof *t; i++) void_shim64_register("fmod.dll", t[i].name, t[i].fn);
}
