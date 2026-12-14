/* D3DX 9 for the 64-bit host. Objects are guest COM objects made of host shims; D3DX work that needs the device
 * goes to the device through its COM methods (the same path a guest call takes), with guest addresses as arguments.
 *
 * This is the part of D3DX the game has used so far: the font and sprite helpers (which draw nothing yet), buffers,
 * a few math and size functions. Everything else the game imports stops with its name until it is needed. */
#include "host64.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#undef A0
#undef A1
#undef A2
#undef A3
#define A0(c) ((c)->rcx)
#define A1(c) ((c)->rdx)
#define A2(c) ((c)->r8)
#define A3(c) ((c)->r9)

#define DX_OK 0u
#define DX_E_INVALIDARG 0x80070057u
#define DX_E_OUTOFMEMORY 0x8007000Eu

/* Stack argument i (i >= 4) of the shim now running: 0-based, 4 is the fifth. */
static uint64_t dx_stack(CPU *c, int i) {
    const uint64_t *w = (const uint64_t *)void_guest64_mapped(c->rsp + 8 + 8ull * (uint64_t)i, 8);
    return w ? *w : 0;
}
static uint32_t dx_float_bits(uint64_t slot) { return (uint32_t)slot; }
static float dx_float(uint64_t slot) { uint32_t b = (uint32_t)slot; float f; memcpy(&f, &b, 4); return f; }

/* ---- objects: [vtable][refs u32][pad][host state pointer], the vtable shared by every object of a tag ---- */
typedef struct { const char *tag; uint64_t vt; } dx_vtable;
static dx_vtable g_dx_vt[16];
static int g_dx_nvt;

static void dx_ref(CPU *c);
static void dx_unref(CPU *c);
static void dx_qi(CPU *c);

static uint64_t dx_object(const char *tag, const void_shim64_fn *methods, int nmethods, void *state) {
    uint64_t vt = 0;
    for (int i = 0; i < g_dx_nvt; i++) if (!strcmp(g_dx_vt[i].tag, tag)) vt = g_dx_vt[i].vt;
    if (!vt) {
        if (g_dx_nvt >= 16) void_host64_fatal("too many D3DX interfaces");
        vt = void_heap64_alloc(8ull * (uint64_t)(3 + nmethods), 1);
        uint64_t *v = (uint64_t *)void_guest64_mapped(vt, 8ull * (uint64_t)(3 + nmethods));
        if (!vt || !v) void_host64_fatal("cannot allocate a D3DX vtable");
        static const void_shim64_fn base[3] = { dx_qi, dx_ref, dx_unref };
        for (int i = 0; i < 3 + nmethods; i++) {
            char *name = (char *)malloc(64);
            if (!name) abort();
            snprintf(name, 64, "%s.%d", tag, i);
            void_shim64_register("d3dxcom", name, i < 3 ? base[i] : methods[i - 3]);
            v[i] = void_hle64_dynamic("d3dxcom", name);
        }
        g_dx_vt[g_dx_nvt].tag = tag; g_dx_vt[g_dx_nvt].vt = vt; g_dx_nvt++;
    }
    uint64_t obj = void_heap64_alloc(24, 1);
    uint64_t *o = (uint64_t *)void_guest64_mapped(obj, 24);
    if (!obj || !o) void_host64_fatal("cannot allocate a D3DX object");
    o[0] = vt;
    ((uint32_t *)o)[2] = 1;
    o[2] = (uint64_t)(uintptr_t)state;
    return obj;
}
static void *dx_state(CPU *c) {
    const uint64_t *o = (const uint64_t *)void_guest64_mapped(c->rcx, 24);
    return o ? (void *)(uintptr_t)o[2] : NULL;
}
static void dx_qi(CPU *c) {
    uint64_t *pv = (uint64_t *)void_guest64_mapped(A2(c), 8);
    uint32_t *refs = (uint32_t *)void_guest64_mapped(c->rcx + 8, 4);
    if (!pv || !refs) { c->rax = DX_E_INVALIDARG; return; }
    *pv = c->rcx; ++*refs;
    c->rax = DX_OK;
}
static void dx_ref(CPU *c) {
    uint32_t *refs = (uint32_t *)void_guest64_mapped(c->rcx + 8, 4);
    c->rax = refs ? ++*refs : 0;
}
static void (*g_dx_free_state)(void *);
static void dx_unref(CPU *c) {
    uint32_t *refs = (uint32_t *)void_guest64_mapped(c->rcx + 8, 4);
    if (!refs || !*refs) { c->rax = 0; return; }
    c->rax = --*refs;
    if (!*refs) {                                              /* the state is plain heap memory owned by the object */
        void *st = dx_state(c);
        free(st);
        void_heap64_free(c->rcx);
    }
}
static void dx_zero(CPU *c) { c->rax = 0; }
static void dx_invalid(CPU *c) { c->rax = 0x8876086Cu; }       /* D3DERR_INVALIDCALL */

/* ---- ID3DXBuffer: GetBufferPointer, GetBufferSize ---- */
typedef struct { uint64_t data; uint32_t size; } dx_buffer;
static void buf_ptr(CPU *c) { dx_buffer *b = (dx_buffer *)dx_state(c); c->rax = b ? b->data : 0; }
static void buf_size(CPU *c) { dx_buffer *b = (dx_buffer *)dx_state(c); c->rax = b ? b->size : 0; }
static uint64_t make_buffer(uint32_t size) {
    static const void_shim64_fn m[] = { buf_ptr, buf_size };
    dx_buffer *b = (dx_buffer *)calloc(1, sizeof *b);
    if (!b) return 0;
    b->size = size;
    b->data = void_heap64_alloc(size ? size : 1, 1);
    return dx_object("ID3DXBuffer", m, 2, b);
}
static void d_CreateBuffer(CPU *c) {                           /* size, ppBuffer */
    uint64_t *pv = (uint64_t *)void_guest64_mapped(A1(c), 8);
    if (!pv) { c->rax = DX_E_INVALIDARG; return; }
    *pv = make_buffer((uint32_t)A0(c));
    c->rax = *pv ? DX_OK : DX_E_OUTOFMEMORY;
}

/* ---- ID3DXFont: nothing is drawn yet, but the sizes and the calls succeed ---- */
typedef struct { uint64_t device; int32_t height; } dx_font;
static void font_get_device(CPU *c) {
    dx_font *f = (dx_font *)dx_state(c);
    uint64_t *pv = (uint64_t *)void_guest64_mapped(A1(c), 8);
    if (!f || !pv) { c->rax = DX_E_INVALIDARG; return; }
    *pv = f->device;                                           /* the device keeps its reference to itself */
    c->rax = DX_OK;
}
static void font_zero_desc_a(CPU *c) { dx_font *f = (dx_font *)dx_state(c); void *p = void_guest64_mapped(A1(c), 56); if (!p || !f) { c->rax = DX_E_INVALIDARG; return; } memset(p, 0, 56); *(int32_t *)p = f->height; c->rax = DX_OK; }
static void font_zero_desc_w(CPU *c) { dx_font *f = (dx_font *)dx_state(c); void *p = void_guest64_mapped(A1(c), 92); if (!p || !f) { c->rax = DX_E_INVALIDARG; return; } memset(p, 0, 92); *(int32_t *)p = f->height; c->rax = DX_OK; }
static void font_metrics_a(CPU *c) { dx_font *f = (dx_font *)dx_state(c); void *p = void_guest64_mapped(A1(c), 56); if (p && f) { memset(p, 0, 56); *(int32_t *)p = f->height; } c->rax = 1; }
static void font_metrics_w(CPU *c) { dx_font *f = (dx_font *)dx_state(c); void *p = void_guest64_mapped(A1(c), 60); if (p && f) { memset(p, 0, 60); *(int32_t *)p = f->height; } c->rax = 1; }
static void font_get_dc(CPU *c) { c->rax = 0x00040002u; }
static void font_draw(CPU *c) { dx_font *f = (dx_font *)dx_state(c); c->rax = f ? (uint32_t)f->height : 0; }
static uint64_t make_font(uint64_t device, int32_t height) {
    static const void_shim64_fn m[] = {
        font_get_device, font_zero_desc_a, font_zero_desc_w, font_metrics_a, font_metrics_w, font_get_dc, dx_invalid,   /* GetDevice .. GetGlyphData */
        dx_zero, dx_zero, dx_zero, dx_zero,                                                                             /* Preload* x4 */
        font_draw, font_draw, dx_zero, dx_zero };                                                                      /* DrawTextA/W, OnLostDevice, OnResetDevice */
    dx_font *f = (dx_font *)calloc(1, sizeof *f);
    if (!f) return 0;
    f->device = device; f->height = height;
    return dx_object("ID3DXFont", m, (int)(sizeof m / sizeof *m), f);
}
static void d_CreateFont(CPU *c) {                             /* device, height, ..., faceName(10), ppFont(11) */
    uint64_t *pv = (uint64_t *)void_guest64_mapped(dx_stack(c, 11), 8);
    if (!pv) { c->rax = DX_E_INVALIDARG; return; }
    *pv = make_font(A0(c), (int32_t)A1(c));
    c->rax = *pv ? DX_OK : DX_E_OUTOFMEMORY;
}

