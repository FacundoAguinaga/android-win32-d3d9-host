/* Direct3D 9 for the 64-bit host: the guest's COM objects over the native Direct3D bridge.
 *
 * A guest object is 16 bytes of guest memory, [vtable VA][index into the host object table]. Each vtable slot holds an
 * import sentinel; every slot is served by one shim (com_thunk) that finds the object, gathers the Win64 arguments
 * (this in rcx, then rdx/r8/r9, then the stack) and hands (interface, slot, arguments) to the bridge, which marshals
 * them to the native object (dxvk/bridge64.cpp in android-port-native-libs; a test harness may stand in for it).
 *
 * The bridge calls back for guest memory, guest allocations and wrapping a native object it returns. */
#include "host64.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "guest_slots64.inc"       /* android-port-native-libs: build/dxvk/, made by tools/generate_dxvk_bridge.py */

#undef A0
#undef A1
#undef A2
#undef A3
#define A0(c) ((c)->rcx)

/* The backend (bridge64.cpp on Android). Results are the method's low 32 bits; a float comes back as its bits. */
extern uint64_t void_dxvk64_native_create9(uint32_t sdk);
extern uint64_t void_dxvk64_native_call(unsigned kind, void *native, unsigned slot, const uint64_t *args);
extern uint32_t void_dxvk64_native_addref(void *native);
extern uint32_t void_dxvk64_native_release(void *native);

#define NKINDS ((unsigned)(sizeof dxvk64_interfaces / sizeof *dxvk64_interfaces))
#define KIND_DEVICE 2u
#define KIND_SURFACE 9u            /* IDirect3DSurface9 in guest_slots64.inc */
#define SLOT_SETNPATCH 79u         /* the only method taking a float by value (xmm1), and GetNPatchMode returns one */
#define SLOT_GETNPATCH 80u
#define MAX_ARGS 9                 /* the most any D3D9 method takes after `this` */
#define MAX_OBJECTS 65536u
#define NBUCKETS 1024u

typedef struct d3d_obj {
    void *native;
    unsigned kind;
    uint64_t guest;
    uint32_t index;
    int refs;                      /* guest references; each one owns one native reference */
    int event_query, helper;       /* a D3DQUERYTYPE_EVENT query, and the event_lag helper its last Issue started */
    struct d3d_obj *next;          /* bucket chain, by (native, kind) */
} d3d_obj;

static d3d_obj *g_objs[MAX_OBJECTS];
static uint32_t g_hint = 1;
static d3d_obj *g_buckets[NBUCKETS];
static uint64_t g_vtable[32];
static int g_registered;

/* Sentinel -> (kind, slot): open addressing over the sentinel addresses. */
#define SLOT_TABLE 2048u
static struct { uint64_t va; unsigned kind, slot; } g_slot_of[SLOT_TABLE];

static unsigned slot_hash(uint64_t va) { return (unsigned)((va >> 3) * 2654435761u) & (SLOT_TABLE - 1); }
static void slot_put(uint64_t va, unsigned kind, unsigned slot) {
    unsigned h = slot_hash(va);
    while (g_slot_of[h].va && g_slot_of[h].va != va) h = (h + 1) & (SLOT_TABLE - 1);
    g_slot_of[h].va = va; g_slot_of[h].kind = kind; g_slot_of[h].slot = slot;
}
static int slot_get(uint64_t va, unsigned *kind, unsigned *slot) {
    unsigned h = slot_hash(va);
    for (unsigned n = 0; n < SLOT_TABLE && g_slot_of[h].va; n++, h = (h + 1) & (SLOT_TABLE - 1))
        if (g_slot_of[h].va == va) { *kind = g_slot_of[h].kind; *slot = g_slot_of[h].slot; return 1; }
    return 0;
}

static unsigned bucket_of(const void *native, unsigned kind) {
    uintptr_t key = (uintptr_t)native >> 4;
    return (unsigned)(key ^ (key >> 11) ^ ((uintptr_t)kind * 0x9E3779B1u)) & (NBUCKETS - 1);
}

static void com_thunk(CPU *c);
/* Interface kinds by name, looked up once at registration: the call path compares numbers, not names. */
static int g_kind_d3d9 = -1, g_kind_vb = -1, g_kind_swapchain = -1;
static int kind_named(const char *name) {
    for (unsigned k = 0; k < NKINDS; k++) if (!strcmp(dxvk64_interfaces[k].name, name)) return (int)k;
    return -1;
}

static uint64_t vtable_of(unsigned kind) {
    if (g_vtable[kind]) return g_vtable[kind];
    int n = dxvk64_interfaces[kind].count;
    uint64_t vt = void_heap64_alloc(8ull * (uint64_t)n, 1);
    uint64_t *p = (uint64_t *)void_guest64_mapped(vt, 8ull * (uint64_t)n);
    if (!vt || !p) void_host64_fatal("cannot allocate a Direct3D 9 vtable");
    for (int s = 0; s < n; s++) {
        char name[32];
        snprintf(name, sizeof name, "%u.%d", kind, s);
        uint64_t sentinel = void_hle64_dynamic("d3d9com", name);
        if (!sentinel) void_host64_fatal("import sentinel table full (Direct3D 9 vtable)");
        slot_put(sentinel, kind, (unsigned)s);
        p[s] = sentinel;
    }
    g_vtable[kind] = vt;
    return vt;
}

static d3d_obj *find_obj(uint64_t guest) {
    const uint64_t *h = guest ? (const uint64_t *)void_guest64_mapped(guest, 16) : NULL;
    if (!h) return NULL;
    uint64_t index = h[1];
    d3d_obj *o = index && index < MAX_OBJECTS ? g_objs[index] : NULL;
    return o && o->guest == guest ? o : NULL;
}

/* ---- what the bridge calls ---- */
void *void_dxvk64_guest_memory(uint64_t va, uint64_t bytes, int write) {
    (void)write;
    return void_guest64_mapped(va, bytes ? bytes : 1);        /* NULL if any page is not committed: the bridge refuses it */
}
uint64_t void_dxvk64_guest_alloc(uint64_t bytes) { return void_heap64_alloc(bytes ? bytes : 1, 0); }
void void_dxvk64_guest_free(uint64_t va) { if (va) void_heap64_free(va); }
void void_dxvk64_host_log(const char *text) { fprintf(stderr, "[d3d9] %s\n", text); }

/* The method being served and its arguments: what a failed argument unwrap reports. */
static struct { unsigned kind, slot; uint64_t args[4]; } g_d3d_call;

void *void_dxvk64_unwrap_guest(uint64_t guest) {
    if (!guest) return NULL;
    d3d_obj *o = find_obj(guest);
    if (!o) {
        const uint64_t *w = (const uint64_t *)void_guest64_mapped(guest, 16);
        fprintf(stderr, "[d3d9] %s slot %u: argument 0x%llx is not an object (memory %s, words %llx %llx); args %llx %llx %llx %llx\n",
                dxvk64_interfaces[g_d3d_call.kind].name, g_d3d_call.slot, (unsigned long long)guest, w ? "mapped" : "unmapped",
                w ? (unsigned long long)w[0] : 0ull, w ? (unsigned long long)w[1] : 0ull,
                (unsigned long long)g_d3d_call.args[0], (unsigned long long)g_d3d_call.args[1],
                (unsigned long long)g_d3d_call.args[2], (unsigned long long)g_d3d_call.args[3]);
        void_host64_fatal("Direct3D 9 call with an object that is not one");
    }
    return o->native;
}

/* Each incoming native pointer already owns one native reference, which the wrapper keeps for the guest. */
uint64_t void_dxvk64_wrap_native(unsigned kind, void *native) {
    if (!native) return 0;
    if (kind >= NKINDS) void_host64_fatal("Direct3D 9: unknown interface");
    unsigned b = bucket_of(native, kind);
    for (d3d_obj *o = g_buckets[b]; o; o = o->next)
        if (o->native == native && o->kind == kind) { o->refs++; return o->guest; }
    d3d_obj *o = (d3d_obj *)calloc(1, sizeof *o);
    if (!o) void_host64_fatal("Direct3D 9: out of memory");
    uint32_t index = 0;
    for (uint32_t n = 0; n < MAX_OBJECTS; n++) {
        uint32_t i = (g_hint + n) % MAX_OBJECTS;
        if (i && !g_objs[i]) { index = i; break; }
    }
    if (!index) void_host64_fatal("Direct3D 9 object table full");
    g_hint = index + 1;
    uint64_t guest = void_heap64_alloc(16, 1);
    uint64_t *h = (uint64_t *)void_guest64_mapped(guest, 16);
    if (!guest || !h) void_host64_fatal("cannot allocate a Direct3D 9 object");
    h[0] = vtable_of(kind);
    h[1] = index;
    o->native = native; o->kind = kind; o->guest = guest; o->index = index; o->refs = 1;
    o->next = g_buckets[b]; g_buckets[b] = o;
    g_objs[index] = o;
    return guest;
}