/* ---- ID3DXSprite ---- */
static void sprite_get_device(CPU *c) {
    uint64_t *pv = (uint64_t *)void_guest64_mapped(A1(c), 8);
    uint64_t *dev = (uint64_t *)dx_state(c);
    if (!pv || !dev) { c->rax = DX_E_INVALIDARG; return; }
    *pv = *dev;
    c->rax = DX_OK;
}
static void sprite_get_transform(CPU *c) {
    float *m = (float *)void_guest64_mapped(A1(c), 64);
    if (!m) { c->rax = DX_E_INVALIDARG; return; }
    memset(m, 0, 64); m[0] = m[5] = m[10] = m[15] = 1.0f;
    c->rax = DX_OK;
}
static void d_CreateSprite(CPU *c) {                           /* device, ppSprite */
    static const void_shim64_fn m[] = {
        sprite_get_device, sprite_get_transform, dx_zero /*SetTransform*/, dx_zero /*SetWorldViewRH*/, dx_zero /*SetWorldViewLH*/,
        dx_zero /*Begin*/, dx_zero /*Draw*/, dx_zero /*Flush*/, dx_zero /*End*/, dx_zero /*OnLostDevice*/, dx_zero /*OnResetDevice*/ };
    uint64_t *pv = (uint64_t *)void_guest64_mapped(A1(c), 8);
    uint64_t *dev = (uint64_t *)malloc(8);
    if (!pv || !dev) { free(dev); c->rax = DX_E_INVALIDARG; return; }
    *dev = A0(c);
    *pv = dx_object("ID3DXSprite", m, (int)(sizeof m / sizeof *m), dev);
    c->rax = *pv ? DX_OK : DX_E_OUTOFMEMORY;
}

/* ---- sizes and math ---- */
static void d_GetFVFVertexSize(CPU *c) {
    uint32_t fvf = (uint32_t)A0(c), size = 0;
    switch (fvf & 0x400E) {
    case 0x002: size = 12; break;
    case 0x004: size = 16; break;
    case 0x006: size = 16; break;
    case 0x008: size = 20; break;
    case 0x00A: size = 24; break;
    case 0x00C: size = 28; break;
    case 0x00E: size = 32; break;
    default: break;
    }
    if (fvf & 0x10) size += 12;                                /* normal */
    if (fvf & 0x20) size += 4;                                 /* point size */
    if (fvf & 0x40) size += 4;                                 /* diffuse */
    if (fvf & 0x80) size += 4;                                 /* specular */
    unsigned n = (fvf >> 8) & 0xF;
    for (unsigned i = 0; i < n; i++) {
        switch ((fvf >> (16 + 2 * i)) & 3) { case 0: size += 8; break; case 1: size += 12; break; case 2: size += 16; break; default: size += 4; break; }
    }
    c->rax = size;
}
static void d_GetShaderSize(CPU *c) {                          /* the bytes of a shader up to and including its end token */
    uint64_t va = A0(c);
    uint32_t off = 4;
    for (;;) {
        const uint32_t *t = (const uint32_t *)void_guest64_mapped(va + off, 4);
        if (!t || off > (16u << 20)) { c->rax = 0; return; }
        uint32_t tok = *t, len = (tok & 0xFFFF) == 0xFFFE ? (tok >> 16) & 0x7FFF : (tok >> 24) & 15;
        if ((tok & 0xFFFF) == 0xFFFF) { c->rax = off + 4; return; }
        off += 4 * (len + 1);
    }
}
static void d_Vec3Normalize(CPU *c) {                          /* out, v: returns out */
    float *o = (float *)void_guest64_mapped(A0(c), 12);
    const float *v = (const float *)void_guest64_mapped(A1(c), 12);
    if (!o || !v) { c->rax = 0; return; }
    float x = v[0], y = v[1], z = v[2], l = sqrtf(x * x + y * y + z * z);
    if (l > 0.0f) { float r = 1.0f / l; o[0] = x * r; o[1] = y * r; o[2] = z * r; } else { o[0] = o[1] = o[2] = 0.0f; }
    c->rax = A0(c);
}
static void d_MatrixOrthoOffCenterLH(CPU *c) {                 /* out, l(xmm1), r(xmm2), b(xmm3), t, zn, zf on the stack */
    float *m = (float *)void_guest64_mapped(A0(c), 64);
    if (!m) { c->rax = 0; return; }
    float l = c->xmm[1].f32[0], r = c->xmm[2].f32[0], b = c->xmm[3].f32[0];
    float t = dx_float(dx_stack(c, 4)), zn = dx_float(dx_stack(c, 5)), zf = dx_float(dx_stack(c, 6));
    memset(m, 0, 64);
    m[0] = 2.0f / (r - l); m[5] = 2.0f / (t - b); m[10] = 1.0f / (zf - zn);
    m[12] = (l + r) / (l - r); m[13] = (t + b) / (b - t); m[14] = zn / (zn - zf); m[15] = 1.0f;
    c->rax = A0(c);
}

/* ---- ID3DXEffectPool: only a token to pass back to D3DXCreateEffect ---- */
static void d_CreateEffectPool(CPU *c) {
    uint64_t *pv = (uint64_t *)void_guest64_mapped(A0(c), 8);
    if (!pv) { c->rax = DX_E_INVALIDARG; return; }
    *pv = dx_object("ID3DXEffectPool", NULL, 0, NULL);
    c->rax = *pv ? DX_OK : DX_E_OUTOFMEMORY;
}

/* ---- textures: DDS files only (what the game ships), loaded through the device's own COM methods ---- */
#define DX_E_INVALIDDATA 0x88760B59u
#define DX_E_NOTFOUND 0x88760866u
#define TX_DEFAULT 0xFFFFFFFFu
#define TX_DEFAULT_NONPOW2 0xFFFFFFFEu
#define TX_FROM_FILE 0xFFFFFFFDu
#define TX_FOURCC(a, b, c, d) ((uint32_t)(a) | (uint32_t)(b) << 8 | (uint32_t)(c) << 16 | (uint32_t)(d) << 24)

/* Call slot `slot` of the guest COM object `obj` with `this` first, from inside a shim. */
static uint64_t tx_com(CPU *c, uint64_t obj, int slot, const uint64_t *args, int n) {
    const uint64_t *vt = (const uint64_t *)void_guest64_mapped(obj, 8);
    const uint64_t *fn = vt ? (const uint64_t *)void_guest64_mapped(*vt + 8ull * (uint64_t)slot, 8) : NULL;
    uint64_t a[16];
    if (!fn || n > 15) return 0x80004005u;
    a[0] = obj;
    for (int i = 0; i < n; i++) a[i + 1] = args[i];
    return void_call_guest64(c, *fn, a, n + 1, 0) & 0xFFFFFFFFu;
}

typedef struct { uint32_t width, height, depth, mips, format, rtype, offset; } tx_info;   /* rtype: 3 texture, 4 volume, 5 cube */

static uint32_t tx_dds_format(const uint8_t *pf) {
    uint32_t v[8];
    memcpy(v, pf, 32);
    uint32_t flags = v[1], fourcc = v[2], bits = v[3], r = v[4], g = v[5], b = v[6], a = v[7];
    if (flags & 0x4) return fourcc;
    if (flags & 0x40) {
        if (bits == 32) {
            if (r == 0xFF0000 && g == 0xFF00 && b == 0xFF) return (flags & 1) && a ? 21 : 22;
            if (r == 0xFF && g == 0xFF00 && b == 0xFF0000) return (flags & 1) && a ? 32 : 33;
            if (r == 0x3FF00000 && g == 0xFFC00 && b == 0x3FF) return 35;
            if (r == 0x3FF && g == 0xFFC00 && b == 0x3FF00000) return 31;
            if (r == 0xFFFF && g == 0xFFFF0000) return 34;
        }
        if (bits == 24) return 20;
        if (bits == 16) {
            if (r == 0xF800 && g == 0x7E0 && b == 0x1F) return 23;
            if (r == 0x7C00 && g == 0x3E0 && b == 0x1F) return (flags & 1) && a ? 25 : 24;
            if (r == 0xF00 && g == 0xF0 && b == 0xF) return 26;
        }
    }
    if (flags & 0x20000) { if (bits == 8) return 50; if (bits == 16) return (flags & 1) ? 51 : 81; }
    if ((flags & 0x2) && bits == 8) return 28;
    if ((flags & 0x80000) && bits == 16) return 60;
    return 0;
}

/* Bytes per pixel, or per 4x4 block when `block` is set; 0 for a format this loader does not know. */
static uint32_t tx_format_unit(uint32_t f, int *block) {
    *block = 0;
    switch (f) {
    case 21: case 22: case 31: case 32: case 33: case 34: case 35: return 4;
    case 20: return 3;
    case 23: case 24: case 25: case 26: case 51: case 60: case 81: return 2;
    case 28: case 50: return 1;
    case 111: return 2; case 112: return 4; case 113: return 8; case 114: return 4; case 115: return 8; case 116: return 16;
    case TX_FOURCC('D', 'X', 'T', '1'): case TX_FOURCC('A', 'T', 'I', '1'): *block = 1; return 8;
    case TX_FOURCC('D', 'X', 'T', '2'): case TX_FOURCC('D', 'X', 'T', '3'): case TX_FOURCC('D', 'X', 'T', '4'):
    case TX_FOURCC('D', 'X', 'T', '5'): case TX_FOURCC('A', 'T', 'I', '2'): *block = 1; return 16;
    default: return 0;
    }
}
static uint32_t tx_pitch(uint32_t f, uint32_t w) {
    int blk; uint32_t u = tx_format_unit(f, &blk);
    return blk ? ((w + 3) / 4 ? (w + 3) / 4 : 1) * u : w * u;
}
static uint32_t tx_rows(uint32_t f, uint32_t h) {
    int blk; (void)tx_format_unit(f, &blk);
    return blk ? ((h + 3) / 4 ? (h + 3) / 4 : 1) : h;
}