static void destroy_obj(d3d_obj *o) {
    d3d_obj **at = &g_buckets[bucket_of(o->native, o->kind)];
    while (*at && *at != o) at = &(*at)->next;
    if (*at) *at = o->next;
    g_objs[o->index] = NULL;
    uint64_t *h = (uint64_t *)void_guest64_mapped(o->guest, 16);
    if (h) memset(h, 0, 16);
    void_heap64_free(o->guest);
    free(o);
}

/* ---- the one shim behind every vtable slot ---- */
/* HOST64_TRACE_D3D=1: render targets, back buffers, resets; =frames: draw/clear counts every 120 Presents;
 * =frame:N: every call of the device and its objects during the N-th frame (counted in Presents). */
static int g_d3d_trace;
static unsigned g_d3d_frame_at, g_d3d_frames_seen;
static uint64_t g_last_vb_lock; static unsigned g_last_vb_size;
/* HOST64_TRACE_D3D, read once when the shims are registered, before the first Direct3D call. */
static void d3d_trace_init(void) {
    const char *v = getenv("HOST64_TRACE_D3D");
    g_d3d_trace = !v ? 0 : !strcmp(v, "frames") ? 2 : !strncmp(v, "frame:", 6) ? 3 : 1;
    if (g_d3d_trace == 3) g_d3d_frame_at = (unsigned)strtoul(v + 6, NULL, 10);
}
static int d3d_traced_slot(unsigned kind, unsigned slot) {
    if (kind == KIND_DEVICE) return slot == 14 || slot == 16 || slot == 17 || slot == 18 || slot == 28 || slot == 29 || slot == 34 ||
                                    (slot >= 37 && slot <= 40);
    return kind == 9 && slot <= 2;                              /* IDirect3DSurface9 reference counting */
}
/* Every Direct3D call asks, several times: inline, so that with tracing off it is one load and compare. */
static inline int d3d_traced(unsigned kind, unsigned slot) { return g_d3d_trace == 1 && d3d_traced_slot(kind, slot); }

/* The native side lists the modes of the one surface it has (the phone's native size). Windows lists every mode the
 * display supports, and a game that was configured for a smaller fullscreen size (1280x720, say) refuses to start when
 * its size is not in the list. So the list gets the usual sizes up to the native one, at 60 Hz, after the native modes;
 * the swap chain scales a smaller back buffer to the surface. */
static const struct { uint32_t w, h; } k_extra_modes[] = {
    { 640, 480 }, { 800, 600 }, { 960, 540 }, { 1024, 576 }, { 1024, 768 }, { 1280, 720 }, { 1280, 768 }, { 1280, 800 },
    { 1280, 960 }, { 1280, 1024 }, { 1360, 768 }, { 1366, 768 }, { 1440, 900 }, { 1600, 900 }, { 1680, 1050 }, { 1920, 1080 },
};
#define MAX_NATIVE_MODES 64
/* Handles IDirect3D9::GetAdapterModeCount (slot 6) and EnumAdapterModes (slot 7); returns 0 to leave the call to the
 * native side (no modes for the format, or an index that belongs to a native mode). */
static int adapter_modes(unsigned kind, d3d_obj *o, unsigned slot, const uint64_t *a, uint64_t *r) {
    uint64_t count_args[2] = { a[0], a[1] };
    uint32_t n = (uint32_t)void_dxvk64_native_call(kind, o->native, 6, count_args);
    if (!n || n > MAX_NATIVE_MODES) return 0;
    uint64_t scratch = void_heap64_alloc(16, 1);
    uint32_t (*nat)[2] = NULL, maxw = 0, maxh = 0;
    uint32_t seen[MAX_NATIVE_MODES][2];
    nat = seen;
    if (!scratch) return 0;
    for (uint32_t i = 0; i < n; i++) {
        uint64_t ea[4] = { a[0], a[1], i, scratch };
        const uint32_t *m = (const uint32_t *)void_guest64_mapped(scratch, 16);
        if (void_dxvk64_native_call(kind, o->native, 7, ea) != 0 || !m) { void_heap64_free(scratch); return 0; }
        nat[i][0] = m[0]; nat[i][1] = m[1];
        if (m[0] > maxw) maxw = m[0];
        if (m[1] > maxh) maxh = m[1];
    }
    void_heap64_free(scratch);
    uint32_t extra_w[sizeof k_extra_modes / sizeof *k_extra_modes], extra_h[sizeof k_extra_modes / sizeof *k_extra_modes], nextra = 0;
    for (size_t k = 0; k < sizeof k_extra_modes / sizeof *k_extra_modes; k++) {
        uint32_t w = k_extra_modes[k].w, h = k_extra_modes[k].h;
        int present = 0;
        for (uint32_t i = 0; i < n; i++) if (nat[i][0] == w && nat[i][1] == h) present = 1;
        if (!present && w <= maxw && h <= maxh) { extra_w[nextra] = w; extra_h[nextra] = h; nextra++; }
    }
    if (slot == 6) { *r = n + nextra; return 1; }
    uint32_t idx = (uint32_t)a[2];
    if (idx < n) return 0;
    uint32_t *out = (uint32_t *)void_guest64_mapped(a[3], 16);
    if (idx - n >= nextra || !out) { *r = 0x8876086Cu; return 1; }                   /* D3DERR_INVALIDCALL */
    out[0] = extra_w[idx - n]; out[1] = extra_h[idx - n]; out[2] = 60; out[3] = (uint32_t)a[1];
    *r = 0;
    return 1;
}

/* HOST64_D3D_KNOBS=<file>: words re-read once a second while the game runs.
 *   stats            one line a second: draws, instanced stream settings, occlusion query issues and results
 *   queries-visible  every query answers S_OK with a non-zero count, so nothing is culled by occlusion
 * For telling a culling problem from a drawing one without restarting the game. */
static int g_knobs = -1;
static char g_knob_words[512];
static struct { uint64_t draws, freq, issues, zero, nonzero, pending, forced; } g_kst;
static int knob(const char *word) { return strstr(g_knob_words, word) != NULL; }
/* knob "decls": draws per vertex format, each format read back from the native declaration (GetDeclaration). */
#define KNOB_DECLS 256
static struct { void *native; char sig[400]; uint64_t draws, instanced; } g_decl[KNOB_DECLS];
static int g_ndecl, g_cur_decl = -1;
static uint32_t g_stream0_freq = 1;
static void decl_signature(void *native, unsigned kind, char *out, size_t cap) {
    static const char *types[] = { "F1", "F2", "F3", "F4", "COLOR", "UBYTE4", "SHORT2", "SHORT4", "UBYTE4N", "SHORT2N",
                                   "SHORT4N", "USHORT2N", "USHORT4N", "UDEC3", "DEC3N", "HALF2", "HALF4", "UNUSED" };
    static const char *usages[] = { "POS", "BLENDW", "BLENDI", "NORMAL", "PSIZE", "TEX", "TANGENT", "BINORMAL", "TESSF",
                                    "POST", "COLOR", "FOG", "DEPTH", "SAMPLE" };
    uint64_t buf = void_heap64_alloc(65 * 8 + 8, 1);
    out[0] = 0;
    if (!buf) return;
    uint32_t *count = (uint32_t *)void_guest64_mapped(buf + 65 * 8, 4);
    *count = 65;
    uint64_t args[2] = { buf, buf + 65 * 8 };
    if (void_dxvk64_native_call(kind, native, 4, args) == 0) {
        const uint8_t *e = (const uint8_t *)void_guest64_mapped(buf, 65 * 8);
        size_t n = 0;
        for (uint32_t i = 0; i < *count && i < 65; i++, e += 8) {
            uint16_t stream; memcpy(&stream, e, 2);
            if (stream == 0xFF) break;
            uint8_t type = e[4], usage = e[6], index = e[7];
            n += (size_t)snprintf(out + n, n < cap ? cap - n : 0, "%s%u:%s:%s%u", n ? " " : "", stream,
                                  type < 18 ? types[type] : "?", usage < 14 ? usages[usage] : "?", index);
            if (n >= cap) break;
        }
    }
    void_heap64_free(buf);
}
static void decls_set(uint64_t guest) {
    d3d_obj *d = guest ? find_obj(guest) : NULL;
    g_cur_decl = -1;
    if (!d) return;
    for (int i = 0; i < g_ndecl; i++) if (g_decl[i].native == d->native) { g_cur_decl = i; return; }
    if (g_ndecl >= KNOB_DECLS) return;
    g_decl[g_ndecl].native = d->native;
    decl_signature(d->native, d->kind, g_decl[g_ndecl].sig, sizeof g_decl[g_ndecl].sig);
    g_cur_decl = g_ndecl++;
}
static void decls_report(double secs) {
    for (int i = 0; i < g_ndecl; i++) {
        if (g_decl[i].draws)
            fprintf(stderr, "[d3d9] decl %d: %.0f draws/s (%.0f instanced): %s\n", i, g_decl[i].draws / secs,
                    g_decl[i].instanced / secs, g_decl[i].sig);
        g_decl[i].draws = g_decl[i].instanced = 0;
    }
}