static int tx_parse(const uint8_t *d, uint32_t size, tx_info *t) {
    uint32_t h[31];
    int blk;
    if (!d || size < 128 || memcmp(d, "DDS ", 4)) return 0;
    memcpy(h, d + 4, 124);                                     /* size, flags, height, width, pitch, depth, mips, ... */
    t->height = h[2]; t->width = h[3]; t->depth = h[5]; t->mips = h[6] ? h[6] : 1;
    t->format = tx_dds_format(d + 4 + 72);
    t->rtype = (h[26] & 0x200) ? 5 : (h[26] & 0x200000) ? 4 : 3;       /* caps2 */
    if (t->rtype != 4) t->depth = 1;
    t->offset = 128;
    return t->width && t->height && tx_format_unit(t->format, &blk) != 0;
}

static void tx_fill_info(uint64_t out, const tx_info *t) {
    uint32_t *o = (uint32_t *)void_guest64_mapped(out, 28);
    if (!o) return;
    o[0] = t->width; o[1] = t->height; o[2] = t->depth; o[3] = t->mips; o[4] = t->format; o[5] = t->rtype; o[6] = 4;   /* D3DXIFF_DDS */
}

static uint8_t *tx_read_file(uint64_t name_va, size_t *size) {
    const char *name = (const char *)void_guest64_mapped(name_va, 1);
    return name ? void_files64_read(name, size) : NULL;
}

/* The texture the file describes, made on the device and filled level by level. Format, size and mip count follow the
 * file (a smaller request drops large levels the way D3DX_SKIP_DDS_MIP_LEVELS does; nothing is resampled). */
static uint32_t tx_load(CPU *c, uint64_t device, const uint8_t *d, uint32_t size, uint32_t width, uint32_t mips,
                        uint32_t usage, uint32_t pool, uint32_t filter, uint64_t srcinfo, uint64_t out, int cube) {
    tx_info t;
    if (!tx_parse(d, size, &t)) { fprintf(stderr, "[d3dx] texture data is not a supported DDS (%u bytes)\n", size); return DX_E_INVALIDDATA; }
    tx_fill_info(srcinfo, &t);
    if ((t.rtype == 5) != (cube != 0)) return DX_E_INVALIDDATA;
    uint32_t skip = (filter != TX_DEFAULT && (filter >> 26) & 0x1F) ? (filter >> 26) & 0x1F : 0;
    uint32_t want_w = (width == TX_DEFAULT || width == TX_DEFAULT_NONPOW2 || width == TX_FROM_FILE || !width) ? 0 : width;
    if (want_w) while (skip + 1 < t.mips && (t.width >> skip) > want_w) skip++;
    if (skip >= t.mips) skip = t.mips - 1;
    uint32_t w = t.width >> skip ? t.width >> skip : 1, h = t.height >> skip ? t.height >> skip : 1;
    uint32_t file_levels = t.mips - skip;
    uint32_t levels = (mips == TX_FROM_FILE || mips == TX_DEFAULT || mips == 0 || mips > file_levels) ? file_levels : mips;
    uint64_t *pv = (uint64_t *)void_guest64_mapped(out, 8);
    if (!pv) return DX_E_INVALIDARG;
    uint64_t scratch = void_heap64_alloc(32, 1), lr = scratch + 8;       /* [texture pointer][D3DLOCKED_RECT: pitch, bits] */
    uint64_t *ptex = (uint64_t *)void_guest64_mapped(scratch, 8);
    if (!scratch || !ptex) return DX_E_OUTOFMEMORY;
    *ptex = 0;
    uint32_t hr;
    if (cube) { uint64_t a[7] = { w, levels, usage, t.format, pool, scratch, 0 }; hr = (uint32_t)tx_com(c, device, 25, a, 7); }
    else { uint64_t a[8] = { w, h, levels, usage, t.format, pool, scratch, 0 }; hr = (uint32_t)tx_com(c, device, 23, a, 8); }
    if (hr != DX_OK || !*ptex) {
        fprintf(stderr, "[d3dx] CreateTexture %ux%u format 0x%x failed: 0x%08x\n", w, h, t.format, hr);
        void_heap64_free(scratch);
        return hr ? hr : DX_E_INVALIDARG;
    }
    uint64_t tex = *ptex;
    uint32_t off = t.offset;
    for (int face = 0; face < (cube ? 6 : 1); face++)
        for (uint32_t l = 0; l < t.mips; l++) {
            uint32_t lw = t.width >> l ? t.width >> l : 1, lh = t.height >> l ? t.height >> l : 1;
            uint32_t pitch = tx_pitch(t.format, lw), rows = tx_rows(t.format, lh), bytes = pitch * rows;
            if ((uint64_t)off + bytes > size) {
                static int short_logged;
                if (short_logged++ < 20) fprintf(stderr, "[d3dx] texture data ends before level %u of %u (%ux%u format 0x%x, %u bytes)\n",
                                                 l, t.mips, t.width, t.height, t.format, size);
                goto done;
            }
            if (l >= skip && l - skip < levels) {
                uint32_t dl = l - skip;
                uint64_t la[5] = { dl, lr, 0, 0, 0 }, ua[2] = { dl, 0 };
                int nl = 4, nu = 1;
                if (cube) { la[0] = (uint64_t)face; la[1] = dl; la[2] = lr; nl = 5; ua[0] = (uint64_t)face; ua[1] = dl; nu = 2; }
                if (tx_com(c, tex, 19, la, nl) == DX_OK) {
                    const uint8_t *lrp = (const uint8_t *)void_guest64_mapped(lr, 16);
                    int32_t dpitch = lrp ? *(const int32_t *)lrp : 0;
                    uint64_t bits = lrp ? *(const uint64_t *)(lrp + 8) : 0;
                    uint32_t dw = dpitch > 0 ? (uint32_t)dpitch : pitch;
                    uint8_t *dst = (uint8_t *)void_guest64_mapped(bits, (uint64_t)dw * rows);
                    if (dst) for (uint32_t r = 0; r < rows; r++) memcpy(dst + (uint64_t)r * dw, d + off + (uint64_t)r * pitch, pitch < dw ? pitch : dw);
                    tx_com(c, tex, 20, ua, nu);
                }
            }
            off += bytes;
        }
done:
    void_heap64_free(scratch);
    *pv = tex;
    return DX_OK;
}

static void d_GetImageInfoFromFileInMemory(CPU *c) {           /* data, size, info */
    tx_info t;
    const uint8_t *d = (const uint8_t *)void_guest64_mapped(A0(c), A1(c) ? A1(c) : 1);
    if (!tx_parse(d, (uint32_t)A1(c), &t)) {
        fprintf(stderr, "[d3dx] GetImageInfoFromFileInMemory: unsupported image (%u bytes)\n", (unsigned)A1(c));
        c->rax = DX_E_INVALIDDATA;
        return;
    }
    tx_fill_info(A2(c), &t);
    c->rax = DX_OK;
}
static void d_GetImageInfoFromFileA(CPU *c) {                  /* file, info */
    size_t n = 0; uint8_t *d = tx_read_file(A0(c), &n);
    tx_info t;
    if (!d) { c->rax = DX_E_NOTFOUND; return; }
    int ok = tx_parse(d, (uint32_t)n, &t);
    free(d);
    if (!ok) { c->rax = DX_E_INVALIDDATA; return; }
    tx_fill_info(A1(c), &t);
    c->rax = DX_OK;
}
/* (device, data, size, w, h, mips, usage, format, pool, filter, mipfilter, colorkey, srcinfo, palette, texture) */
static void d_CreateTextureFromFileInMemoryEx(CPU *c) {
    const uint8_t *d = (const uint8_t *)void_guest64_mapped(A1(c), A2(c) ? A2(c) : 1);
    c->rax = tx_load(c, A0(c), d, (uint32_t)A2(c), (uint32_t)A3(c), (uint32_t)dx_stack(c, 5), (uint32_t)dx_stack(c, 6),
                     (uint32_t)dx_stack(c, 8), (uint32_t)dx_stack(c, 9), dx_stack(c, 12), dx_stack(c, 14), 0);
}
/* (device, data, size, edge, mips, usage, format, pool, filter, mipfilter, colorkey, srcinfo, palette, cube) */
static void d_CreateCubeTextureFromFileInMemoryEx(CPU *c) {
    const uint8_t *d = (const uint8_t *)void_guest64_mapped(A1(c), A2(c) ? A2(c) : 1);
    c->rax = tx_load(c, A0(c), d, (uint32_t)A2(c), (uint32_t)A3(c), (uint32_t)dx_stack(c, 4), (uint32_t)dx_stack(c, 5),
                     (uint32_t)dx_stack(c, 7), (uint32_t)dx_stack(c, 8), dx_stack(c, 11), dx_stack(c, 13), 1);
}
/* (device, file, w, h, mips, usage, format, pool, filter, mipfilter, colorkey, srcinfo, palette, texture) */
static void d_CreateTextureFromFileExA(CPU *c) {
    size_t n = 0; uint8_t *d = tx_read_file(A1(c), &n);
    if (!d) { c->rax = DX_E_NOTFOUND; return; }
    c->rax = tx_load(c, A0(c), d, (uint32_t)n, (uint32_t)A2(c), (uint32_t)dx_stack(c, 4), (uint32_t)dx_stack(c, 5),
                     (uint32_t)dx_stack(c, 7), (uint32_t)dx_stack(c, 8), dx_stack(c, 11), dx_stack(c, 13), 0);
    free(d);
}
/* (device, file, edge, mips, usage, format, pool, filter, mipfilter, colorkey, srcinfo, palette, cube) */
static void d_CreateCubeTextureFromFileExA(CPU *c) {
    size_t n = 0; uint8_t *d = tx_read_file(A1(c), &n);
    if (!d) { c->rax = DX_E_NOTFOUND; return; }
    c->rax = tx_load(c, A0(c), d, (uint32_t)n, (uint32_t)A2(c), (uint32_t)A3(c), (uint32_t)dx_stack(c, 4),
                     (uint32_t)dx_stack(c, 6), (uint32_t)dx_stack(c, 7), dx_stack(c, 10), dx_stack(c, 12), 1);
    free(d);
}
/* ---- D3DXFilterTexture(texture, palette, srcLevel, filter): every level below srcLevel is made again from the one
 * above it with a 2x2 box filter, as D3DX does by default. Block-compressed levels are decoded to RGBA, filtered and
 * encoded again. Textures, cube textures (each face) and volume textures (2x2x2) are handled; a level that cannot be
 * locked (a D3DPOOL_DEFAULT texture that is not dynamic) or a format this file does not know is logged and skipped,
 * so the call never fails where Windows would succeed. */