/* knob "skip N M ...": draws with those vertex formats (the numbers decls reports) are dropped. "only N M ..." drops
 * every other draw that has a declaration. Needs "decls" too. */
static int knob_list_has(const char *word, int n) {
    const char *p = strstr(g_knob_words, word);
    if (!p) return 0;
    p += strlen(word);
    while (*p == ' ') {
        char *end;
        long v = strtol(p, &end, 10);
        if (end == p) break;
        if (v == n) return 1;
        p = end;
    }
    return 0;
}
/* knob "rtfmt F G ...": skip, only, force and the decls counts apply only to draws while render target 0 has one of
 * those D3DFORMAT numbers (114 is R32F), so the passes that share vertex formats can be told apart. */
static int g_rt0_fmt = -1;
static int surface_format(uint64_t guest) {
    d3d_obj *t = guest ? find_obj(guest) : NULL;
    uint64_t buf = t ? void_heap64_alloc(64, 1) : 0;
    int fmt = -1;
    if (buf) {
        uint64_t ga[1] = { buf };
        const uint32_t *d = (const uint32_t *)void_guest64_mapped(buf, 32);
        if (void_dxvk64_native_call(t->kind, t->native, 12, ga) == 0 && d) fmt = (int)d[0];   /* GetDesc: Format first */
        void_heap64_free(buf);
    }
    return fmt;
}
static int knobs_rt_match(void) { return !knob("rtfmt ") || knob_list_has("rtfmt", g_rt0_fmt); }
static int knobs_drop(unsigned kind, unsigned slot) {
    if (kind != KIND_DEVICE || (slot != 81 && slot != 82) || g_cur_decl < 0 || !knobs_rt_match()) return 0;
    if (knob("skip ") && knob_list_has("skip", g_cur_decl)) return 1;
    if (knob("only ") && !knob_list_has("only", g_cur_decl)) return 1;
    return 0;
}

/* knob "magenta" (with "force N M ..."): those draws run a pixel shader that writes opaque magenta, and the game's own
 * pixel shader comes back after each one. Magenta where a surface should be: its vertices land and the game's pixel
 * shader is what hides it. Nothing: the vertex stage (or the depth or stencil test) loses it. */
static uint64_t g_cur_ps, g_magenta_ps;
static void *g_magenta_device;
static void knobs_magenta(void *device) {
    if (!g_magenta_ps) {
        static const uint32_t code[] = { 0xFFFF0300u, 0x05000051u, 0xA00F0000u, 0x3F800000u, 0, 0x3F800000u, 0x3F800000u,
                                         0x02000001u, 0x800F0800u, 0xA0E40000u, 0x0000FFFFu };
        uint64_t buf = void_heap64_alloc(sizeof code + 8, 1);
        uint8_t *m = buf ? (uint8_t *)void_guest64_mapped(buf, sizeof code + 8) : NULL;
        if (!m) return;
        memcpy(m, code, sizeof code);
        uint64_t av[2] = { buf, buf + sizeof code };
        if (void_dxvk64_native_call(KIND_DEVICE, device, 106, av) == 0) memcpy(&g_magenta_ps, m + sizeof code, 8);
        fprintf(stderr, "[d3d9] magenta pixel shader 0x%llx\n", (unsigned long long)g_magenta_ps);
        if (!g_magenta_ps) return;
    }
    uint64_t av[1] = { g_magenta_ps };
    void_dxvk64_native_call(KIND_DEVICE, device, 107, av);
    g_magenta_device = device;
}

/* knob "vbdump" (with "force N M ..."): the first draws of each listed vertex format after the word appears print
 * their arguments, the first indices, and those vertices' positions with the clip coordinates c0-c3 make of them:
 * for telling bad mesh data from a bad transform. Each vertex is also printed whole (every word as float and hex), then
 * the textures bound per stage (format, size, levels), the blend and alpha-test states, and level 0 of each managed
 * texture on stages 9-12 is written once per level, raw, next to the knobs file (tex-<guest>-L<level>-<format>-<w>x<h>-p<pitch>.bin). */
static float g_vs_c0[16];
static int g_vbdumped[KNOB_DECLS];
static void *obj_native(uint64_t guest, unsigned *kind) {
    d3d_obj *o = guest ? find_obj(guest) : NULL;
    if (o && kind) *kind = o->kind;
    return o ? o->native : NULL;
}
/* What the game wrote into each vertex and index buffer: per buffer, the locks, the bytes of the last unlocked range
 * and how many of them were non-zero. The native side keeps a write-only buffer's contents out of reach, so this is
 * the reliable view of the data. */
#define BUF_STATS 65536u
static struct { uint64_t guest, lock_ptr; uint32_t lock_off, lock_len, locks, flags, last_len, last_nonzero; } g_buf[BUF_STATS];
static int g_vb_kind = -2, g_ib_kind = -2;
static unsigned buf_slot(uint64_t guest) {
    unsigned h = (unsigned)((guest >> 4) * 2654435761u) & (BUF_STATS - 1);
    for (unsigned n = 0; n < BUF_STATS; n++, h = (h + 1) & (BUF_STATS - 1))
        if (g_buf[h].guest == guest || !g_buf[h].guest) { g_buf[h].guest = guest; return h; }
    return 0;
}
static int buf_kind(unsigned kind) {
    if (g_vb_kind == -2) {
        g_vb_kind = g_ib_kind = -1;
        for (unsigned k = 0; k < NKINDS; k++) {
            if (!strcmp(dxvk64_interfaces[k].name, "IDirect3DVertexBuffer9")) g_vb_kind = (int)k;
            if (!strcmp(dxvk64_interfaces[k].name, "IDirect3DIndexBuffer9")) g_ib_kind = (int)k;
        }
    }
    return (int)kind == g_vb_kind || (int)kind == g_ib_kind;
}
/* Lock(offset, size, ppbData, flags) went through: remember the guest copy. */
static void buf_locked(d3d_obj *o, const uint64_t *a) {
    unsigned h = buf_slot(o->guest);
    const uint64_t *pp = (const uint64_t *)void_guest64_mapped(a[2], 8);
    g_buf[h].lock_ptr = pp ? *pp : 0; g_buf[h].lock_off = (uint32_t)a[0]; g_buf[h].lock_len = (uint32_t)a[1];
    g_buf[h].flags = (uint32_t)a[3]; g_buf[h].locks++;
    if (!g_buf[h].lock_len) {                                     /* the whole buffer from offset: GetDesc (slot 13) .Size */
        uint64_t scratch = void_heap64_alloc(32, 1);
        const uint32_t *d = scratch ? (const uint32_t *)void_guest64_mapped(scratch, 24) : NULL;
        uint64_t ga[1] = { scratch };
        if (d && void_dxvk64_native_call(o->kind, o->native, 13, ga) == 0) g_buf[h].lock_len = d[4] - g_buf[h].lock_off;
        if (scratch) void_heap64_free(scratch);
    }
}
/* Unlock, before the guest copy goes back and is freed. */
static void buf_unlocking(d3d_obj *o) {
    unsigned h = buf_slot(o->guest);
    const uint8_t *b = g_buf[h].lock_ptr && g_buf[h].lock_len ? (const uint8_t *)void_guest64_mapped(g_buf[h].lock_ptr, g_buf[h].lock_len) : NULL;
    uint32_t nz = 0;
    for (uint32_t i = 0; b && i < g_buf[h].lock_len; i++) nz += b[i] != 0;
    g_buf[h].last_len = g_buf[h].lock_len; g_buf[h].last_nonzero = nz;
}
static void buf_report(const char *what, uint64_t guest) {
    if (!guest) return;
    unsigned h = buf_slot(guest);
    d3d_obj *o = find_obj(guest);
    uint32_t desc[6] = { 0 };
    uint64_t scratch = o ? void_heap64_alloc(32, 1) : 0;
    const uint32_t *d = scratch ? (const uint32_t *)void_guest64_mapped(scratch, 24) : NULL;
    uint64_t ga[1] = { scratch };
    if (d && void_dxvk64_native_call(o->kind, o->native, 13, ga) == 0) memcpy(desc, d, 24);
    if (scratch) void_heap64_free(scratch);
    fprintf(stderr, "[d3d9]   %s %llx: format %u usage %x pool %u size %u; %u locks, last at %u len %u flags %x, %u of %u bytes non-zero\n",
            what, (unsigned long long)guest, desc[0], desc[2], desc[3], desc[4], g_buf[h].locks, g_buf[h].lock_off,
            g_buf[h].lock_len, g_buf[h].flags, g_buf[h].last_nonzero, g_buf[h].last_len);
}