typedef struct { uint8_t r, g, b, a; } tx_px;

static void tx_565(uint16_t c, tx_px *p) {
    p->r = (uint8_t)((c >> 11) * 255 / 31); p->g = (uint8_t)(((c >> 5) & 63) * 255 / 63); p->b = (uint8_t)((c & 31) * 255 / 31);
}
static uint16_t tx_to565(const tx_px *p) {
    return (uint16_t)(((p->r * 31 + 127) / 255) << 11 | ((p->g * 63 + 127) / 255) << 5 | (p->b * 31 + 127) / 255);
}
/* The four colours of a DXTn colour block; `dxt1` allows the 3-colour mode (c0 <= c1) with a transparent fourth. */
static void tx_palette(uint16_t c0, uint16_t c1, int dxt1, tx_px p[4]) {
    tx_565(c0, &p[0]); tx_565(c1, &p[1]);
    p[0].a = p[1].a = 255;
    if (c0 > c1 || !dxt1) {
        p[2].r = (uint8_t)((2 * p[0].r + p[1].r) / 3); p[2].g = (uint8_t)((2 * p[0].g + p[1].g) / 3); p[2].b = (uint8_t)((2 * p[0].b + p[1].b) / 3);
        p[3].r = (uint8_t)((p[0].r + 2 * p[1].r) / 3); p[3].g = (uint8_t)((p[0].g + 2 * p[1].g) / 3); p[3].b = (uint8_t)((p[0].b + 2 * p[1].b) / 3);
        p[2].a = p[3].a = 255;
    } else {
        p[2].r = (uint8_t)((p[0].r + p[1].r) / 2); p[2].g = (uint8_t)((p[0].g + p[1].g) / 2); p[2].b = (uint8_t)((p[0].b + p[1].b) / 2);
        p[2].a = 255;
        p[3].r = p[3].g = p[3].b = p[3].a = 0;
    }
}
/* One DXTn colour block (8 bytes) into 16 pixels. */
static void tx_color_block_dec(const uint8_t *b, tx_px out[16], int dxt1) {
    uint16_t c0 = (uint16_t)(b[0] | b[1] << 8), c1 = (uint16_t)(b[2] | b[3] << 8);
    uint32_t ix = (uint32_t)b[4] | (uint32_t)b[5] << 8 | (uint32_t)b[6] << 16 | (uint32_t)b[7] << 24;
    tx_px p[4];
    tx_palette(c0, c1, dxt1, p);
    for (int i = 0; i < 16; i++) out[i] = p[(ix >> (2 * i)) & 3];
}
/* 16 pixels into one colour block: the endpoints are the ends of the block's colour range along its widest axis,
 * each pixel takes the nearest of the four colours. With `punch` (DXT1 with alpha), pixels under half alpha take the
 * transparent index of the 3-colour mode. */
static void tx_color_block_enc(const tx_px in[16], uint8_t *b, int punch) {
    int lo[3] = { 255, 255, 255 }, hi[3] = { 0, 0, 0 }, any_clear = 0;
    for (int i = 0; i < 16; i++) {
        if (punch && in[i].a < 128) { any_clear = 1; continue; }
        const uint8_t v[3] = { in[i].r, in[i].g, in[i].b };
        for (int k = 0; k < 3; k++) { if (v[k] < lo[k]) lo[k] = v[k]; if (v[k] > hi[k]) hi[k] = v[k]; }
    }
    if (lo[0] > hi[0]) { lo[0] = lo[1] = lo[2] = hi[0] = hi[1] = hi[2] = 0; }
    /* the axis: the channel with the widest range decides which corner pairs the others take */
    int axis = 0;
    for (int k = 1; k < 3; k++) if (hi[k] - lo[k] > hi[axis] - lo[axis]) axis = k;
    tx_px e0 = { (uint8_t)hi[0], (uint8_t)hi[1], (uint8_t)hi[2], 255 }, e1 = { (uint8_t)lo[0], (uint8_t)lo[1], (uint8_t)lo[2], 255 };
    {   /* channels that fall as the axis rises swap their ends */
        int cov[3] = { 0, 0, 0 }, n = 0, mean[3] = { 0, 0, 0 };
        for (int i = 0; i < 16; i++) if (!(punch && in[i].a < 128)) { mean[0] += in[i].r; mean[1] += in[i].g; mean[2] += in[i].b; n++; }
        if (n) for (int k = 0; k < 3; k++) mean[k] /= n;
        for (int i = 0; i < 16; i++) {
            if (punch && in[i].a < 128) continue;
            const int v[3] = { in[i].r - mean[0], in[i].g - mean[1], in[i].b - mean[2] };
            for (int k = 0; k < 3; k++) cov[k] += v[k] * v[axis];
        }
        uint8_t *a0 = &e0.r, *a1 = &e1.r;
        for (int k = 0; k < 3; k++) if (cov[k] < 0) { uint8_t t = a0[k]; a0[k] = a1[k]; a1[k] = t; }
    }
    uint16_t c0 = tx_to565(&e0), c1 = tx_to565(&e1);
    int three = punch && any_clear;
    if (three ? c0 > c1 : c0 < c1) { uint16_t t = c0; c0 = c1; c1 = t; }
    if (!three && c0 == c1) {                               /* one colour: index 0 everywhere */
        b[0] = (uint8_t)c0; b[1] = (uint8_t)(c0 >> 8); b[2] = (uint8_t)c1; b[3] = (uint8_t)(c1 >> 8);
        b[4] = b[5] = b[6] = b[7] = 0;
        return;
    }
    b[0] = (uint8_t)c0; b[1] = (uint8_t)(c0 >> 8); b[2] = (uint8_t)c1; b[3] = (uint8_t)(c1 >> 8);
    tx_px pal[4];
    tx_palette(c0, c1, 1, pal);                             /* the four colours as the decoder makes them */
    uint32_t ix = 0;
    for (int i = 0; i < 16; i++) {
        int best = 0, bestd = 1 << 30;
        if (three && in[i].a < 128) best = 3;
        else for (int k = 0; k < (three ? 3 : 4); k++) {
            int dr = in[i].r - pal[k].r, dg = in[i].g - pal[k].g, db = in[i].b - pal[k].b;
            int d = dr * dr + dg * dg + db * db;
            if (d < bestd) { bestd = d; best = k; }
        }
        ix |= (uint32_t)best << (2 * i);
    }
    b[4] = (uint8_t)ix; b[5] = (uint8_t)(ix >> 8); b[6] = (uint8_t)(ix >> 16); b[7] = (uint8_t)(ix >> 24);
}
static void tx_alpha5_dec(const uint8_t *b, tx_px out[16]) {
    uint8_t a[8] = { b[0], b[1] };
    if (a[0] > a[1]) for (int i = 0; i < 6; i++) a[2 + i] = (uint8_t)(((6 - i) * a[0] + (1 + i) * a[1]) / 7);
    else { for (int i = 0; i < 4; i++) a[2 + i] = (uint8_t)(((4 - i) * a[0] + (1 + i) * a[1]) / 5); a[6] = 0; a[7] = 255; }
    uint64_t bits = 0;
    for (int i = 0; i < 6; i++) bits |= (uint64_t)b[2 + i] << (8 * i);
    for (int i = 0; i < 16; i++) out[i].a = a[(bits >> (3 * i)) & 7];
}
static void tx_alpha5_enc(const tx_px in[16], uint8_t *b) {
    uint8_t lo = 255, hi = 0;
    for (int i = 0; i < 16; i++) { if (in[i].a < lo) lo = in[i].a; if (in[i].a > hi) hi = in[i].a; }
    b[0] = hi; b[1] = lo;                                   /* hi > lo: the 8-value mode; equal: every index 0 */
    uint64_t bits = 0;
    if (hi > lo) {
        uint8_t a[8] = { hi, lo };
        for (int i = 0; i < 6; i++) a[2 + i] = (uint8_t)(((6 - i) * hi + (1 + i) * lo) / 7);
        for (int i = 0; i < 16; i++) {
            int best = 0, bestd = 256;
            for (int k = 0; k < 8; k++) { int d = abs((int)in[i].a - a[k]); if (d < bestd) { bestd = d; best = k; } }
            bits |= (uint64_t)best << (3 * i);
        }
    }
    for (int i = 0; i < 6; i++) b[2 + i] = (uint8_t)(bits >> (8 * i));
}