static void knobs_vbdump(void *device, unsigned slot, const uint64_t *a) {
    if (g_vbdumped[g_cur_decl] >= 3) return;
    g_vbdumped[g_cur_decl]++;
    uint64_t scratch = void_heap64_alloc(256, 1);
    uint64_t *m = scratch ? (uint64_t *)void_guest64_mapped(scratch, 256) : NULL;
    if (!m) return;
    memset(m, 0, 256);
    uint64_t sa[4] = { 0, scratch, scratch + 8, scratch + 16 };             /* GetStreamSource(0, &vb, &offset, &stride) */
    void_dxvk64_native_call(KIND_DEVICE, device, 101, sa);
    uint64_t vb = m[0]; uint32_t voff = (uint32_t)m[1], stride = (uint32_t)m[2];
    uint64_t ia[1] = { scratch + 24 };                                       /* GetIndices(&ib) */
    if (slot == 82) void_dxvk64_native_call(KIND_DEVICE, device, 105, ia);
    uint64_t ib = m[3];
    unsigned vk = 0, ik = 0;
    void *vn = obj_native(vb, &vk), *in = obj_native(ib, &ik);
    fprintf(stderr, "[d3d9] vbdump decl %d slot %u args %llu %llu %llu %llu %llu %llu vb %llx off %u stride %u ib %llx\n", g_cur_decl, slot,
            (unsigned long long)(uint32_t)a[0], (unsigned long long)(int32_t)a[1], (unsigned long long)(uint32_t)a[2], (unsigned long long)(uint32_t)a[3],
            (unsigned long long)(uint32_t)a[4], (unsigned long long)(uint32_t)a[5], (unsigned long long)vb, voff, stride, (unsigned long long)ib);
    buf_report("vb", vb);
    if (slot == 82) buf_report("ib", ib);
    uint32_t idx[6] = { 0, 1, 2, 3, 4, 5 };
    uint64_t vbase = (uint64_t)(int64_t)(int32_t)a[1];                     /* BaseVertexIndex, or StartVertex */
    if (slot == 82 && in) {
        uint64_t da[1] = { scratch + 64 };                                   /* IDirect3DIndexBuffer9::GetDesc (slot 13) */
        void_dxvk64_native_call(ik, in, 13, da);
        const uint32_t *d = (const uint32_t *)(m + 8);
        int wide = d[0] == 102;                                              /* D3DFMT_INDEX32 */
        uint64_t la[4] = { 0, 0, scratch + 32, 0x10 };                       /* Lock(0, 0, &p, READONLY) */
        if (void_dxvk64_native_call(ik, in, 11, la) == 0 && m[4]) {
            uint64_t at = m[4] + (uint64_t)(uint32_t)a[4] * (wide ? 4 : 2);
            const uint8_t *ip = (const uint8_t *)void_guest64_mapped(at, 24);
            for (int k = 0; ip && k < 6; k++) idx[k] = wide ? ((const uint32_t *)ip)[k] : ((const uint16_t *)ip)[k];
            uint64_t ua[1] = { 0 };
            void_dxvk64_native_call(ik, in, 12, ua);                         /* Unlock */
        }
        fprintf(stderr, "[d3d9]   ib format %u size %u indices %u %u %u %u %u %u\n", d[0], d[4], idx[0], idx[1], idx[2], idx[3], idx[4], idx[5]);
    }
    if (vn && stride) {
        uint64_t la[4] = { 0, 0, scratch + 40, 0x10 };
        if (void_dxvk64_native_call(vk, vn, 11, la) == 0 && m[5]) {
            for (int k = 0; k < 6; k++) {
                const float *v = (const float *)void_guest64_mapped(m[5] + voff + (vbase + idx[k]) * (uint64_t)stride, 16);
                if (!v) continue;
                float cl[4];
                for (int r = 0; r < 4; r++) cl[r] = g_vs_c0[r*4] * v[0] + g_vs_c0[r*4+1] * v[1] + g_vs_c0[r*4+2] * v[2] + g_vs_c0[r*4+3];
                fprintf(stderr, "[d3d9]   v%u = %g %g %g  clip %g %g %g %g\n", idx[k], v[0], v[1], v[2], cl[0], cl[1], cl[2], cl[3]);
                uint32_t words = stride / 4 < 24 ? stride / 4 : 24;            /* the whole vertex, each word as float and hex */
                const uint32_t *w = (const uint32_t *)void_guest64_mapped(m[5] + voff + (vbase + idx[k]) * (uint64_t)stride, words * 4);
                char line[24 * 24]; size_t n = 0;
                for (uint32_t q = 0; w && q < words && n < sizeof line; q++) {
                    float f; memcpy(&f, &w[q], 4);
                    n += (size_t)snprintf(line + n, sizeof line - n, " %u:%g/%08x", q * 4, f, w[q]);
                }
                if (w) fprintf(stderr, "[d3d9]     words%s\n", line);
            }
            if (slot == 82 && stride >= 40) {                                   /* every vertex the draw spans: words 7-9 */
                uint32_t first = (uint32_t)a[2], count = (uint32_t)a[3] < 64 ? (uint32_t)a[3] : 64;
                for (uint32_t k = 0; k < count; k += 4) {
                    char line[400]; size_t n = 0;
                    for (uint32_t q = k; q < k + 4 && q < count; q++) {
                        const uint32_t *w = (const uint32_t *)void_guest64_mapped(m[5] + voff + (vbase + first + q) * (uint64_t)stride, 40);
                        if (!w) break;
                        float u, v; memcpy(&u, &w[8], 4); memcpy(&v, &w[9], 4);
                        n += (size_t)snprintf(line + n, sizeof line - n, "  %u:(%.4f %.4f) c1 %08x", first + q, u, v, w[7]);
                    }
                    fprintf(stderr, "[d3d9]     uv%s\n", line);
                }
            }
            uint64_t ua[1] = { 0 };
            void_dxvk64_native_call(vk, vn, 12, ua);
        }
    }
    if (vn) void_dxvk64_native_release(vn);
    if (in) void_dxvk64_native_release(in);
    for (uint32_t stage = 0; stage < 16; stage++) {                        /* the textures the draw samples */
        m[6] = 0;
        uint64_t ta[2] = { stage, scratch + 48 };                            /* GetTexture(stage, &tex) */
        if (void_dxvk64_native_call(KIND_DEVICE, device, 64, ta) != 0 || !m[6]) continue;
        unsigned tk = 0;
        void *tn = obj_native(m[6], &tk);
        if (!tn) continue;
        uint64_t none[1] = { 0 };
        uint32_t levels = (uint32_t)void_dxvk64_native_call(tk, tn, 13, none);           /* GetLevelCount */
        uint64_t da[2] = { 0, scratch + 64 };                                            /* GetLevelDesc(0, &desc) */
        const uint32_t *d = (const uint32_t *)(m + 8);
        memset(m + 8, 0, 32);
        void_dxvk64_native_call(tk, tn, 17, da);
        uint32_t lod = (uint32_t)void_dxvk64_native_call(tk, tn, 12, none);              /* GetLOD */
        uint32_t ss[13] = { 0 };
        for (uint32_t q = 1; q <= 12; q++) {                                             /* GetSamplerState(stage, q, &v) */
            m[7] = 0;
            uint64_t sa2[3] = { stage, q, scratch + 56 };
            void_dxvk64_native_call(KIND_DEVICE, device, 68, sa2);
            ss[q] = (uint32_t)m[7];
        }
        fprintf(stderr, "[d3d9]   stage %u texture %llx: format %u usage %x pool %u %ux%u, %u levels, lod %u; address %u %u, "
                "mag %u min %u mip %u, lodbias %08x maxmip %u aniso %u srgb %u\n", stage,
                (unsigned long long)m[6], d[0], d[2], d[3], d[6], d[7], levels, lod, ss[1], ss[2], ss[5], ss[6], ss[7], ss[8], ss[9],
                ss[10], ss[11]);
        /* stage 9..12 of a managed texture: level 0 written once next to the knobs file, raw (tex-<guest>.bin) */
        static uint64_t dumped[64]; static int ndumped;
        int seen = 0;
        for (int q = 0; q < ndumped; q++) seen |= dumped[q] == m[6];
        uint32_t fmt = d[0], tw = d[6], th = d[7];
        if (stage >= 9 && stage <= 12 && d[3] == 1 && !seen && ndumped < 64) {
            dumped[ndumped++] = m[6];
            for (uint32_t lv = 0; lv < levels && lv < 16; lv++) {           /* every level, one file each */
                uint32_t lw = tw >> lv ? tw >> lv : 1, lh = th >> lv ? th >> lv : 1;
                uint64_t la[4] = { lv, scratch + 96, 0, 0x10 };             /* LockRect(level, &lr, NULL, READONLY) */
                if (void_dxvk64_native_call(tk, tn, 19, la) != 0) continue;
                int32_t pitch = *(const int32_t *)(m + 12);
                uint32_t rows = fmt > 0xFFFFu ? (lh + 3) / 4 : lh;          /* FourCC formats here are 4x4 blocks */
                const uint8_t *bits = pitch > 0 ? (const uint8_t *)void_guest64_mapped(m[13], (uint64_t)pitch * rows) : NULL;
                const char *knobs = getenv("HOST64_D3D_KNOBS"), *slash = knobs ? strrchr(knobs, '/') : NULL;
                char path[512];
                snprintf(path, sizeof path, "%.*s/tex-%llx-L%u-%u-%ux%u-p%d.bin", slash ? (int)(slash - knobs) : 1, slash ? knobs : ".",
                         (unsigned long long)m[6], lv, fmt, lw, lh, pitch);
                FILE *f = bits ? fopen(path, "wb") : NULL;
                if (f) { fwrite(bits, 1, (size_t)pitch * rows, f); fclose(f); fprintf(stderr, "[d3d9]   dumped %s\n", path); }
                uint64_t ua[1] = { lv };
                void_dxvk64_native_call(tk, tn, 20, ua);
            }
        }
        void_dxvk64_native_release(tn);
    }
    {                                                                       /* blend, alpha test, colour write */
        static const uint32_t rs[] = { 27, 19, 20, 171, 206, 207, 208, 15, 24, 25, 14, 168, 7 };
        static const char *rn[] = { "blend", "src", "dst", "op", "sepalpha", "srcA", "dstA", "atest", "aref", "afunc", "zwrite", "cwrite", "z" };
        char line[256]; size_t n = 0;
        for (size_t q = 0; q < sizeof rs / sizeof *rs; q++) {
            m[7] = 0;
            uint64_t ga[2] = { rs[q], scratch + 56 };                       /* GetRenderState(state, &value) */
            void_dxvk64_native_call(KIND_DEVICE, device, 58, ga);
            n += (size_t)snprintf(line + n, sizeof line - n, " %s=%u", rn[q], (uint32_t)m[7]);
        }
        fprintf(stderr, "[d3d9]   states%s\n", line);
    }
    void_heap64_free(scratch);
}