/* Plain formats this filter reads and writes: bytes per pixel, else 0. */
static uint32_t tx_plain_unit(uint32_t f) {
    switch (f) {
    case 21: case 22: case 32: case 33: return 4;
    case 23: case 24: case 25: case 26: case 51: return 2;
    case 28: case 50: return 1;
    default: return 0;
    }
}
static int tx_dxt_kind(uint32_t f) {                        /* 1, 3 or 5 for DXT1, DXT2/3, DXT4/5; 0 otherwise */
    if (f == TX_FOURCC('D', 'X', 'T', '1')) return 1;
    if (f == TX_FOURCC('D', 'X', 'T', '2') || f == TX_FOURCC('D', 'X', 'T', '3')) return 3;
    if (f == TX_FOURCC('D', 'X', 'T', '4') || f == TX_FOURCC('D', 'X', 'T', '5')) return 5;
    return 0;
}
static void tx_pixel_get(uint32_t f, const uint8_t *s, tx_px *p) {
    uint16_t v = (uint16_t)(s[0] | (tx_plain_unit(f) > 1 ? s[1] << 8 : 0));
    switch (f) {
    case 21: case 22: p->b = s[0]; p->g = s[1]; p->r = s[2]; p->a = f == 21 ? s[3] : 255; break;
    case 32: case 33: p->r = s[0]; p->g = s[1]; p->b = s[2]; p->a = f == 32 ? s[3] : 255; break;
    case 23: tx_565(v, p); p->a = 255; break;
    case 24: case 25: p->r = (uint8_t)(((v >> 10) & 31) * 255 / 31); p->g = (uint8_t)(((v >> 5) & 31) * 255 / 31);
                      p->b = (uint8_t)((v & 31) * 255 / 31); p->a = f == 25 ? ((v & 0x8000) ? 255 : 0) : 255; break;
    case 26: p->r = (uint8_t)(((v >> 8) & 15) * 17); p->g = (uint8_t)(((v >> 4) & 15) * 17); p->b = (uint8_t)((v & 15) * 17);
             p->a = (uint8_t)((v >> 12) * 17); break;
    case 28: p->r = p->g = p->b = 0; p->a = s[0]; break;
    case 50: p->r = p->g = p->b = s[0]; p->a = 255; break;
    case 51: p->r = p->g = p->b = s[0]; p->a = s[1]; break;
    }
}
static void tx_pixel_put(uint32_t f, uint8_t *d, const tx_px *p) {
    uint16_t v = 0;
    switch (f) {
    case 21: case 22: d[0] = p->b; d[1] = p->g; d[2] = p->r; d[3] = f == 21 ? p->a : 255; return;
    case 32: case 33: d[0] = p->r; d[1] = p->g; d[2] = p->b; d[3] = f == 32 ? p->a : 255; return;
    case 28: d[0] = p->a; return;
    case 50: d[0] = p->r; return;
    case 51: d[0] = p->r; d[1] = p->a; return;
    case 23: v = tx_to565(p); break;
    case 24: case 25: v = (uint16_t)(((p->r * 31 + 127) / 255) << 10 | ((p->g * 31 + 127) / 255) << 5 | (p->b * 31 + 127) / 255);
                      if (f == 25 && p->a >= 128) v |= 0x8000; break;
    case 26: v = (uint16_t)((p->a + 8) / 17 << 12 | (p->r + 8) / 17 << 8 | (p->g + 8) / 17 << 4 | (p->b + 8) / 17); break;
    }
    d[0] = (uint8_t)v; d[1] = (uint8_t)(v >> 8);
}
/* A locked level (pitch, bits) into w*h RGBA pixels, and back. */
static void tx_level_read(uint32_t f, const uint8_t *bits, int32_t pitch, uint32_t w, uint32_t h, tx_px *out) {
    int kind = tx_dxt_kind(f);
    if (!kind) {
        uint32_t u = tx_plain_unit(f);
        for (uint32_t y = 0; y < h; y++) for (uint32_t x = 0; x < w; x++) tx_pixel_get(f, bits + (size_t)y * (uint32_t)pitch + (size_t)x * u, &out[(size_t)y * w + x]);
        return;
    }
    uint32_t bs = kind == 1 ? 8 : 16;
    for (uint32_t by = 0; by < (h + 3) / 4; by++)
        for (uint32_t bx = 0; bx < (w + 3) / 4; bx++) {
            const uint8_t *b = bits + (size_t)by * (uint32_t)pitch + (size_t)bx * bs;
            tx_px px[16];
            tx_color_block_dec(b + (kind == 1 ? 0 : 8), px, kind == 1);
            if (kind == 3) for (int i = 0; i < 16; i++) px[i].a = (uint8_t)(((b[i / 2] >> (4 * (i & 1))) & 15) * 17);
            if (kind == 5) tx_alpha5_dec(b, px);
            for (int i = 0; i < 16; i++) {
                uint32_t x = bx * 4 + (uint32_t)(i & 3), y = by * 4 + (uint32_t)(i >> 2);
                if (x < w && y < h) out[(size_t)y * w + x] = px[i];
            }
        }
}
static void tx_level_write(uint32_t f, uint8_t *bits, int32_t pitch, uint32_t w, uint32_t h, const tx_px *in) {
    int kind = tx_dxt_kind(f);
    if (!kind) {
        uint32_t u = tx_plain_unit(f);
        for (uint32_t y = 0; y < h; y++) for (uint32_t x = 0; x < w; x++) tx_pixel_put(f, bits + (size_t)y * (uint32_t)pitch + (size_t)x * u, &in[(size_t)y * w + x]);
        return;
    }
    uint32_t bs = kind == 1 ? 8 : 16;
    for (uint32_t by = 0; by < (h + 3) / 4; by++)
        for (uint32_t bx = 0; bx < (w + 3) / 4; bx++) {
            tx_px px[16];
            for (int i = 0; i < 16; i++) {                  /* a level under 4 texels repeats its edge into the block */
                uint32_t x = bx * 4 + (uint32_t)(i & 3), y = by * 4 + (uint32_t)(i >> 2);
                px[i] = in[(size_t)(y < h ? y : h - 1) * w + (x < w ? x : w - 1)];
            }
            uint8_t *b = bits + (size_t)by * (uint32_t)pitch + (size_t)bx * bs;
            if (kind == 1) { tx_color_block_enc(px, b, 1); continue; }
            if (kind == 3) for (int i = 0; i < 8; i++) b[i] = (uint8_t)((px[2 * i].a + 8) / 17 | ((px[2 * i + 1].a + 8) / 17) << 4);
            else tx_alpha5_enc(px, b);
            tx_color_block_enc(px, b + 8, 0);
        }
}
/* dst (dw x dh x dd) from src (sw x sh x sd): each texel the mean of the 2x2(x2) it covers, clamped at the edges. */
static void tx_box(const tx_px *s, uint32_t sw, uint32_t sh, uint32_t sd, tx_px *d, uint32_t dw, uint32_t dh, uint32_t dd) {
    for (uint32_t z = 0; z < dd; z++) for (uint32_t y = 0; y < dh; y++) for (uint32_t x = 0; x < dw; x++) {
        uint32_t sum[4] = { 0, 0, 0, 0 }, n = 0;
        for (uint32_t k = 0; k < (sd > 1 ? 2u : 1u); k++) for (uint32_t j = 0; j < (sh > 1 ? 2u : 1u); j++) for (uint32_t i = 0; i < (sw > 1 ? 2u : 1u); i++) {
            uint32_t sx = 2 * x + i, sy = 2 * y + j, sz = 2 * z + k;
            if (sx >= sw) sx = sw - 1;
            if (sy >= sh) sy = sh - 1;
            if (sz >= sd) sz = sd - 1;
            const tx_px *p = &s[((size_t)sz * sh + sy) * sw + sx];
            sum[0] += p->r; sum[1] += p->g; sum[2] += p->b; sum[3] += p->a; n++;
        }
        tx_px *o = &d[((size_t)z * dh + y) * dw + x];
        o->r = (uint8_t)((sum[0] + n / 2) / n); o->g = (uint8_t)((sum[1] + n / 2) / n); o->b = (uint8_t)((sum[2] + n / 2) / n); o->a = (uint8_t)((sum[3] + n / 2) / n);
    }
}