/* knob "vsdump" (with "force N M ..."): the vertex and pixel shaders bound for draws of the listed vertex formats are
 * written once each, as Direct3D 9 bytecode, next to the knobs file (<vs|ps>-<format>-<n>.dxso), and each print their
 * draw count while the word stays. For reading what a costly draw runs; DXVK_SHADER_DUMP_PATH gives the SPIR-V. */
#define SHADER_DUMPS 128
static struct { void *native; int decl, n; uint64_t draws; char vs; } g_shdump[SHADER_DUMPS];
static int g_nshdump;
static void shader_dump_one(void *device, unsigned get_slot, char vs, int decl) {
    uint64_t scratch = void_heap64_alloc(16, 1);
    uint64_t *m = scratch ? (uint64_t *)void_guest64_mapped(scratch, 16) : NULL;
    if (!m) return;
    m[0] = 0;
    uint64_t ga[1] = { scratch };
    unsigned kind = 0;
    void *sn = void_dxvk64_native_call(KIND_DEVICE, device, get_slot, ga) == 0 ? obj_native(m[0], &kind) : NULL;
    void_heap64_free(scratch);
    if (!sn) return;
    int i;
    for (i = 0; i < g_nshdump; i++) if (g_shdump[i].native == sn && g_shdump[i].decl == decl) break;
    if (i < g_nshdump) { g_shdump[i].draws++; void_dxvk64_native_release(sn); return; }
    if (g_nshdump >= SHADER_DUMPS) { void_dxvk64_native_release(sn); return; }
    int n = 0;
    for (int k = 0; k < g_nshdump; k++) n += g_shdump[k].decl == decl && g_shdump[k].vs == vs;
    g_shdump[g_nshdump++] = (typeof(g_shdump[0])){ sn, decl, n, 1, vs };
    uint64_t sz = void_heap64_alloc(8, 1);                                   /* GetFunction(NULL, &size), then the code */
    uint32_t *szp = sz ? (uint32_t *)void_guest64_mapped(sz, 4) : NULL;
    uint64_t fa[2] = { 0, sz };
    if (szp && void_dxvk64_native_call(kind, sn, 4, fa) == 0 && *szp) {
        uint32_t len = *szp;
        uint64_t code = void_heap64_alloc(len, 1);
        const uint8_t *cp = code ? (const uint8_t *)void_guest64_mapped(code, len) : NULL;
        uint64_t fb[2] = { code, sz };
        if (cp && void_dxvk64_native_call(kind, sn, 4, fb) == 0) {
            char path[1200];
            const char *knobs = getenv("HOST64_D3D_KNOBS"), *slash = knobs ? strrchr(knobs, '/') : NULL;
            snprintf(path, sizeof path, "%.*s/%s-%d-%d.dxso", slash ? (int)(slash - knobs) : 1, slash ? knobs : ".",
                     vs ? "vs" : "ps", decl, n);
            FILE *f = fopen(path, "wb");
            if (f) { fwrite(cp, 1, len, f); fclose(f); }
            fprintf(stderr, "[d3d9] vsdump decl %d %s %d: %u bytes to %s\n", decl, vs ? "vs" : "ps", n, len, f ? path : "(failed)");
        }
        if (code) void_heap64_free(code);
    }
    if (sz) void_heap64_free(sz);
    void_dxvk64_native_release(sn);
}
static void knobs_vsdump(void *device) {
    shader_dump_one(device, 93, 1, g_cur_decl);                              /* GetVertexShader */
    shader_dump_one(device, 108, 0, g_cur_decl);                             /* GetPixelShader */
}
static void shader_dump_report(double secs) {
    for (int i = 0; i < g_nshdump; i++) {
        if (g_shdump[i].draws)
            fprintf(stderr, "[d3d9] vsdump decl %d %s %d: %.0f draws/s\n", g_shdump[i].decl, g_shdump[i].vs ? "vs" : "ps",
                    g_shdump[i].n, g_shdump[i].draws / secs);
        g_shdump[i].draws = 0;
    }
}

/* knob "pixscissor" (with "force N M ..."): those draws run with a 1x1 scissor rectangle, and the game's scissor state
 * comes back after each one. Their vertices are still fetched, shaded and clipped while almost no pixel is: what the
 * frame gains is what their pixels cost. */
static void *g_scissor_device;
static int32_t g_scissor_rect[4];
static uint32_t g_scissor_on;
static void knobs_pixscissor(void *device) {
    uint64_t scratch = void_heap64_alloc(32, 1);
    int32_t *m = scratch ? (int32_t *)void_guest64_mapped(scratch, 32) : NULL;
    if (!m) return;
    uint64_t ga[1] = { scratch };                                            /* GetScissorRect */
    uint64_t sa[2] = { 174, scratch + 16 };                                  /* GetRenderState(SCISSORTESTENABLE) */
    if (void_dxvk64_native_call(KIND_DEVICE, device, 76, ga) == 0 && void_dxvk64_native_call(KIND_DEVICE, device, 58, sa) == 0) {
        memcpy(g_scissor_rect, m, 16); memcpy(&g_scissor_on, m + 4, 4);
        m[0] = 0; m[1] = 0; m[2] = 1; m[3] = 1;
        void_dxvk64_native_call(KIND_DEVICE, device, 75, ga);                 /* SetScissorRect */
        uint64_t on[2] = { 174, 1 };
        void_dxvk64_native_call(KIND_DEVICE, device, 57, on);
        g_scissor_device = device;
    }
    void_heap64_free(scratch);
}
static void knobs_pixscissor_restore(void) {
    uint64_t scratch = void_heap64_alloc(16, 1);
    int32_t *m = scratch ? (int32_t *)void_guest64_mapped(scratch, 16) : NULL;
    if (m) {
        memcpy(m, g_scissor_rect, 16);
        uint64_t ga[1] = { scratch };
        void_dxvk64_native_call(KIND_DEVICE, g_scissor_device, 75, ga);
        void_heap64_free(scratch);
    }
    uint64_t on[2] = { 174, g_scissor_on };
    void_dxvk64_native_call(KIND_DEVICE, g_scissor_device, 57, on);
    g_scissor_device = NULL;
}

/* knob "texps" / "texpsa" (with "force N M ..."): those draws run a ps_2_0 shader that writes what sampler s9 returns
 * at t0: its colour, or its alpha as grey. With "noblend" the screen shows the texture exactly as the GPU samples it,
 * for telling bad texture data from a bad blend or colour. The game's pixel shader comes back after each draw. */
static uint64_t g_texps[2];
static void knobs_texps(void *device, int alpha) {
    if (!g_texps[alpha]) {
        const uint32_t code[] = { 0xFFFF0200u, 0x0200001Fu, 0x80000000u, 0xB0030000u,          /* ps_2_0; dcl t0.xy */
                                  0x0200001Fu, 0x90000000u, 0xA00F0809u,                        /* dcl_2d s9 */
                                  0x03000042u, 0x800F0000u, 0xB0E40000u, 0xA0E40809u,           /* texld r0, t0, s9 */
                                  0x02000001u, 0x800F0800u, alpha ? 0x80FF0000u : 0x80E40000u, /* mov oC0, r0 (.wwww) */
                                  0x0000FFFFu };
        uint64_t buf = void_heap64_alloc(sizeof code + 8, 1);
        uint8_t *m = buf ? (uint8_t *)void_guest64_mapped(buf, sizeof code + 8) : NULL;
        if (!m) return;
        memcpy(m, code, sizeof code);
        uint64_t av[2] = { buf, buf + sizeof code };
        if (void_dxvk64_native_call(KIND_DEVICE, device, 106, av) == 0) memcpy(&g_texps[alpha], m + sizeof code, 8);
        fprintf(stderr, "[d3d9] texture pixel shader (%s) 0x%llx\n", alpha ? "alpha" : "colour", (unsigned long long)g_texps[alpha]);
        if (!g_texps[alpha]) return;
    }
    uint64_t av[1] = { g_texps[alpha] };
    void_dxvk64_native_call(KIND_DEVICE, device, 107, av);
    g_magenta_device = device;                                    /* the game's shader is put back as after magenta */
}

/* knob "force N M ..." with any of noz, noalphatest, noblend, nocull, nostencil, noscissor, colorwrite: those render
 * states are set off (colour writes on) right before each draw of the listed vertex formats, and left so. */
static void knobs_force(void *device, unsigned slot, const uint64_t *args) {
    if ((slot != 81 && slot != 82) || g_cur_decl < 0 || !knob("force ") || !knob_list_has("force", g_cur_decl)
        || !knobs_rt_match()) return;
    static const struct { const char *word; uint32_t state, value; } k[] = {
        { "noz", 7, 0 }, { "noalphatest", 15, 0 }, { "noblend", 27, 0 }, { "nocull", 22, 1 }, { "nostencil", 52, 0 },
        { "noscissor", 174, 0 }, { "colorwrite", 168, 0xF },
    };
    for (size_t i = 0; i < sizeof k / sizeof *k; i++)
        if (knob(k[i].word)) { uint64_t av[2] = { k[i].state, k[i].value }; void_dxvk64_native_call(KIND_DEVICE, device, 57, av); }
    if (knob("magenta")) knobs_magenta(device);
    else if (knob("texpsa")) knobs_texps(device, 1);
    else if (knob("texps")) knobs_texps(device, 0);
    if (knob("vsdump")) knobs_vsdump(device);
    if (knob("pixscissor")) knobs_pixscissor(device);
    if (knob("vbdump")) knobs_vbdump(device, slot, args);
    else memset(g_vbdumped, 0, sizeof g_vbdumped);
}