/* Lock one level (of one face) and return its pitch and bits; rtype 3 texture, 4 volume, 5 cube. */
static const uint8_t *tx_lock_level(CPU *c, uint64_t tex, int rtype, uint32_t face, uint32_t level, uint64_t lr, int readonly,
                                    int32_t *pitch, int32_t *slice) {
    uint64_t a[5]; int n;
    uint32_t flags = readonly ? 0x10u : 0u;                 /* D3DLOCK_READONLY */
    if (rtype == 5) { a[0] = face; a[1] = level; a[2] = lr; a[3] = 0; a[4] = flags; n = 5; }
    else { a[0] = level; a[1] = lr; a[2] = 0; a[3] = flags; n = 4; }
    if (tx_com(c, tex, 19, a, n) != DX_OK) return NULL;     /* LockRect, LockBox */
    const uint8_t *l = (const uint8_t *)void_guest64_mapped(lr, 24);
    if (!l) return NULL;
    *pitch = *(const int32_t *)l;
    *slice = rtype == 4 ? *(const int32_t *)(l + 4) : 0;
    return (const uint8_t *)(uintptr_t)*(const uint64_t *)(l + 8);   /* pBits, a guest address */
}
static void tx_unlock_level(CPU *c, uint64_t tex, int rtype, uint32_t face, uint32_t level) {
    uint64_t a[2] = { rtype == 5 ? face : level, level };
    tx_com(c, tex, 20, a, rtype == 5 ? 2 : 1);
}

static void d_FilterTexture(CPU *c) {
    uint64_t tex = A0(c);
    uint32_t src_level = (uint32_t)A2(c), filter = (uint32_t)A3(c);
    if (!tex) { c->rax = 0x8876086Cu; return; }             /* D3DERR_INVALIDCALL */
    if (src_level == TX_DEFAULT) src_level = 0;
    if ((filter & 0xFFFFu) == 1) { c->rax = DX_OK; return; }   /* D3DX_FILTER_NONE */
    int rtype = (int)(uint32_t)tx_com(c, tex, 10, NULL, 0);      /* GetType */
    uint32_t levels = (uint32_t)tx_com(c, tex, 13, NULL, 0);     /* GetLevelCount */
    if ((rtype != 3 && rtype != 4 && rtype != 5) || src_level >= levels) { c->rax = 0x8876086Cu; return; }
    uint64_t scratch = void_heap64_alloc(128, 1);
    const uint32_t *desc = scratch ? (const uint32_t *)void_guest64_mapped(scratch, 64) : NULL;
    if (!desc) { c->rax = DX_E_OUTOFMEMORY; return; }
    uint32_t dims[16][3], format = 0;                       /* each level's width, height, depth */
    for (uint32_t l = 0; l < levels && l < 16; l++) {
        uint64_t a[2] = { l, scratch };
        tx_com(c, tex, 17, a, 2);                           /* GetLevelDesc: D3DSURFACE_DESC, or D3DVOLUME_DESC */
        format = desc[0];
        if (rtype == 4) { dims[l][0] = desc[4]; dims[l][1] = desc[5]; dims[l][2] = desc[6]; }
        else { dims[l][0] = desc[6]; dims[l][1] = desc[7]; dims[l][2] = 1; }
    }
    static int logged;
    if (!tx_dxt_kind(format) && !tx_plain_unit(format)) {
        if (logged++ < 20) fprintf(stderr, "[d3dx] FilterTexture: format %u is not filtered\n", format);
        void_heap64_free(scratch);
        c->rax = DX_OK;
        return;
    }
    if (rtype == 4 && tx_dxt_kind(format)) {                /* compressed volumes would need per-slice blocks */
        if (logged++ < 20) fprintf(stderr, "[d3dx] FilterTexture: compressed volume format %u is not filtered\n", format);
        void_heap64_free(scratch);
        c->rax = DX_OK;
        return;
    }
    uint32_t hr = DX_OK;
    for (uint32_t face = 0; face < (rtype == 5 ? 6u : 1u) && hr == DX_OK; face++) {
        tx_px *cur = NULL;
        uint32_t cw = 0, ch = 0, cd = 0;
        for (uint32_t l = src_level; l < levels && l < 16; l++) {
            uint32_t w = dims[l][0] ? dims[l][0] : 1, h = dims[l][1] ? dims[l][1] : 1, d = dims[l][2] ? dims[l][2] : 1;
            int32_t pitch = 0, slice = 0;
            if (l == src_level) {                           /* read the source level */
                const uint8_t *bits = tx_lock_level(c, tex, rtype, face, l, scratch + 64, 1, &pitch, &slice);
                cur = bits ? (tx_px *)malloc((size_t)w * h * d * sizeof *cur) : NULL;
                if (!cur) {
                    if (bits) tx_unlock_level(c, tex, rtype, face, l);
                    if (logged++ < 20) fprintf(stderr, "[d3dx] FilterTexture: level %u of a %ux%u texture (format %u) cannot be read\n", l, w, h, format);
                    break;
                }
                const uint8_t *mapped = (const uint8_t *)void_guest64_mapped((uint64_t)(uintptr_t)bits, (uint64_t)(slice ? (uint32_t)slice * d : (uint32_t)pitch * tx_rows(format, h)));
                for (uint32_t z = 0; mapped && z < d; z++)
                    tx_level_read(format, mapped + (size_t)z * (uint32_t)slice, pitch, w, h, cur + (size_t)z * w * h);
                tx_unlock_level(c, tex, rtype, face, l);
                cw = w; ch = h; cd = d;
                continue;
            }
            tx_px *next = (tx_px *)malloc((size_t)w * h * d * sizeof *next);
            if (!next) { hr = DX_E_OUTOFMEMORY; break; }
            tx_box(cur, cw, ch, cd, next, w, h, d);
            free(cur); cur = next; cw = w; ch = h; cd = d;
            uint8_t *bits = (uint8_t *)tx_lock_level(c, tex, rtype, face, l, scratch + 64, 0, &pitch, &slice);
            uint8_t *mapped = bits ? (uint8_t *)void_guest64_mapped((uint64_t)(uintptr_t)bits, (uint64_t)(slice ? (uint32_t)slice * d : (uint32_t)pitch * tx_rows(format, h))) : NULL;
            if (!mapped) {
                if (bits) tx_unlock_level(c, tex, rtype, face, l);
                if (logged++ < 20) fprintf(stderr, "[d3dx] FilterTexture: level %u of a %ux%u texture (format %u) cannot be written\n", l, w, h, format);
                break;
            }
            for (uint32_t z = 0; z < d; z++) tx_level_write(format, mapped + (size_t)z * (uint32_t)slice, pitch, w, h, cur + (size_t)z * w * h);
            tx_unlock_level(c, tex, rtype, face, l);
        }
        free(cur);
    }
    void_heap64_free(scratch);
    c->rax = hr;
}

/* D3DXLoadSurfaceFromSurface(dst, dstPalette, dstRect, src, srcPalette, srcRect, filter, colorKey): copies a rectangle
 * between surfaces, scaling with nearest sampling. Same-format surfaces and the 32-bit ARGB/XRGB pair are copied here;
 * anything else goes to StretchRect on the surface's device. */
typedef struct { int32_t l, t, r, b; } tx_rect;
static int tx_surface_desc(CPU *c, uint64_t surf, uint32_t *format, uint32_t *w, uint32_t *h, uint64_t scratch) {
    if (tx_com(c, surf, 12, &scratch, 1) != DX_OK) return 0;                      /* GetDesc */
    const uint32_t *d = (const uint32_t *)void_guest64_mapped(scratch, 32);
    if (!d) return 0;
    *format = d[0]; *w = d[6]; *h = d[7];
    return 1;
}
static int tx_rect_in(uint64_t va, uint32_t w, uint32_t h, tx_rect *out) {
    const tx_rect *r = va ? (const tx_rect *)void_guest64_mapped(va, 16) : NULL;
    if (!r) { out->l = 0; out->t = 0; out->r = (int32_t)w; out->b = (int32_t)h; return 1; }
    *out = *r;
    return out->l >= 0 && out->t >= 0 && out->r > out->l && out->b > out->t && (uint32_t)out->r <= w && (uint32_t)out->b <= h;
}
static uint32_t tx_stretch_fallback(CPU *c, uint64_t dst, uint64_t dst_rect, uint64_t src, uint64_t src_rect, uint32_t filter, uint64_t scratch) {
    uint64_t *dev = (uint64_t *)void_guest64_mapped(scratch, 8);
    if (!dev) return 0x8876086Cu;
    *dev = 0;
    if (tx_com(c, src, 3, &scratch, 1) != DX_OK || !*dev) return 0x8876086Cu;     /* GetDevice */
    uint64_t device = *dev;
    uint64_t a[5] = { src, src_rect, dst, dst_rect, filter == 1 ? 0u : filter == 2 ? 1u : 2u };   /* NONE, POINT, LINEAR */
    uint32_t hr = (uint32_t)tx_com(c, device, 34, a, 5);                          /* StretchRect */
    tx_com(c, device, 2, NULL, 0);                                                /* Release */
    return hr;
}
static void d_LoadSurfaceFromSurface(CPU *c) {
    uint64_t dst = A0(c), dst_rect_va = A2(c), src = A3(c), src_rect_va = dx_stack(c, 5);
    uint32_t filter = (uint32_t)dx_stack(c, 6);
    uint64_t scratch = void_heap64_alloc(64, 1);
    uint32_t df = 0, dw = 0, dh = 0, sf = 0, sw = 0, sh = 0, hr = 0x8876086Cu;    /* D3DERR_INVALIDCALL */
    tx_rect dr, sr;
    if (!scratch || !dst || !src || !tx_surface_desc(c, dst, &df, &dw, &dh, scratch) ||
        !tx_surface_desc(c, src, &sf, &sw, &sh, scratch) ||
        !tx_rect_in(dst_rect_va, dw, dh, &dr) || !tx_rect_in(src_rect_va, sw, sh, &sr)) {
        if (scratch) void_heap64_free(scratch);
        c->rax = hr;
        return;
    }
    int dblk, sblk;
    uint32_t dunit = tx_format_unit(df, &dblk), sunit = tx_format_unit(sf, &sblk);
    int argb_pair = (df == 21 || df == 22) && (sf == 21 || sf == 22);
    int simple = !dblk && !sblk && dunit && dunit == sunit && (df == sf || argb_pair);
    if (simple) {
        uint64_t lr_d = scratch + 32, lr_s = scratch + 48;                        /* two D3DLOCKED_RECTs, 16 bytes each */
        uint64_t dla[3] = { lr_d, dst_rect_va, 0 }, sla[3] = { lr_s, src_rect_va, 0x10 };   /* D3DLOCK_READONLY */
        if (tx_com(c, dst, 13, dla, 3) == DX_OK) {
            if (tx_com(c, src, 13, sla, 3) == DX_OK) {
                const uint8_t *ld = (const uint8_t *)void_guest64_mapped(lr_d, 16), *ls = (const uint8_t *)void_guest64_mapped(lr_s, 16);
                int32_t dp = ld ? *(const int32_t *)ld : 0, sp = ls ? *(const int32_t *)ls : 0;
                uint32_t cw = (uint32_t)(dr.r - dr.l), ch = (uint32_t)(dr.b - dr.t), cs = (uint32_t)(sr.r - sr.l), cr = (uint32_t)(sr.b - sr.t);
                uint8_t *db = dp > 0 ? (uint8_t *)void_guest64_mapped(*(const uint64_t *)(ld + 8), (uint64_t)dp * ch) : NULL;
                const uint8_t *sb = sp > 0 ? (const uint8_t *)void_guest64_mapped(*(const uint64_t *)(ls + 8), (uint64_t)sp * cr) : NULL;
                if (db && sb) {
                    for (uint32_t y = 0; y < ch; y++) {
                        const uint8_t *srow = sb + (uint64_t)sp * ((uint64_t)y * cr / ch);
                        uint8_t *drow = db + (uint64_t)dp * y;
                        if (cw == cs && ch == cr) memcpy(drow, srow, (size_t)cw * dunit);
                        else for (uint32_t x = 0; x < cw; x++) memcpy(drow + (size_t)x * dunit, srow + (size_t)((uint64_t)x * cs / cw) * dunit, dunit);
                        if (df == 21 && sf == 22) for (uint32_t x = 0; x < cw; x++) drow[(size_t)x * 4 + 3] = 0xFF;
                    }
                    hr = DX_OK;
                }
                tx_com(c, src, 14, NULL, 0);
            }
            tx_com(c, dst, 14, NULL, 0);
        }
    }
    if (hr != DX_OK) hr = tx_stretch_fallback(c, dst, dst_rect_va, src, src_rect_va, filter, scratch);
    void_heap64_free(scratch);
    c->rax = hr;
}

/* ---- D3DXSaveTextureToFileInMemory(ppBuffer, format, texture, palette) ----
 * DDS keeps every level (and every face of a cube) in the texture's own format, so the host's DDS loader reads it back;
 * BMP and TGA take level 0 of a 32-bit ARGB/XRGB texture. Other formats (JPG, PNG, ...) are refused with a log line.
 * Each level is read through its surface: locked when it can be, else copied out with GetRenderTargetData. */
typedef struct { uint8_t *d; size_t n, cap; } tx_bytes;
static int tx_put(tx_bytes *b, const void *p, size_t n) {
    if (b->n + n > b->cap) {
        size_t cap = b->cap ? b->cap * 2 : 4096;
        while (cap < b->n + n) cap *= 2;
        uint8_t *d = (uint8_t *)realloc(b->d, cap);
        if (!d) return 0;
        b->d = d; b->cap = cap;
    }
    memcpy(b->d + b->n, p, n);
    b->n += n;
    return 1;
}
static int tx_put32(tx_bytes *b, uint32_t v) { return tx_put(b, &v, 4); }

/* The pixel rows of one surface, tightly packed (pitch = tx_pitch), appended to `out`. scratch: 64 guest bytes. */
static int tx_read_surface(CPU *c, uint64_t surf, uint32_t format, uint32_t w, uint32_t h, uint64_t scratch, tx_bytes *out) {
    uint64_t lr = scratch + 48, copy = 0;
    uint64_t la[3] = { lr, 0, 0x10 };                                             /* D3DLOCK_READONLY */
    uint64_t target = surf;
    if (tx_com(c, surf, 13, la, 3) != DX_OK) {                                    /* a render target: copy it out first */
        uint64_t *pdev = (uint64_t *)void_guest64_mapped(scratch + 8, 8), *pcopy = (uint64_t *)void_guest64_mapped(scratch, 8);
        if (!pdev || !pcopy) return 0;
        *pdev = 0; *pcopy = 0;
        uint64_t ga = scratch + 8;
        if (tx_com(c, surf, 3, &ga, 1) != DX_OK || !*pdev) return 0;              /* GetDevice */
        uint64_t device = *pdev;
        uint64_t ca[6] = { w, h, format, 2 /* D3DPOOL_SYSTEMMEM */, scratch, 0 };
        uint32_t hr = (uint32_t)tx_com(c, device, 36, ca, 6);                     /* CreateOffscreenPlainSurface */
        copy = *pcopy;
        if (hr == DX_OK && copy) { uint64_t ra[2] = { surf, copy }; hr = (uint32_t)tx_com(c, device, 32, ra, 2); }   /* GetRenderTargetData */
        tx_com(c, device, 2, NULL, 0);
        if (hr != DX_OK || !copy || tx_com(c, copy, 13, la, 3) != DX_OK) {
            fprintf(stderr, "[d3dx] SaveTexture: cannot read a %ux%u surface of format %u (0x%08x)\n", w, h, format, hr);
            if (copy) tx_com(c, copy, 2, NULL, 0);
            return 0;
        }
        target = copy;
    }
    const uint8_t *l = (const uint8_t *)void_guest64_mapped(lr, 16);
    int32_t pitch = l ? *(const int32_t *)l : 0;
    uint32_t row = tx_pitch(format, w), rows = tx_rows(format, h);
    const uint8_t *bits = pitch > 0 ? (const uint8_t *)void_guest64_mapped(*(const uint64_t *)(l + 8), (uint64_t)pitch * rows) : NULL;
    int ok = bits != NULL && (uint32_t)pitch >= row;
    for (uint32_t r = 0; ok && r < rows; r++) ok = tx_put(out, bits + (uint64_t)r * (uint32_t)pitch, row);
    tx_com(c, target, 14, NULL, 0);                                               /* UnlockRect */
    if (copy) tx_com(c, copy, 2, NULL, 0);
    return ok;
}

/* DDS_PIXELFORMAT for a D3DFORMAT: masks for the plain formats, else the format number as its FourCC (as D3DX does). */
static void tx_dds_pixel_format(uint32_t f, uint32_t pf[8]) {
    static const struct { uint32_t f, flags, bits, r, g, b, a; } m[] = {
        {21, 0x41, 32, 0xFF0000, 0xFF00, 0xFF, 0xFF000000}, {22, 0x40, 32, 0xFF0000, 0xFF00, 0xFF, 0},
        {32, 0x41, 32, 0xFF, 0xFF00, 0xFF0000, 0xFF000000}, {33, 0x40, 32, 0xFF, 0xFF00, 0xFF0000, 0},
        {35, 0x41, 32, 0x3FF00000, 0xFFC00, 0x3FF, 0xC0000000}, {31, 0x41, 32, 0x3FF, 0xFFC00, 0x3FF00000, 0xC0000000},
        {34, 0x40, 32, 0xFFFF, 0xFFFF0000, 0, 0}, {20, 0x40, 24, 0xFF0000, 0xFF00, 0xFF, 0},
        {23, 0x40, 16, 0xF800, 0x7E0, 0x1F, 0}, {24, 0x40, 16, 0x7C00, 0x3E0, 0x1F, 0},
        {25, 0x41, 16, 0x7C00, 0x3E0, 0x1F, 0x8000}, {26, 0x41, 16, 0xF00, 0xF0, 0xF, 0xF000},
        {28, 0x02, 8, 0, 0, 0, 0xFF}, {50, 0x20000, 8, 0xFF, 0, 0, 0}, {51, 0x20001, 16, 0xFF, 0, 0, 0xFF00},
        {81, 0x20000, 16, 0xFFFF, 0, 0, 0}, {60, 0x80000, 16, 0xFF, 0xFF00, 0, 0},
    };
    memset(pf, 0, 32);
    pf[0] = 32;
    for (size_t i = 0; i < sizeof m / sizeof *m; i++)
        if (m[i].f == f) { pf[1] = m[i].flags; pf[3] = m[i].bits; pf[4] = m[i].r; pf[5] = m[i].g; pf[6] = m[i].b; pf[7] = m[i].a; return; }
    pf[1] = 0x4; pf[2] = f;                                                       /* DDPF_FOURCC */
}