static void knobs_tick(void) {
    static uint64_t checked;
    static unsigned calls;
    if (++calls & 1023u) return;                                  /* the clock costs more than most Direct3D calls */
    uint64_t now = void_host64_now_ns();
    if (now - checked < 1000000000ull) return;
    double secs = checked ? (double)(now - checked) / 1e9 : 1.0;
    checked = now;
    if (knob("stats"))
        fprintf(stderr, "[d3d9] per second: %.0f draws, %.0f instanced stream settings, %.0f query issues, results %.0f zero, "
                "%.0f non-zero, %.0f pending, %.0f forced visible\n", g_kst.draws / secs, g_kst.freq / secs, g_kst.issues / secs,
                g_kst.zero / secs, g_kst.nonzero / secs, g_kst.pending / secs, g_kst.forced / secs);
    if (knob("decls")) { fprintf(stderr, "[d3d9] --- vertex formats ---\n"); decls_report(secs); }
    if (knob("vsdump")) shader_dump_report(secs);
    memset(&g_kst, 0, sizeof g_kst);
    g_knob_words[0] = 0;
    FILE *f = fopen(getenv("HOST64_D3D_KNOBS"), "r");
    if (f) { size_t n = fread(g_knob_words, 1, sizeof g_knob_words - 1, f); g_knob_words[n] = 0; fclose(f); }
    /* knob "frame": the next whole frame is traced as HOST64_TRACE_D3D=frame:N would, once per appearance of the word */
    static int frame_armed;
    if (knob("frame") && !frame_armed && g_d3d_trace != 1 && g_d3d_trace != 2) {
        g_d3d_trace = 3; g_d3d_frame_at = g_d3d_frames_seen + 1; frame_armed = 1;
        fprintf(stderr, "[d3d9] tracing frame %u\n", g_d3d_frame_at);
    } else if (!knob("frame")) frame_armed = 0;
}
static void knobs_after(unsigned kind, unsigned slot, const uint64_t *a, uint64_t *r) {
    static int query_kind = -2;
    if (query_kind == -2) {
        query_kind = -1;
        for (unsigned k = 0; k < NKINDS; k++) if (!strcmp(dxvk64_interfaces[k].name, "IDirect3DQuery9")) query_kind = (int)k;
    }
    knobs_tick();
    if (kind == KIND_DEVICE) {
        if (slot == 81 || slot == 82) {
            g_kst.draws++;
            if (g_cur_decl >= 0 && knobs_rt_match()) {
                g_decl[g_cur_decl].draws++;
                if (g_stream0_freq != 1) g_decl[g_cur_decl].instanced++;
            }
            if (g_magenta_device) {                                 /* the game's pixel shader again */
                uint64_t av[1] = { g_cur_ps };
                void_dxvk64_native_call(KIND_DEVICE, g_magenta_device, 107, av);
                g_magenta_device = NULL;
            }
            if (g_scissor_device) knobs_pixscissor_restore();       /* the game's scissor state again */
        } else if (slot == 94 && a[0] < 4) {                        /* SetVertexShaderConstantF: keep c0-c3 */
            const float *f = (const float *)void_guest64_mapped(a[1], 16 * (size_t)a[2]);
            for (uint64_t i = 0; f && i < a[2] && a[0] + i < 4; i++) memcpy(g_vs_c0 + 4 * (a[0] + i), f + 4 * i, 16);
        } else if (slot == 107) {                                   /* SetPixelShader */
            g_cur_ps = a[0];
        } else if (slot == 102) {                                   /* SetStreamSourceFreq(stream, setting) */
            if ((uint32_t)a[1] != 1) g_kst.freq++;
            if ((uint32_t)a[0] == 0) g_stream0_freq = (uint32_t)a[1];
        } else if (slot == 87 && knob("decls")) decls_set(a[0]);    /* SetVertexDeclaration */
        else if (slot == 89) g_cur_decl = -1;                        /* SetFVF */
        else if (slot == 37 && a[0] == 0 && knob("rtfmt")) g_rt0_fmt = surface_format(a[1]);   /* SetRenderTarget(0, s) */
        return;
    }
    if ((int)kind != query_kind) return;
    if (slot == 6) { g_kst.issues++; return; }                     /* Issue(flags) */
    if (slot != 7 || (uint32_t)a[1] < 4) return;                   /* GetData(pData, size, flags) */
    uint32_t *v = a[0] ? (uint32_t *)void_guest64_mapped(a[0], 4) : NULL;
    if ((uint32_t)*r == 1) g_kst.pending++;
    else if (*r == 0 && v) { if (*v) g_kst.nonzero++; else g_kst.zero++; }
    if (knob("queries-visible") && v && ((uint32_t)*r == 1 || (*r == 0 && !*v))) { *v = 0x10000; *r = 0; g_kst.forced++; }
}

/* Event queries a frame behind. An engine that issues an event query at the start of a frame and spins on GetData
 * until it is done waits for the GPU to finish everything before it: the game thread and the GPU take turns instead
 * of overlapping (a 64-bit game spent a quarter of its game thread polling, with the GPU at 86%). Windows drivers
 * queue frames ahead, and so does this: each Issue(END) of an event query also issues one of two helper event
 * queries, and while the game's query is pending, GetData answers done once the helper issued at the previous event
 * Issue is done. The CPU runs at most one event ahead; DXVK's frame latency limit still applies. HOST64_EVENT_LAG=0
 * turns it off. */
static int g_query_kind = -2;
static int query_kind_of(void) {
    if (g_query_kind == -2) {
        g_query_kind = -1;
        for (unsigned k = 0; k < NKINDS; k++) if (!strcmp(dxvk64_interfaces[k].name, "IDirect3DQuery9")) g_query_kind = (int)k;
    }
    return g_query_kind;
}
static int g_event_lag = -1;
static void *g_event_helper[2];
static int g_event_helper_issued[2], g_event_next;
static int event_lag_on(void) {
    if (g_event_lag < 0) { const char *v = getenv("HOST64_EVENT_LAG"); g_event_lag = !(v && *v == '0'); }
    return g_event_lag;
}
/* After a successful CreateQuery(type, ppQuery): mark event queries and make the helpers once. */
static void event_lag_created(void *device, const uint64_t *a) {
    if ((uint32_t)a[0] != 8u || !event_lag_on()) return;                    /* D3DQUERYTYPE_EVENT */
    const uint64_t *pq = (const uint64_t *)void_guest64_mapped(a[1], 8);
    d3d_obj *q = pq && *pq ? find_obj(*pq) : NULL;
    if (!q) return;
    q->event_query = 1; q->helper = -1;
    for (int i = 0; i < 2; i++) {
        if (g_event_helper[i]) continue;
        uint64_t scratch = void_heap64_alloc(16, 1);
        uint64_t *out = scratch ? (uint64_t *)void_guest64_mapped(scratch, 8) : NULL;
        if (!out) return;
        *out = 0;
        uint64_t ca[2] = { 8, scratch };
        d3d_obj *h = void_dxvk64_native_call(KIND_DEVICE, device, 118, ca) == 0 && *out ? find_obj(*out) : NULL;
        if (h) { g_event_helper[i] = h->native; void_dxvk64_native_addref(h->native); }
        void_heap64_free(scratch);
    }
}
static void event_lag_issued(d3d_obj *q, const uint64_t *a) {
    if (!((uint32_t)a[0] & 1u) || !g_event_helper[0] || !g_event_helper[1]) return;   /* D3DISSUE_END */
    int i = g_event_next; g_event_next ^= 1;
    uint64_t ia[1] = { 1 };
    if (void_dxvk64_native_call((unsigned)query_kind_of(), g_event_helper[i], 6, ia) == 0) { g_event_helper_issued[i] = 1; q->helper = i; }
}
/* GetData(pData, size, flags) said S_FALSE: done after all if the previous event Issue's helper is done. */
static void event_lag_poll(d3d_obj *q, const uint64_t *a, uint64_t *r) {
    if ((uint32_t)*r != 1u || q->helper < 0) return;
    int prev = q->helper ^ 1;
    if (!g_event_helper_issued[prev]) return;
    /* No D3DGETDATA_FLUSH: DXVK marks a query polled with it as stalling and flushes at its next Issue, which split
     * render passes; the game's own poll flushes already. */
    uint64_t ga[3] = { 0, 0, 0 };
    if (void_dxvk64_native_call((unsigned)query_kind_of(), g_event_helper[prev], 7, ga) != 0) return;
    uint32_t *v = a[0] && (uint32_t)a[1] >= 4 ? (uint32_t *)void_guest64_mapped(a[0], 4) : NULL;
    if (v) *v = 1;                                                           /* BOOL TRUE */
    *r = 0;
}