static void d_SaveTextureToFileInMemory(CPU *c) {
    uint64_t out_va = A0(c), tex = A2(c);
    uint32_t file_format = (uint32_t)A1(c);
    uint64_t *pout = (uint64_t *)void_guest64_mapped(out_va, 8);
    uint64_t scratch = void_heap64_alloc(64, 1);
    uint32_t hr = 0x8876086Cu;                                                    /* D3DERR_INVALIDCALL */
    tx_bytes b = {0};
    if (!pout || !tex || !scratch) goto end;
    uint32_t rtype = (uint32_t)tx_com(c, tex, 10, NULL, 0);                       /* GetType: 3 texture, 5 cube */
    uint32_t levels = (uint32_t)tx_com(c, tex, 13, NULL, 0);                      /* GetLevelCount */
    if ((rtype != 3 && rtype != 5) || !levels) { fprintf(stderr, "[d3dx] SaveTexture: resource type %u not supported\n", rtype); goto end; }
    uint64_t da[2] = { 0, scratch + 16 };
    if (tx_com(c, tex, 17, da, 2) != DX_OK) goto end;                             /* GetLevelDesc(0) */
    const uint32_t *desc = (const uint32_t *)void_guest64_mapped(scratch + 16, 32);
    if (!desc) goto end;
    uint32_t format = desc[0], width = desc[6], height = desc[7];
    int blk;
    if (!tx_format_unit(format, &blk)) { fprintf(stderr, "[d3dx] SaveTexture: format %u not supported\n", format); goto end; }
    int faces = rtype == 5 ? 6 : 1;
    if (file_format == 4) {                                                       /* D3DXIFF_DDS */
        uint32_t pf[8], hdr[31];
        tx_dds_pixel_format(format, pf);
        memset(hdr, 0, sizeof hdr);
        hdr[0] = 124;
        hdr[1] = 0x1007 | (levels > 1 ? 0x20000 : 0) | (blk ? 0x80000 : 0x8);    /* CAPS HEIGHT WIDTH PIXELFORMAT, MIPMAPCOUNT, LINEARSIZE or PITCH */
        hdr[2] = height; hdr[3] = width;
        hdr[4] = blk ? tx_pitch(format, width) * tx_rows(format, height) : tx_pitch(format, width);
        hdr[6] = levels;
        memcpy(hdr + 18, pf, 32);
        hdr[26] = 0x1000 | (levels > 1 || faces > 1 ? 0x8 : 0) | (levels > 1 ? 0x400000 : 0);   /* caps */
        hdr[27] = faces > 1 ? 0xFE00 : 0;                                         /* CUBEMAP and all six faces */
        if (!tx_put(&b, "DDS ", 4) || !tx_put(&b, hdr, sizeof hdr)) goto end;
        for (int face = 0; face < faces; face++)
            for (uint32_t l = 0; l < levels; l++) {
                uint64_t *ps = (uint64_t *)void_guest64_mapped(scratch + 40, 8);
                *ps = 0;
                uint64_t sa[3] = { (uint64_t)face, l, scratch + 40 };
                uint32_t r = faces > 1 ? (uint32_t)tx_com(c, tex, 18, sa, 3) : (uint32_t)tx_com(c, tex, 18, sa + 1, 2);   /* Get(CubeMap)SurfaceLevel */
                uint64_t surf = *ps;
                uint32_t lw = width >> l ? width >> l : 1, lh = height >> l ? height >> l : 1;
                int ok = r == DX_OK && surf && tx_read_surface(c, surf, format, lw, lh, scratch, &b);
                if (surf) tx_com(c, surf, 2, NULL, 0);
                if (!ok) goto end;
            }
    } else if ((file_format == 0 || file_format == 2) && (format == 21 || format == 22)) {   /* BMP, TGA of level 0 */
        tx_bytes px = {0};
        uint64_t *ps = (uint64_t *)void_guest64_mapped(scratch + 40, 8);
        *ps = 0;
        uint64_t sa[2] = { 0, scratch + 40 };
        uint64_t surf = tx_com(c, tex, 18, sa, 2) == DX_OK ? *ps : 0;
        int ok = surf && tx_read_surface(c, surf, format, width, height, scratch, &px);
        if (surf) tx_com(c, surf, 2, NULL, 0);
        if (ok && format == 22) for (size_t i = 3; i < px.n; i += 4) px.d[i] = 0xFF;
        uint32_t row = width * 4;
        if (ok && file_format == 0) {                                             /* bottom-up 32-bit BI_RGB */
            uint32_t size = 54 + row * height;
            ok = tx_put(&b, "BM", 2) && tx_put32(&b, size) && tx_put32(&b, 0) && tx_put32(&b, 54) && tx_put32(&b, 40) &&
                 tx_put32(&b, width) && tx_put32(&b, height) && tx_put32(&b, 1 | 32u << 16) && tx_put32(&b, 0) &&
                 tx_put32(&b, row * height) && tx_put32(&b, 2835) && tx_put32(&b, 2835) && tx_put32(&b, 0) && tx_put32(&b, 0);
            for (uint32_t y = height; ok && y-- > 0;) ok = tx_put(&b, px.d + (size_t)y * row, row);
        } else if (ok) {                                                          /* uncompressed true colour, top-left origin */
            uint8_t h[18] = {0};
            h[2] = 2; h[12] = (uint8_t)width; h[13] = (uint8_t)(width >> 8); h[14] = (uint8_t)height; h[15] = (uint8_t)(height >> 8);
            h[16] = 32; h[17] = 0x28;
            ok = tx_put(&b, h, sizeof h) && tx_put(&b, px.d, px.n);
        }
        free(px.d);
        if (!ok) goto end;
    } else {
        fprintf(stderr, "[d3dx] SaveTextureToFileInMemory: file format %u of texture format %u not supported\n", file_format, format);
        goto end;
    }
    uint64_t buf = make_buffer((uint32_t)b.n);
    const uint64_t *o = buf ? (const uint64_t *)void_guest64_mapped(buf, 24) : NULL;
    dx_buffer *db = o ? (dx_buffer *)(uintptr_t)o[2] : NULL;
    uint8_t *dst = db ? (uint8_t *)void_guest64_mapped(db->data, b.n ? b.n : 1) : NULL;
    if (!dst) { hr = DX_E_OUTOFMEMORY; goto end; }
    memcpy(dst, b.d, b.n);
    *pout = buf;
    hr = DX_OK;
end:
    free(b.d);
    if (scratch) void_heap64_free(scratch);
    c->rax = hr;
}

void void_d3dx64_register(void) {
    static const struct { const char *name; void_shim64_fn fn; } t[] = {
        {"D3DXCreateBuffer", d_CreateBuffer}, {"D3DXCreateFontA", d_CreateFont}, {"D3DXCreateFontW", d_CreateFont},
        {"D3DXCreateSprite", d_CreateSprite}, {"D3DXGetFVFVertexSize", d_GetFVFVertexSize},
        {"D3DXGetShaderSize", d_GetShaderSize}, {"D3DXVec3Normalize", d_Vec3Normalize},
        {"D3DXMatrixOrthoOffCenterLH", d_MatrixOrthoOffCenterLH}, {"D3DXCreateEffectPool", d_CreateEffectPool},
        {"D3DXGetImageInfoFromFileInMemory", d_GetImageInfoFromFileInMemory}, {"D3DXGetImageInfoFromFileA", d_GetImageInfoFromFileA},
        {"D3DXCreateTextureFromFileInMemoryEx", d_CreateTextureFromFileInMemoryEx},
        {"D3DXCreateCubeTextureFromFileInMemoryEx", d_CreateCubeTextureFromFileInMemoryEx},
        {"D3DXCreateTextureFromFileExA", d_CreateTextureFromFileExA}, {"D3DXCreateCubeTextureFromFileExA", d_CreateCubeTextureFromFileExA},
        {"D3DXFilterTexture", d_FilterTexture}, {"D3DXLoadSurfaceFromSurface", d_LoadSurfaceFromSurface},
        {"D3DXSaveTextureToFileInMemory", d_SaveTextureToFileInMemory},
    };
    (void)dx_float_bits; (void)g_dx_free_state;
    for (size_t i = 0; i < sizeof t / sizeof *t; i++) void_shim64_register("d3dx9_39.dll", t[i].name, t[i].fn);
}