static void com_thunk(CPU *c) {
    unsigned kind, slot;
    if (!slot_get(void_dispatch64_import_target(c), &kind, &slot)) void_host64_fatal("Direct3D 9: unknown method sentinel");
    d3d_obj *o = find_obj(c->rcx);
    if (!o) {
        fprintf(stderr, "[d3d9] %s slot %u called on 0x%llx, which is not an object\n", dxvk64_interfaces[kind].name, slot, (unsigned long long)c->rcx);
        void_host64_fatal("Direct3D 9 call on an invalid object");
        return;
    }
    if (slot == 1) {
        void_dxvk64_native_addref(o->native); c->rax = (uint32_t)++o->refs;
        if (d3d_traced(kind, slot)) fprintf(stderr, "[d3d9] %s %llx AddRef -> %d\n", dxvk64_interfaces[kind].name, (unsigned long long)o->guest, o->refs);
        return;
    }
    if (slot == 2) {
        void_dxvk64_native_release(o->native);
        c->rax = (uint32_t)--o->refs;
        if (d3d_traced(kind, slot)) fprintf(stderr, "[d3d9] %s %llx Release -> %d\n", dxvk64_interfaces[kind].name, (unsigned long long)o->guest, o->refs);
        /* A surface belongs to its container (the swap chain, a texture): a game may drop its reference to the back
         * buffer and go on using the pointer, so the wrapper stays and the next wrap of the same native finds it. */
        if (o->refs <= 0) {
            if (kind == KIND_SURFACE) o->refs = 0;
            else destroy_obj(o);
        }
        return;
    }
    uint64_t a[MAX_ARGS];
    a[0] = c->rdx; a[1] = c->r8; a[2] = c->r9;
    /* argument i is the (i+1)-th after rcx: [rsp + 8 + 8*(i+1)]. One check for the whole span, the usual case; word
     * by word only where it ends past the committed stack. */
    const uint64_t *stack = (const uint64_t *)void_guest64_mapped(c->rsp + 40, 8ull * (MAX_ARGS - 3));
    if (stack) memcpy(a + 3, stack, 8ull * (MAX_ARGS - 3));
    else for (int i = 3; i < MAX_ARGS; i++) {
        const uint64_t *w = (const uint64_t *)void_guest64_mapped(c->rsp + 8 + 8ull * (uint64_t)(i + 1), 8);
        a[i] = w ? *w : 0;
    }
    if (kind == KIND_DEVICE && slot == SLOT_SETNPATCH) a[0] = c->xmm[1].u64[0] & 0xFFFFFFFFull;
    /* Present(src, dst, hDestWindowOverride, dirty): the guest's window handle means nothing to the native side, which
     * has one surface and refuses an override. A game names its own window here, so dropping it changes nothing. */
    if ((kind == KIND_DEVICE && slot == 17) || (slot == 3 && (int)kind == g_kind_swapchain)) a[2] = 0;
    g_d3d_call.kind = kind; g_d3d_call.slot = slot; memcpy(g_d3d_call.args, a, sizeof g_d3d_call.args);
    uint64_t r;
    if (g_d3d_trace == 2 && kind == KIND_DEVICE) {             /* HOST64_TRACE_D3D=frames: one line per 120 Presents */
        static unsigned draws, clears, textures, locks, frames;
        if (slot >= 81 && slot <= 84) draws++;                 /* DrawPrimitive, DrawIndexedPrimitive and the UP forms */
        else if (slot == 43) clears++;
        else if (slot == 65) textures++;
        if (slot == 17 && ++frames % 120 == 0) {
            fprintf(stderr, "[d3d9] frames %u: last frame-block draws %u clears %u SetTexture %u locks %u\n", frames, draws, clears, textures, locks);
            draws = clears = textures = locks = 0;
        }
    }
    const int frame_traced = g_d3d_trace == 3 && g_d3d_frames_seen == g_d3d_frame_at;
    if (frame_traced) {
        const uint64_t *ra = (const uint64_t *)void_guest64_mapped(c->rsp, 8);       /* the guest caller, for finding it in the lift */
        fprintf(stderr, "[d3d9] %s slot %u (%llx %llx %llx %llx) on %llx from %llx\n", dxvk64_interfaces[kind].name, slot, (unsigned long long)a[0],
                (unsigned long long)a[1], (unsigned long long)a[2], (unsigned long long)a[3], (unsigned long long)o->guest, ra ? (unsigned long long)*ra : 0ull);
    }
    if (g_d3d_trace == 3 && kind == KIND_DEVICE && slot == 17) g_d3d_frames_seen++;
    if (d3d_traced(kind, slot)) fprintf(stderr, "[d3d9] %s slot %u (%llx %llx %llx)\n", dxvk64_interfaces[kind].name, slot, (unsigned long long)a[0], (unsigned long long)a[1], (unsigned long long)a[2]);
    if ((slot == 6 || slot == 7) && (int)kind == g_kind_d3d9 && adapter_modes(kind, o, slot, a, &r)) {
        c->rax = (uint32_t)r;
        return;
    }
    if (frame_traced && kind == KIND_DEVICE && (slot == 81 || slot == 82)) fprintf(stderr, "[d3d9]   decl %d\n", g_cur_decl);
    if (frame_traced && kind == KIND_DEVICE && slot == 82)                       /* DrawIndexedPrimitive: StartIndex, primCount */
        fprintf(stderr, "[d3d9]   start %u prims %u\n", (unsigned)a[4], (unsigned)a[5]);
    if (frame_traced && kind == KIND_DEVICE && (slot == 37 || slot == 39)) {     /* SetRenderTarget(i, s), SetDepthStencilSurface(s) */
        d3d_obj *t = find_obj(slot == 37 ? a[1] : a[0]);
        uint64_t buf = t ? void_heap64_alloc(64, 1) : 0;
        if (buf) {
            uint64_t ga[1] = { buf };
            const uint32_t *d = (const uint32_t *)void_guest64_mapped(buf, 32);
            if (void_dxvk64_native_call(t->kind, t->native, 12, ga) == 0 && d)
                fprintf(stderr, "[d3d9]   surface %ux%u format %u usage %x\n", d[6], d[7], d[0], d[2]);
            void_heap64_free(buf);
        }
    }
    if (frame_traced && kind == KIND_DEVICE && (slot == 94 || slot == 109)) {          /* shader constants: register, pointer, count */
        const float *f = (const float *)void_guest64_mapped(a[1], 16);
        for (unsigned i = 0; f && i < (unsigned)a[2] && i < 32; i++) fprintf(stderr, "[d3d9]   c%u = %g %g %g %g\n", (unsigned)a[0] + i, f[i*4], f[i*4+1], f[i*4+2], f[i*4+3]);
    }
    if (frame_traced && slot == 12 && (int)kind == g_kind_vb) {
        const float *f = g_last_vb_lock && g_last_vb_size ? (const float *)void_guest64_mapped(g_last_vb_lock, g_last_vb_size < 112 ? g_last_vb_size : 112) : NULL;
        for (unsigned i = 0; f && i < 28 && i < g_last_vb_size / 4; i++) fprintf(stderr, "%s%g", i ? " " : "[d3d9]   vb ", f[i]);
        fprintf(stderr, "\n");
    }
    if (g_knobs < 0) g_knobs = getenv("HOST64_D3D_KNOBS") != NULL;
    if (g_knobs && kind == KIND_DEVICE) knobs_force(o->native, slot, a);
    if (g_knobs && slot == 12 && buf_kind(kind)) buf_unlocking(o);
    if (g_knobs && knobs_drop(kind, slot)) r = 0;
    else r = void_dxvk64_native_call(kind, o->native, slot, a);
    if (g_knobs) knobs_after(kind, slot, a, &r);
    if (kind == KIND_DEVICE && slot == 118 && r == 0) event_lag_created(o->native, a);
    else if (o->event_query && (int)kind == query_kind_of()) {
        if (slot == 6 && r == 0) event_lag_issued(o, a);
        else if (slot == 7) event_lag_poll(o, a, &r);
    }
    if (g_knobs && slot == 11 && r == 0 && buf_kind(kind)) buf_locked(o, a);
    if (slot == 11 && !r && (int)kind == g_kind_vb) {
        const uint64_t *pp = (const uint64_t *)void_guest64_mapped(a[2], 8); g_last_vb_lock = pp ? *pp : 0; g_last_vb_size = (unsigned)a[1];   /* Lock(offset, size, ppbData, flags) */
    }
    if (frame_traced) fprintf(stderr, "[d3d9]   slot %u -> %x\n", slot, (unsigned)r);
    if (d3d_traced(kind, slot)) fprintf(stderr, "[d3d9]   -> %x\n", (unsigned)r);
    if (kind == KIND_DEVICE && slot == SLOT_GETNPATCH) { c->xmm[0].u64[0] = r & 0xFFFFFFFFull; c->xmm[0].u64[1] = 0; }
    else c->rax = (uint32_t)r;
}

static void d_Direct3DCreate9(CPU *c) {
    const char *renderer = getenv("VOID_RENDERER");
    if (renderer && !strcmp(renderer, "gles")) c->rax = void_d3d9gl64_create9(c, (uint32_t)A0(c));
    else c->rax = void_dxvk64_native_create9((uint32_t)A0(c));
}


void void_d3d9_64_register(void) {
    if (g_registered) return;
    g_registered = 1;
    d3d_trace_init();
    g_kind_d3d9 = kind_named("IDirect3D9");
    g_kind_vb = kind_named("IDirect3DVertexBuffer9");
    g_kind_swapchain = kind_named("IDirect3DSwapChain9");
    for (unsigned k = 0; k < NKINDS; k++)
        for (int s = 0; s < dxvk64_interfaces[k].count; s++) {
            char *name = (char *)malloc(32);
            if (!name) abort();
            snprintf(name, 32, "%u.%d", k, s);
            void_shim64_register("d3d9com", name, com_thunk);
        }
    void_shim64_register("d3d9.dll", "Direct3DCreate9", d_Direct3DCreate9);
}
