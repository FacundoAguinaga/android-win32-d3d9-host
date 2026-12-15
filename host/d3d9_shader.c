/* D3D9 shaders through MojoShader (zlib, revision
 * cf2661bcb55d9a8732e86f79922592d7efdf5383, with marked local PS1.x extensions; built with
 * MOJOSHADER_FLIP_RENDERTARGET and MOJOSHADER_DEPTH_CLIPPING).
 *
 * The generated GLSL ES is upgraded to 3.10 and post-processed here:
 *   - vertex: D3D9's half-pixel rasterization offset (vpHalfPixel), applied
 *     after MojoShader's render-target flip;
 *   - pixel: the fixed-function alpha test (GLES has none) as a uniform test
 *     before every return from main.
 * D3DCOLOR inputs are swizzled by MojoShader itself (MOJOSHADER_swizzle), so a
 * vertex shader is compiled per BGRA-input mask. */
#include "d3d9_internal.h"
#include "d3d9_thread.inc"
#include <ctype.h>
#include <dirent.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/* Operand counts from MojoShader's instruction table; SM1 has no length field. */
static const int8_t sm1_operands[] = {
     0,  2,  3,  3,  4,  3,  2,  2,  3,  3,  3,  3,  3,  3,  2,  2, /* 0..15 */
     2,  3,  4,  2,  3,  3,  3,  3,  3,  1,  2,  2,  0,  0,  1,  2, /* 16..31 */
     3,  3,  4,  2,  2,  4,  1,  0,  1,  2,  0,  0,  0,  2,  2,  2, /* 32..47 */
     5, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, /* 48..63 */
     1,  1,  1,  2,  2,  2,  2,  2,  2,  2,  2, -1,  3,  2,  2,  2, /* 64..79 */
     4,  5,  2,  2,  2,  2,  2,  1,  4,  3,  4,  2,  2,  5,  3,  3, /* 80..95 */
     1,
};

#ifdef VOID_D3D9_HOST64
#define GUEST_VA_END (~0ull >> 1)
#else
#define GUEST_VA_END 0x100000000ull
#endif

uint32_t d3d_shader_bytecode_size(gva_t va)
{
    if (!va || (va & 3) || !void_vm_readable(va, 4)) return 0;
    uint32_t version = MEM32(va), type = version >> 16;
    uint32_t major = (version >> 8) & 255, minor = version & 255;
    if ((type != 0xFFFF && type != 0xFFFE) || major < 1 || major > 3 || (major == 1 && minor > 4)) return 0;
    /* shortcut: cap shader blobs at 4 MiB, raise only for a verified larger input. */
    const uint32_t limit = 1u << 20;
    for (uint32_t offset = 1; offset < limit;) {
        uint64_t address = (uint64_t)va + 4ull * offset;
        if (address + 4 > GUEST_VA_END || !void_vm_readable((gva_t)address, 4)) return 0;
        uint32_t token = MEM32((gva_t)address);
        if (token == 0x0000FFFFu) return 4 * (offset + 1);
        if (token & 0x80000000u) return 0;
        uint32_t opcode = token & 0xFFFF;
        uint32_t operands;
        if (opcode == 0xFFFE) operands = (token >> 16) & 0x7FFF;
        else if (token == 0x0000FFFDu) {
            if (type != 0xFFFF || major != 1 || minor != 4) return 0;
            operands = 0;
        } else {
            if (opcode >= sizeof sm1_operands / sizeof sm1_operands[0] || sm1_operands[opcode] < 0) return 0;
            uint32_t minimum = (uint32_t)sm1_operands[opcode];
            if (major == 1) {
                if (token & 0x1F000000u) return 0;
                operands = ((opcode == 64 || opcode == 66) && type == 0xFFFF && minor == 4) ? 2 : minimum;
            } else {
                if (opcode == 64) minimum = 2;
                if (opcode == 66) minimum = 3;
                if (opcode == 37 && major >= 3) minimum = 2; /* SINCOS drops two constants in SM3. */
                if (token & 0x10000000u) { if (major < 3) return 0; ++minimum; }
                operands = (token >> 24) & 15;
                if (operands < minimum) return 0;
            }
        }
        uint32_t words = 1 + operands;
        if (words > limit - offset || address + 4ull * words > GUEST_VA_END ||
            !void_vm_readable((gva_t)address, 4 * words)) return 0;
        offset += words;
    }
    return 0;
}

static void_com_class shader_class_vs, shader_class_ps;
static void forget_shader(d3d_shader *shader);
static void prelink_created(d3d_shader *s);
static void prelink_forget(d3d_shader *s);

/* Programs, GL shaders and the prelink tables live on the render thread; a
 * shader is created by the game's (MojoShader there) and handed over. */
static void run_shader_destroy(void *args)
{
    d3d_shader *s = *(d3d_shader **)args;
    prelink_forget(s);
    forget_shader(s);
    if (s->gl_plain) glDeleteShader(s->gl_plain);
    if (s->parse) MOJOSHADER_freeParseData(s->parse);
    free(s->bytecode);
    free(s->parse_code);
    free(s->source);
    free(s);
}

static void shader_destroy(void_com_object *o)
{
    d3d_shader *s = (d3d_shader *)o;
    d3d_rt_call(run_shader_destroy, &s, sizeof s);
}

static void run_shader_created(void *args) { prelink_created(*(d3d_shader **)args); }

/* Insert `text` before the first occurrence of `anchor` (or append). */
static char *insert_before(const char *src, const char *anchor, const char *text)
{
    const char *at = strstr(src, anchor);
    size_t head = at ? (size_t)(at - src) : strlen(src), len = strlen(src), n = strlen(text);
    char *out = (char *)malloc(len + n + 1);
    memcpy(out, src, head);
    memcpy(out + head, text, n);
    strcpy(out + head + n, src + head);
    return out;
}

/* MojoShader's GLSL ES for ps_1_x reads texture coordinates through globals
 * initialized from io_ varyings it never declares (`vec4 ps_t0 = io_5_0;`),
 * and GLSL ES wants constant global initializers. Declare every io_ varying
 * the source uses and move such initializers to the start of main. */
static char *fix_pixel_varyings(const char *src)
{
    char decls[2048] = "", moved[2048] = "";
    size_t dn = 0, mn = 0;
    for (const char *p = strstr(src, "io_"); p; p = strstr(p + 3, "io_")) {
        if (p > src && (isalnum((unsigned char)p[-1]) || p[-1] == '_')) continue;
        unsigned u, i;
        if (sscanf(p, "io_%u_%u", &u, &i) != 2) continue;
        char decl[48];
        snprintf(decl, sizeof decl, "in highp vec4 io_%u_%u;", u, i);
        if (strstr(src, decl) || strstr(decls, decl)) continue;
        dn += (size_t)snprintf(decls + dn, sizeof decls - dn, "%s\n", decl);
    }
    size_t len = strlen(src);
    char *body = (char *)malloc(len + 1), *w = body;
    for (const char *line = src; *line;) {
        const char *end = strchr(line, '\n');
        size_t n = end ? (size_t)(end - line + 1) : strlen(line);
        char name[32];
        unsigned u, i;
        if (!strncmp(line, "vec4 ps_", 8) && sscanf(line, "vec4 %31[a-z_0-9] = io_%u_%u;", name, &u, &i) == 3) {
            w += sprintf(w, "vec4 %s;\n", name);
            mn += (size_t)snprintf(moved + mn, sizeof moved - mn, "\t%s = io_%u_%u;\n", name, u, i);
        } else {
            memcpy(w, line, n);
            w += n;
        }
        line += n;
    }
    *w = 0;
    if (!dn && !mn) return body;
    char *with_decls = insert_before(body, "void main()", decls);
    free(body);
    if (!mn) return with_decls;
    const char *mainp = strstr(with_decls, "void main()");
    const char *brace = mainp ? strchr(mainp, '{') : NULL;
    if (!brace) return with_decls;
    size_t at = (size_t)(brace + 1 - with_decls);
    char *out = (char *)malloc(strlen(with_decls) + mn + 2);
    memcpy(out, with_decls, at);
    out[at] = '\n';
    memcpy(out + at + 1, moved, mn);
    strcpy(out + at + 1 + mn, with_decls + at);
    free(with_decls);
    return out;
}

static char *patch_shader(const char *src, int pixel);

/* The colour reads MojoShader emits: texture2D, texture2DProj, texture2DLod, textureCube, ...
 * (not textureSize or textureGather). */
static int srgb_read_call(const char *name, size_t n)
{
    static const char *const shapes[] = { "", "2D", "Cube", "3D", "2DRect" }, *const kinds[] = { "", "Proj" },
        *const levels[] = { "", "Lod", "Grad" };
    if (n < 7 || strncmp(name, "texture", 7)) return 0;
    for (int s = 0; s < 5; ++s) for (int k = 0; k < 2; ++k) for (int l = 0; l < 3; ++l) {
        char full[32];
        snprintf(full, sizeof full, "texture%s%s%s", shapes[s], kinds[k], levels[l]);
        if (strlen(full) == n && !strncmp(name, full, n)) return 1;
    }
    return 0;
}

/* D3DSAMP_SRGBTEXTURE: every colour read of pixel sampler n becomes void_srgb(read, 1 << n), which
 * linearizes it when the draw's vpSrgb has bit n (d3d9_gl.c srgb_mask), and colour output 0 gets
 * void_srgb_write (patch_shader) for bit 16. The helper follows the default precision lines. */
static char *fix_srgb_reads(const char *src)
{
    size_t len = strlen(src), calls = 0;
    for (const char *p = strstr(src, "(ps_s"); p; p = strstr(p + 1, "(ps_s")) ++calls;
    char *body = (char *)malloc(len + calls * 24 + 1), *w = body;
    for (const char *p = src; *p;) {
        if (*p == 't' && (p == src || !(isalnum((unsigned char)p[-1]) || p[-1] == '_'))) {
            const char *q = p;
            while (isalnum((unsigned char)*q) || *q == '_') ++q;
            unsigned n = 0;
            int used = 0, read = *q == '(' && srgb_read_call(p, (size_t)(q - p)) &&
                sscanf(q + 1, "ps_s%u%n", &n, &used) == 1 && n < 16 && q[1 + used] == ',';
            if (read) {
                /* A depth comparison returns a float, never a colour. */
                char shadow[48];
                snprintf(shadow, sizeof shadow, "sampler2DShadow ps_s%u;", n);
                read = !strstr(src, shadow);
            }
            if (read) {
                const char *e = q;
                for (int depth = 0; *e; ++e) if (*e == '(') ++depth; else if (*e == ')' && --depth == 0) break;
                if (*e == ')') {
                    w += sprintf(w, "void_srgb(");
                    memcpy(w, p, (size_t)(e - p + 1));
                    w += e - p + 1;
                    w += sprintf(w, ", %u)", 1u << n);
                    p = e + 1;
                    continue;
                }
            }
            memcpy(w, p, (size_t)(q - p));
            w += q - p;
            p = q;
            continue;
        }
        *w++ = *p++;
    }
    *w = 0;
    const char *helper =
        "uniform highp int vpSrgb;\n"
        "vec4 void_srgb(vec4 c, highp int bit) {\n"
        "\tif ((vpSrgb & bit) == 0) return c;\n"
        "\treturn vec4(mix(pow((c.rgb + 0.055) * (1.0 / 1.055), vec3(2.4)), c.rgb * (1.0 / 12.92),\n"
        "\t\tvec3(lessThanEqual(c.rgb, vec3(0.04045)))), c.a);\n}\n";
    /* After the preamble: #version, #define and #extension lines and the default precisions. */
    const char *at = body;
    while (*at == '#' || !strncmp(at, "precision ", 10) || *at == '\n') {
        const char *end = strchr(at, '\n');
        if (!end) break;
        at = end + 1;
    }
    if (at == body || !*at) { free(body); return strdup(src); }
    size_t head = (size_t)(at - body);
    char *out = (char *)malloc(strlen(body) + strlen(helper) + 1);
    memcpy(out, body, head);
    strcpy(out + head, helper);
    strcpy(out + head + strlen(helper), body + head);
    free(body);
    return out;
}

static int alpha_test_mode(const uint32_t *rs)
{
    uint32_t func = rs[25], ref = rs[24] & 255u;
    /* Our clamped 8-bit alpha makes GEQUAL/0 and LEQUAL/255 pass for every finite output. */
    if (!rs[15] || func == 8 || (func == 7 && ref == 0) || (func == 4 && ref == 255)) return 0;
    return func >= 1 && func <= 7 ? (int)func : 9;
}

static char *alpha_test_source(const char *src, int mode)
{
    if (mode < 0 || mode > 7) return strdup(src);
    const char *begin = strstr(src, "uniform int vpAlphaFunc;\nuniform float vpAlphaRef;\nvoid void_alpha_test() {\n");
    const char *end_text = "\tif (!pass) discard;\n}\n";
    const char *end = begin ? strstr(begin, end_text) : NULL;
    if (!end) return strdup(src);
    end += strlen(end_text);
    char helper[512] = "";
    if (mode) {
        static const char *const compare[] = { "", "false", "a < vpAlphaRef", "a == vpAlphaRef",
            "a <= vpAlphaRef", "a > vpAlphaRef", "a != vpAlphaRef", "a >= vpAlphaRef" };
        snprintf(helper, sizeof helper, "uniform float vpAlphaRef;\nvoid void_alpha_test() {\n"
            "\tfloat a = floor(clamp(ps_oC0.a, 0.0, 1.0) * 255.0 + 0.5);\n"
            "\tbool pass = %s;\n\tif (!pass) discard;\n}\n", compare[mode]);
    }
    char *out = (char *)malloc(strlen(src) + strlen(helper) + 1), *w = out;
    memcpy(w, src, (size_t)(begin - src)); w += begin - src;
    if (mode) {
        strcpy(w, helper);
        strcpy(w + strlen(helper), end);
        return out;
    }
    const char *call = "void_alpha_test();";
    for (const char *p = end; *p;) {
        if (!strncmp(p, call, strlen(call))) p += strlen(call);
        else *w++ = *p++;
    }
    *w = 0;
    return out;
}

/* The packed RGBA8 depth shader below needs D3D float precision throughout
 * (fix_color_shadow); other pixel shaders may run their ALU in mediump. */
static int is_color_shadow(const char *src)
{
    const char *compare = "\tps_r0.xyz = ((ps_r0.w > 0.5) ? ps_r0.xyz : ps_r1.xyz);";
    return strstr(src, "uniform sampler2D ps_s1;") && strstr(src, "ps_r0.w = clamp((ps_t1.w + -ps_t2.z) * 4.0, 0.0, 1.0);") &&
        strstr(src, "ps_r0.w = ps_c4.w + ps_r0.w;") && strstr(src, compare);
}

/* Fragment-shader precision experiment (Mali FP16 ALU is ~2x FP32): 0 keeps
 * the shipped highp (default), 1 restores the generated mediump float
 * default while samplers stay highp, 2 keeps everything as generated
 * (diagnosis only). VOID_PS_PRECISION, read once. Programs are keyed by
 * their final GLSL, so both arms coexist in the binary cache. */
static int ps_precision_choice = -1;
static int ps_precision(void)
{
    int choice = __atomic_load_n(&ps_precision_choice, __ATOMIC_RELAXED);
    if (choice < 0) {
        const char *text = getenv("VOID_PS_PRECISION");
        choice = text && atoi(text) >= 1 && atoi(text) <= 2 ? atoi(text) : 0;
        __atomic_store_n(&ps_precision_choice, choice, __ATOMIC_RELAXED);
    }
    return choice;
}

static char *fix_pixel_precision(const char *src)
{
    const char *old = "precision mediump float;", *at = strstr(src, old);
    if (!at) return strdup(src);
    /* Depth comparisons need D3D's float precision, including the texture read. */
    const char *precision = "precision highp float;\nprecision highp sampler2D;\n"
                            "precision highp samplerCube;\nprecision highp sampler3D;";
    if (ps_precision() == 1 && !is_color_shadow(src)) {
        /* Mediump ALU, highp sampling: varyings stay highp (fix_pixel_varyings)
         * and the packed-depth shadow shader above keeps its highp fix. */
        precision = "precision mediump float;\nprecision highp sampler2D;\n"
                    "precision highp samplerCube;\nprecision highp sampler3D;";
    } else if (ps_precision() == 2) {
        return strdup(src);
    }
    size_t head = (size_t)(at - src);
    char *out = (char *)malloc(strlen(src) + strlen(precision) + 1);
    memcpy(out, src, head);
    strcpy(out + head, precision);
    strcpy(out + head + strlen(precision), at + strlen(old));
    return out;
}

static char *fix_color_shadow(const char *src)
{
    /* A verified terrain shadow shader stores depth in an RGBA8 atlas's alpha. */
    if (!is_color_shadow(src)) return strdup(src);
    const char *compare = "\tps_r0.xyz = ((ps_r0.w > 0.5) ? ps_r0.xyz : ps_r1.xyz);";
    const char *helper =
        "float vpShadowCoverage(vec2 uv, float reference, float bias) {\n"
        " vec2 size = vec2(textureSize(ps_s1, 0)), p = uv * size - 0.5;\n"
        " vec2 f = fract(p);\n"
        " vec4 depths = textureGather(ps_s1, uv, 3).wzxy;\n"
        " vec4 lit = vec4(greaterThan(vec4(bias) + clamp((depths - reference) * 4.0, 0.0, 1.0), vec4(0.5)));\n"
        " return mix(mix(lit.x, lit.y, f.x), mix(lit.z, lit.w, f.x), f.y);\n}\n";
    char *with_helper = insert_before(src, "void main()", helper);
    const char *at = strstr(with_helper, compare);
    const char *filtered = "\tps_r0.xyz = mix(ps_r1.xyz, ps_r0.xyz, vpShadowCoverage(io_5_1.xy, ps_t2.z, ps_c4.w));";
    size_t head = (size_t)(at - with_helper);
    char *out = (char *)malloc(strlen(with_helper) + strlen(filtered) + 1);
    memcpy(out, with_helper, head);
    strcpy(out + head, filtered);
    strcpy(out + head + strlen(filtered), at + strlen(compare));
    free(with_helper);
    return out;
}


/* vs_1_x writes the address register with mov, which MojoShader emits as a
 * plain float-to-int assignment (`vs_a0.x = vs_r0.x;`) that GLSL rejects.
 * D3D floors the value there (Wine does the same); mova keeps its own
 * rounding and is already an int expression. */
static char *fix_address_moves(const char *src)
{
    size_t len = strlen(src);
    char *out = (char *)malloc(len * 2 + 64), *w = out;
    for (const char *line = src; *line;) {
        const char *end = strchr(line, '\n');
        size_t n = end ? (size_t)(end - line + 1) : strlen(line);
        const char *p = line;
        while (*p == '\t' || *p == ' ') ++p;
        char mask[8];
        int prefix = 0;
        if (sscanf(p, "vs_a0.%7[xyzw] = %n", mask, &prefix) == 1 && prefix > 0 &&
            strncmp(p + prefix, "int(", 4) && strncmp(p + prefix, "ivec", 4)) {
            const char *expr = p + prefix, *semi = strchr(expr, ';');
            if (semi && semi < line + n) {
                size_t comps = strlen(mask);
                w += sprintf(w, "%.*s", (int)(p - line), line);
                if (comps == 1) w += sprintf(w, "vs_a0.%s = int(floor(%.*s));\n", mask, (int)(semi - expr), expr);
                else w += sprintf(w, "vs_a0.%s = ivec%zu(floor(%.*s));\n", mask, comps, (int)(semi - expr), expr);
                line += n;
                continue;
            }
        }
        memcpy(w, line, n);
        w += n;
        line += n;
    }
    *w = 0;
    return out;
}

static char *patch_source(const char *original, int pixel)
{
    char *out;
    if (!pixel) {
        char *fixed = fix_address_moves(original);
        out = patch_shader(fixed, 0);
        free(fixed);
    } else {
        char *precise = fix_pixel_precision(original);
        char *fixed = fix_pixel_varyings(precise);
        free(precise);
        char *shadow = fix_color_shadow(fixed);
        free(fixed);
        char *srgb = fix_srgb_reads(shadow);
        free(shadow);
        out = patch_shader(srgb, 1);
        free(srgb);
    }
    /* Gather needs 3.10, and linked stages (including fixed-function halves) must agree. */
    if (!strncmp(out, "#version 300 es", 15)) memcpy(out, "#version 310 es", 15);
    return out;
}

static char *patch_shader(const char *src, int pixel)
{
    size_t len = strlen(src), returns = 0;
    for (const char *r = strstr(src, "return;"); r; r = strstr(r + 7, "return;")) ++returns;
    char *out = (char *)malloc(len * 2 + returns * 64 + 2048);
    char *w = out;
    if (!pixel) {
        const char *decl = strstr(src, "uniform float vpFlip;");
        const char *flip = strstr(src, "gl_Position.y = gl_Position.y * vpFlip;");
        if (!decl || !flip) { strcpy(out, src); return out; }
        size_t a = (size_t)(decl - src) + strlen("uniform float vpFlip;");
        memcpy(w, src, a); w += a;
        w += sprintf(w, "\nuniform vec2 vpHalfPixel;");
        size_t b = (size_t)(flip - src) + strlen("gl_Position.y = gl_Position.y * vpFlip;");
        memcpy(w, src + a, b - a); w += b - a;
        w += sprintf(w, "\n\tgl_Position.xy += vpHalfPixel * gl_Position.w;");
        strcpy(w, src + b);
        return out;
    }
    /* Pixel: find colour output 0 and main's body. */
    const char *mainp = strstr(src, "void main()");
    const char *out0 = strstr(src, "ps_oC0");
    if (!mainp || !out0) { strcpy(out, src); return out; }
    size_t head = (size_t)(mainp - src);
    memcpy(w, src, head); w += head;
    if (strstr(src, "uniform highp int vpSrgb;"))
        w += sprintf(w,
            "void void_srgb_write() {\n"
            "\tif ((vpSrgb & 65536) == 0) return;\n"
            "\tvec3 c = clamp(ps_oC0.rgb, 0.0, 1.0);\n"
            "\tps_oC0.rgb = mix(1.055 * pow(c, vec3(1.0 / 2.4)) - 0.055, c * 12.92, vec3(lessThanEqual(c, vec3(0.0031308))));\n"
            "}\n");
    else
        w += sprintf(w, "void void_srgb_write() {}\n");
    w += sprintf(w,
        "uniform int vpAlphaFunc;\nuniform float vpAlphaRef;\n"
        "void void_alpha_test() {\n"
        "\tfloat a = floor(clamp(ps_oC0.a, 0.0, 1.0) * 255.0 + 0.5);\n"
        "\tbool pass = true;\n"
        "\tif (vpAlphaFunc == 1) pass = false;\n"
        "\telse if (vpAlphaFunc == 2) pass = a < vpAlphaRef;\n"
        "\telse if (vpAlphaFunc == 3) pass = a == vpAlphaRef;\n"
        "\telse if (vpAlphaFunc == 4) pass = a <= vpAlphaRef;\n"
        "\telse if (vpAlphaFunc == 5) pass = a > vpAlphaRef;\n"
        "\telse if (vpAlphaFunc == 6) pass = a != vpAlphaRef;\n"
        "\telse if (vpAlphaFunc == 7) pass = a >= vpAlphaRef;\n"
        "\tif (!pass) discard;\n}\n");
    /* Copy main, rewriting each `return;` at any depth inside it. */
    const char *p = mainp;
    const char *brace = strchr(p, '{');
    if (!brace) { strcpy(w, p); return out; }
    memcpy(w, p, (size_t)(brace - p + 1)); w += brace - p + 1;
    int depth = 1;
    p = brace + 1;
    while (*p && depth > 0) {
        if (*p == '{') ++depth;
        else if (*p == '}') { if (--depth == 0) break; }
        if (!strncmp(p, "return;", 7) && (p == src || !isalnum((unsigned char)p[-1]))) {
            w += sprintf(w, "{ void_srgb_write(); void_alpha_test(); return; }");
            p += 7;
            continue;
        }
        *w++ = *p++;
    }
    /* A main without a trailing return still needs the test. */
    w += sprintf(w, "\tvoid_srgb_write();\n\tvoid_alpha_test();\n");
    strcpy(w, p);
    return out;
}

/* Shaders stored without a constant table cannot use relative constant
 * addressing in MojoShader (it sizes the uniform array from the CTAB). Give
 * such bytecode a synthetic CTAB declaring one float4 array over every
 * register the stage has; the instructions are untouched. */
static uint8_t *with_synthetic_ctab(const uint8_t *code, uint32_t size, int pixel, uint32_t *out_size)
{
    uint32_t regs = pixel ? 224 : 256;
    uint8_t blob[128];
    memset(blob, 0, sizeof blob);
    uint32_t *w = (uint32_t *)blob;
    const char *target = pixel ? "ps_3_0" : "vs_3_0";
    /* D3DXSHADER_CONSTANTTABLE */
    w[0] = 28; w[1] = 80; w[2] = *(const uint32_t *)code; w[3] = 1; w[4] = 28; w[5] = 0; w[6] = 96;
    /* D3DXSHADER_CONSTANTINFO at 28: Name, RegisterSet|Index, Count|Reserved, TypeInfo, DefaultValue */
    w[7] = 72; w[8] = 2u | (0u << 16); w[9] = regs; w[10] = 48; w[11] = 0;
    /* D3DXSHADER_TYPEINFO at 48: Class|Type, Rows|Columns, Elements|StructMembers, StructMemberInfo */
    w[12] = 1u | (3u << 16); w[13] = 1u | (4u << 16); w[14] = regs; w[15] = 0;
    memcpy(blob + 72, "void_c", 7);
    memcpy(blob + 80, "void host", 10);
    memcpy(blob + 96, target, 7);
    uint32_t data_dwords = 104 / 4;
    uint32_t comment_dwords = 1 + data_dwords;              /* 'CTAB' + data */
    *out_size = size + 4 * (1 + comment_dwords);
    uint8_t *out = (uint8_t *)malloc(*out_size);
    memcpy(out, code, 4);                                    /* version token */
    uint32_t token = 0xFFFEu | (comment_dwords << 16), fourcc = FOURCC('C','T','A','B');
    memcpy(out + 4, &token, 4);
    memcpy(out + 8, &fourcc, 4);
    memcpy(out + 12, blob, 104);
    memcpy(out + 12 + 104, code + 4, size - 4);
    return out;
}

d3d_shader *d3d_shader_create(d3d_device *dev, int pixel, gva_t bytecode)
{
    uint32_t size = d3d_shader_bytecode_size(bytecode);
    if (!size) { void_log("[d3d9] shader bytecode without end token"); return NULL; }
    d3d_shader *s = (d3d_shader *)calloc(1, sizeof *s);
    uint64_t start = void_perf_now_ns();
    s->dev = dev;
    s->pixel = pixel;
    s->size = size;
    s->bytecode = (uint8_t *)malloc(size);
    memcpy(s->bytecode, GPTR(bytecode), size);
    s->parse = MOJOSHADER_parse(MOJOSHADER_PROFILE_GLSLES3, "main", s->bytecode, size, NULL, 0, NULL, 0, NULL, NULL, NULL);
    if (s->parse && s->parse->error_count && strstr(s->parse->errors[0].error, "without a CTAB")) {
        MOJOSHADER_freeParseData(s->parse);
        uint32_t patched_size;
        uint8_t *patched = with_synthetic_ctab(s->bytecode, size, pixel, &patched_size);
        s->parse = MOJOSHADER_parse(MOJOSHADER_PROFILE_GLSLES3, "main", patched, patched_size, NULL, 0, NULL, 0, NULL, NULL, NULL);
        s->parse_code = patched;
        s->parse_size = patched_size;
        VLOG("[d3d9] %s shader given a synthetic CTAB for relative addressing", pixel ? "pixel" : "vertex");
    }
    if (!s->parse || s->parse->error_count) {
        const uint32_t *w = (const uint32_t *)s->bytecode;
        uint32_t k = (g_icall_trace_idx - 1) & (ICALL_TRACE_SIZE - 1);   /* this COM call */
        void_log("[d3d9] MojoShader failed on %s shader at %08llX (caller %08X, %u bytes: %08X %08X %08X %08X): %s",
            pixel ? "pixel" : "vertex", (unsigned long long)bytecode, g_icall_from[k], size, w[0], size > 4 ? w[1] : 0, size > 8 ? w[2] : 0,
            size > 12 ? w[3] : 0, s->parse && s->parse->error_count ? s->parse->errors[0].error : "no parse data");
        if (s->parse) MOJOSHADER_freeParseData(s->parse);
        free(s->bytecode);
        free(s);
        return NULL;
    }
    /* Diagnostics: inputs that collapse onto one varying name. */
    for (int i = 0; i < s->parse->attribute_count; ++i)
        for (int j = i + 1; j < s->parse->attribute_count; ++j)
            if (s->parse->attributes[i].usage == s->parse->attributes[j].usage &&
                s->parse->attributes[i].index == s->parse->attributes[j].index) {
                static int dumped;
                if (dumped++ < 4) {
                    char path[1100];
                    snprintf(path, sizeof path, "%s/shaderdump", void_data_dir());
                    mkdir(path, 0775);
                    snprintf(path, sizeof path, "%s/shaderdump/%s_%08llX.bin", void_data_dir(), pixel ? "ps" : "vs",
                             (unsigned long long)bytecode);
                    FILE *f = fopen(path, "wb");
                    if (f) { fwrite(s->bytecode, 1, size, f); fclose(f); }
                    uint32_t k = (g_icall_trace_idx - 1) & (ICALL_TRACE_SIZE - 1);
                    void_log("[d3d9] %s shader at %08llX (caller %08X) has inputs sharing usage %d index %d: dumped to %s",
                        pixel ? "pixel" : "vertex", (unsigned long long)bytecode, g_icall_from[k], s->parse->attributes[i].usage,
                        s->parse->attributes[i].index, path);
                }
                i = j = s->parse->attribute_count;
            }
    s->source = patch_source(s->parse->output, pixel);
    void_perf_add(VOID_PERF_SHADER_COMPILE, void_perf_now_ns() - start, 0);
    d3d_rt_call(run_shader_created, &s, sizeof s);
    return s;
}

static int shader_type_ok(const d3d_shader *s, int pixel) { return s && s->pixel == pixel; }

COM_METHOD(shd, QueryInterface, 3)
{
    d3d_shader *s = (d3d_shader *)void_com_host(THIS_);
    if (void_guid_equal(ARGP(1), s->pixel ? IID_IDirect3DPixelShader9 : IID_IDirect3DVertexShader9) ||
        void_guid_equal(ARGP(1), IID_IUnknown)) {
        void_com_addref(&s->com); GSTORE_PTR(ARGP(2), THIS_); return 0;
    }
    GSTORE_PTR(ARGP(2), 0);
    return E_NOINTERFACE_;
}
COM_METHOD(shd, AddRef, 1) { return void_com_addref((void_com_object *)void_com_host(THIS_)); }
COM_METHOD(shd, Release, 1) { return void_com_release((void_com_object *)void_com_host(THIS_)); }
COM_METHOD(shd, GetDevice, 2)
{
    d3d_shader *s = (d3d_shader *)void_com_host(THIS_);
    void_com_addref(&s->dev->com);
    GSTORE_PTR(ARGP(1), s->dev->com.guest);
    return D3D_OK;
}
COM_METHOD(shd, GetFunction, 3)
{
    d3d_shader *s = (d3d_shader *)void_com_host(THIS_);
    if (ARGP(1)) memcpy(GPTR(ARGP(1)), s->bytecode, s->size);
    MEM32(ARGP(2)) = s->size;
    return D3D_OK;
}
static const void_fn shader_methods[] = { shd_QueryInterface, shd_AddRef, shd_Release, shd_GetDevice, shd_GetFunction };
static void_com_class shader_class_vs = { "IDirect3DVertexShader9", 5, shader_methods, 0 };
static void_com_class shader_class_ps = { "IDirect3DPixelShader9", 5, shader_methods, 0 };

gva_t d3d_wrap_shader(d3d_shader *s)
{
    gva_t guest = void_com_wrap(
&s->com, s->pixel ? &shader_class_ps : &shader_class_vs, 0);
    s->com.destroy = shader_destroy;
    return guest;
}

/* ------------------------------------------------------------- programs */
typedef struct { int type, index, count, packed; } umap_t;

typedef struct program {
    d3d_shader *vs, *ps;          /* either may be NULL: a generated fixed-function half stands in */
    uint32_t bgra_mask;
    uint32_t ff_id;               /* the generated half (d3d9_ff.c), 0 for none */
    int alpha_mode;
    GLuint gl, vs_gl, ps_gl;
    int owns_vs, owns_ps;
    GLint loc_vs_f, loc_vs_i, loc_vs_b, loc_ps_f, loc_ps_i, loc_ps_b;
    GLint loc_flip, loc_half, loc_alpha_func, loc_alpha_ref, loc_srgb;
    umap_t vs_map[256], ps_map[256];
    int vs_map_count, ps_map_count;
    int vs_f_count, vs_i_count, vs_b_count, ps_f_count, ps_i_count, ps_b_count;
    float *vs_f, *ps_f;           /* what the GL program holds (GL starts uniforms at zero, as calloc does) */
    int32_t *vs_i, *ps_i, *vs_b, *ps_b;
    GLint *vs_f_loc, *ps_f_loc;   /* element locations, queried on first use (-2: not yet) */
    int attr_count;
    int attr_usage[16], attr_index[16];
    uint32_t vs_sampler_mask, ps_sampler_mask;
    int ps_sampler_type[16], vs_sampler_type[4];
    float last_half[2];
    int last_alpha_func;
    float last_alpha_ref;
    uint32_t last_srgb;           /* GL starts vpSrgb at zero */
    uint32_t uploaded_generation;
    struct program *next;
} program_t;

static program_t *programs[1024];
static program_t *current_program;
uint32_t d3d_constant_generation = 1;

static uint32_t program_hash(const d3d_shader *vs, const d3d_shader *ps, uint32_t bgra, uint32_t ff_id, int alpha)
{
    /* Mix above the allocator alignment: low pointer bits collapsed 1024 buckets to 8 for 128-byte objects. */
    uint64_t h = ((uint64_t)(uintptr_t)vs >> 4) * 31u + ((uint64_t)(uintptr_t)ps >> 4) * 17u +
        bgra + (uint64_t)ff_id * 7u + (uint64_t)(uint32_t)alpha * 13u;
    h ^= h >> 32;
    return (uint32_t)((h * 0x9E3779B97F4A7C15ull) >> 54);
}

static int program_matches(const program_t *p, const d3d_shader *vs, const d3d_shader *ps,
    uint32_t bgra, uint32_t ff_id, int alpha)
{
    return p && p->vs == vs && p->ps == ps && p->bgra_mask == bgra && p->ff_id == ff_id && p->alpha_mode == alpha;
}

static void destroy_program(program_t *p)
{
    if (current_program == p) { glUseProgram(0); current_program = NULL; }
    if (p->gl) { d3d_ff_forget_program(p->gl); glDeleteProgram(p->gl); }
    if (p->owns_vs && p->vs_gl) glDeleteShader(p->vs_gl);
    if (p->owns_ps && p->ps_gl) glDeleteShader(p->ps_gl);
    free(p->vs_f); free(p->ps_f);
    free(p->vs_i); free(p->ps_i);
    free(p->vs_b); free(p->ps_b);
    free(p->vs_f_loc); free(p->ps_f_loc);
    free(p);
}

static void forget_shader(d3d_shader *shader)
{
    for (int i = 0; i < 1024; ++i) {
        program_t **slot = &programs[i];
        while (*slot) {
            program_t *p = *slot;
            if (p->vs == shader || p->ps == shader) { *slot = p->next; destroy_program(p); }
            else slot = &p->next;
        }
    }
}

void d3d_shader_reset(void)
{
    for (int i = 0; i < 1024; ++i) {
        while (programs[i]) {
            program_t *p = programs[i];
            programs[i] = p->next;
            destroy_program(p);
        }
    }
    current_program = NULL;
    ++d3d_constant_generation;
}

/* Compiling and linking wait on the driver's compiler for tens of
 * milliseconds a program: other guest threads (FMOD's mixer) run meanwhile. */
static GLuint compile(GLenum type, const char *source)
{
    uint64_t start = void_perf_now_ns();
    GLuint sh = glCreateShader(type);
    glShaderSource(sh, 1, &source, NULL);
    d3d_rt_wait_begin();
    glCompileShader(sh);
    GLint ok = 0;
    glGetShaderiv(sh, GL_COMPILE_STATUS, &ok);
    d3d_rt_wait_end();
    void_perf_add(VOID_PERF_SHADER_COMPILE, void_perf_now_ns() - start, 0);
    if (!ok) {
        char log[2048];
        glGetShaderInfoLog(sh, sizeof log, NULL, log);
        void_log("[d3d9] GLSL compile failed: %s", log);
        void_log("[d3d9] source:\n%s", source);
        glDeleteShader(sh);
        return 0;
    }
    return sh;
}

static void build_map(const MOJOSHADER_parseData *pd, umap_t *map, int *map_count, int *fc, int *ic, int *bc)
{
    *map_count = *fc = *ic = *bc = 0;
    for (int i = 0; i < pd->uniform_count; ++i) {
        const MOJOSHADER_uniform *u = &pd->uniforms[i];
        if (u->constant) continue;
        int count = u->array_count ? u->array_count : 1;
        map[*map_count].type = u->type;
        map[*map_count].index = u->index;
        map[*map_count].count = count;
        /* Packed position of the uniform's first element inside the program's array. */
        if (u->type == MOJOSHADER_UNIFORM_FLOAT) { map[*map_count].packed = *fc; *fc += count; }
        else if (u->type == MOJOSHADER_UNIFORM_INT) { map[*map_count].packed = *ic; *ic += count; }
        else { map[*map_count].packed = *bc; *bc += count; }
        ++*map_count;
    }
}

/* MojoShader emits literal arrays as separate GLSL uniforms; API constant uploads must not replace them. */
static void upload_constant_arrays(GLuint program, const MOJOSHADER_parseData *pd)
{
    for (int i = 0; pd && i < pd->uniform_count; ++i) {
        const MOJOSHADER_uniform *u = &pd->uniforms[i];
        if (!u->constant) continue;
        if (u->type != MOJOSHADER_UNIFORM_FLOAT || u->array_count < 1 || u->array_count > 256 ||
            u->index < 0 || u->index > 256 - u->array_count || !u->name)
            void_fatal("invalid literal shader constant array");
        float values[256][4] = {{0}};
        for (int c = 0; c < pd->constant_count; ++c) {
            const MOJOSHADER_constant *value = &pd->constants[c];
            int at = value->index - u->index;
            if (value->type == MOJOSHADER_UNIFORM_FLOAT && at >= 0 && at < u->array_count)
                memcpy(values[at], value->value.f, sizeof values[at]);
        }
        GLint location = glGetUniformLocation(program, u->name);
        if (location >= 0) glUniform4fv(location, u->array_count, &values[0][0]);
    }
}

/* The vertex shader variant whose D3DCOLOR inputs are swizzled to RGBA. */
/* Patched GLSL of the vertex shader variant for a BGRA-input mask. */
static char *vertex_source(d3d_shader *vs, uint32_t mask)
{
    if (!mask) return strdup(vs->source);
    MOJOSHADER_swizzle swiz[16];
    unsigned n = 0;
    for (int i = 0; i < vs->parse->attribute_count && i < 16; ++i) {
        if (!(mask & (1u << i))) continue;
        swiz[n].usage = vs->parse->attributes[i].usage;
        swiz[n].index = (unsigned)vs->parse->attributes[i].index;
        swiz[n].swizzles[0] = 2; swiz[n].swizzles[1] = 1; swiz[n].swizzles[2] = 0; swiz[n].swizzles[3] = 3;
        ++n;
    }
    const MOJOSHADER_parseData *pd = MOJOSHADER_parse(MOJOSHADER_PROFILE_GLSLES3, "main",
        vs->parse_code ? vs->parse_code : vs->bytecode, vs->parse_code ? vs->parse_size : vs->size,
        swiz, n, NULL, 0, NULL, NULL, NULL);
    char *src = NULL;
    if (pd && !pd->error_count) src = patch_source(pd->output, 0);
    if (pd) MOJOSHADER_freeParseData(pd);
    return src;
}

static GLuint vertex_variant(d3d_shader *vs, uint32_t mask)
{
    if (!mask) {
        if (!vs->gl_plain) vs->gl_plain = compile(GL_VERTEX_SHADER, vs->source);
        return vs->gl_plain;
    }
    char *src = vertex_source(vs, mask);
    GLuint sh = src ? compile(GL_VERTEX_SHADER, src) : 0;
    free(src);
    return sh;
}

/* D3D links a pixel input to a vertex output by semantic even when the
 * vertex shader never writes it; GLSL refuses. A POSITION input reads the
 * clip-space position the vertex shader wrote (before the GL fixups), an
 * unwritten colour reads 1 and anything else 0. Returns the patched sources
 * (NULL when that stage needs no change). */
static void reconcile_varyings(const char *vs_src, const char *ps_src, char **vs_out, char **ps_out)
{
    *vs_out = *ps_out = NULL;
    const char *needle = "in highp vec4 io_";
    char *ps = NULL, *vs = NULL;
    for (const char *p = strstr(ps_src, needle); p; p = strstr(p + 1, needle)) {
        unsigned u, i;
        if (sscanf(p + strlen(needle), "%u_%u", &u, &i) != 2) continue;
        char out_decl[48];
        snprintf(out_decl, sizeof out_decl, "out highp vec4 io_%u_%u;", u, i);
        if (strstr(vs_src, out_decl)) continue;
        if (u == 0 && i == 0 && strstr(vs_src, "gl_Position.y = gl_Position.y * vpFlip;")) {
            const char *base = vs ? vs : vs_src;
            char *a = insert_before(base, "void main()", "out highp vec4 io_0_0;\n");
            char *b = insert_before(a, "\tgl_Position.y = gl_Position.y * vpFlip;", "\tio_0_0 = gl_Position;\n");
            free(a);
            free(vs);
            vs = b;
            continue;
        }
        char in_decl[48], constant[80];
        snprintf(in_decl, sizeof in_decl, "in highp vec4 io_%u_%u;", u, i);
        snprintf(constant, sizeof constant, "const highp vec4 io_%u_%u = vec4(%s);", u, i, u == 10 ? "1.0" : "0.0");
        const char *base = ps ? ps : ps_src;
        const char *at = strstr(base, in_decl);
        if (!at) continue;
        size_t head = (size_t)(at - base), len = strlen(base);
        char *next = (char *)malloc(len + strlen(constant) + 1);
        memcpy(next, base, head);
        strcpy(next + head, constant);
        strcat(next, base + head + strlen(in_decl));
        free(ps);
        ps = next;
    }
    *vs_out = vs;
    *ps_out = ps;
}

/* d3d9_ff.c */
void d3d_ff_attributes(int *attr_count, int *usage, int *index);
GLuint d3d_ff_vertex_stage(d3d_device *d, const char *ps_source, uint32_t *id);
GLuint d3d_ff_pixel_stage(d3d_device *d, const char *vs_source, uint32_t *id, uint32_t *stage_mask);
void d3d_ff_uniforms(d3d_device *d, GLuint program, int vertex, int pixel);

/* ------------------------------------------------- program binary cache */
/* A program is named by its final GLSL, its attribute bindings and the GL
 * driver; GL_OES_get_program_binary turns the next run's first use of a
 * screen's materials from compile+link into one glProgramBinary call. The
 * files live in programs/ under void_cache_dir() (the folder the app passed
 * to void_files_set_cache at start), one per program.
 *
 * A driver update changes every key, and nothing used to remove the old
 * driver's files: the folder only grew. programs/driver now names the driver
 * the files belong to; when it differs, the first use of the cache removes
 * them all. Above PROGRAM_CACHE_LIMIT the oldest files of the current driver
 * go too, down to PROGRAM_CACHE_KEEP. Only regular files with the names
 * binary_path gives (or their .part) are ever removed. */
#define PROGRAM_CACHE_MAGIC 0x42503548u    /* "H5PB" */
#define PROGRAM_CACHE_LIMIT (512ull << 20)
#define PROGRAM_CACHE_KEEP (384ull << 20)
static int binary_state = -1;              /* -1 unknown, 0 unsupported, 1 usable */
static uint64_t driver_hash;

static uint64_t fnv(uint64_t h, const void *data, size_t n)
{
    const uint8_t *b = (const uint8_t *)data;
    for (size_t i = 0; i < n; ++i) h = (h ^ b[i]) * 1099511628211ull;
    return h;
}

/* binary_path's names: 32 lowercase hex digits, then ".bin" or ".bin.part". */
static int binary_file_name(const char *name)
{
    for (int i = 0; i < 32; ++i)
        if (!((name[i] >= '0' && name[i] <= '9') || (name[i] >= 'a' && name[i] <= 'f'))) return 0;
    return !strcmp(name + 32, ".bin") || !strcmp(name + 32, ".bin.part");
}

typedef struct { char name[48]; uint64_t size; int64_t mtime; } binary_file;

static int binary_file_older(const void *a, const void *b)
{
    int64_t x = ((const binary_file *)a)->mtime, y = ((const binary_file *)b)->mtime;
    return (x > y) - (x < y);
}

/* Once per run, before the first load or store (see the block comment). */
static void binary_housekeeping(const char *programs)
{
    char marker[1200], partial[1210], seen[40] = "", want[40];
    snprintf(marker, sizeof marker, "%s/driver", programs);
    snprintf(want, sizeof want, "%016llx\n", (unsigned long long)driver_hash);
    FILE *f = fopen(marker, "rb");
    int known = f != NULL;
    if (f) { seen[fread(seen, 1, sizeof seen - 1, f)] = 0; fclose(f); }
    int wipe = known && strcmp(seen, want) != 0;
    DIR *d = opendir(programs);
    if (!d) return;
    binary_file *files = NULL;
    size_t count = 0, capacity = 0, removed = 0;
    uint64_t kept = 0, freed = 0;
    for (struct dirent *e; (e = readdir(d)) != NULL;) {
        struct stat st;
        if (!binary_file_name(e->d_name) || fstatat(dirfd(d), e->d_name, &st, AT_SYMLINK_NOFOLLOW) ||
            !S_ISREG(st.st_mode))
            continue;
        if (wipe || strlen(e->d_name) != 36) {     /* the old driver's, or a store cut short */
            if (!unlinkat(dirfd(d), e->d_name, 0)) { ++removed; freed += (uint64_t)st.st_size; }
            continue;
        }
        if (count == capacity) {
            size_t grown = capacity ? capacity * 2 : 256;
            binary_file *more = (binary_file *)realloc(files, grown * sizeof *files);
            if (!more) break;
            files = more;
            capacity = grown;
        }
        snprintf(files[count].name, sizeof files[count].name, "%s", e->d_name);
        files[count].size = (uint64_t)st.st_size;
        files[count].mtime = (int64_t)st.st_mtime;
        kept += files[count++].size;
    }
    if (kept > PROGRAM_CACHE_LIMIT) {
        qsort(files, count, sizeof *files, binary_file_older);
        for (size_t i = 0; i < count && kept > PROGRAM_CACHE_KEEP; ++i)
            if (!unlinkat(dirfd(d), files[i].name, 0)) { kept -= files[i].size; freed += files[i].size; ++removed; }
    }
    closedir(d);
    free(files);
    if (!known || wipe) {
        snprintf(partial, sizeof partial, "%s.part", marker);
        f = fopen(partial, "wb");
        int ok = f && fputs(want, f) >= 0;
        if (f && fclose(f)) ok = 0;
        if (!ok || rename(partial, marker)) unlink(partial);
    }
    if (removed)
        void_log("[d3d9] program cache: removed %u file(s), %.1f MiB (%s); %.1f MiB kept", (unsigned)removed,
                 freed / 1048576.0, wipe ? "driver changed" : "over the limit or unfinished", kept / 1048576.0);
}

static int binary_usable(void)
{
    if (binary_state >= 0) return binary_state;
    GLint formats = 0;
    glGetIntegerv(GL_NUM_PROGRAM_BINARY_FORMATS, &formats);
    const char *dir = void_cache_dir();
    binary_state = formats > 0 && dir && *dir;
    const char *renderer = (const char *)glGetString(GL_RENDERER), *version = (const char *)glGetString(GL_VERSION);
    driver_hash = fnv(1469598103934665603ull, renderer ? renderer : "", renderer ? strlen(renderer) : 0);
    driver_hash = fnv(driver_hash, version ? version : "", version ? strlen(version) : 0);
    if (binary_state) {
        char path[1100];
        snprintf(path, sizeof path, "%s/programs", dir);
        mkdir(path, 0775);
        binary_housekeeping(path);
    }
    void_log("[d3d9] program binaries: %d format(s), cache %s", (int)formats, binary_state ? "on" : "off");
    return binary_state;
}

static void binary_path(const uint64_t key[2], char *path, size_t cap)
{
    snprintf(path, cap, "%s/programs/%016llx%016llx.bin", void_cache_dir(),
             (unsigned long long)key[0], (unsigned long long)key[1]);
}

static void program_key(const char *vs_src, const char *ps_src, const program_t *p, uint64_t key[2])
{
    uint64_t a = driver_hash ^ 0x5851F42D4C957F2Dull, b = driver_hash ^ 0x14057B7EF767814Full;
    const char *parts[2] = { vs_src ? vs_src : "", ps_src ? ps_src : "" };
    for (int i = 0; i < 2; ++i) {
        size_t n = strlen(parts[i]) + 1;
        a = fnv(a, parts[i], n);
        b = fnv(b ^ (uint64_t)n, parts[i], n);
    }
    a = fnv(a, p->attr_usage, sizeof p->attr_usage);
    a = fnv(a, p->attr_index, sizeof p->attr_index);
    b = fnv(b, &p->attr_count, sizeof p->attr_count);
    key[0] = a; key[1] = b;
}

/* The program from the cache; 0 when absent or refused by the driver. */
static GLuint binary_load(const uint64_t key[2])
{
    char path[1200];
    binary_path(key, path, sizeof path);
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    uint32_t header[3] = {0, 0, 0};
    void *data = NULL;
    GLuint gl = 0;
    if (fread(header, sizeof header, 1, f) == 1 && header[0] == PROGRAM_CACHE_MAGIC && header[2] && header[2] < (64u << 20) &&
        (data = malloc(header[2])) && fread(data, 1, header[2], f) == header[2]) {
        uint64_t start = void_perf_now_ns();
        gl = glCreateProgram();
        glProgramBinary(gl, (GLenum)header[1], data, (GLsizei)header[2]);
        GLint ok = 0;
        glGetProgramiv(gl, GL_LINK_STATUS, &ok);
        if (!ok) { glDeleteProgram(gl); gl = 0; }
        void_perf_add(VOID_PERF_PROGRAM_CACHE, void_perf_now_ns() - start, header[2]);
    }
    free(data);
    fclose(f);
    if (!gl) unlink(path);                 /* stale (driver update) or damaged */
    return gl;
}

static void binary_store(GLuint gl, const uint64_t key[2])
{
    GLint length = 0;
    glGetProgramiv(gl, GL_PROGRAM_BINARY_LENGTH, &length);
    if (length <= 0 || length > (64 << 20)) return;
    void *data = malloc((size_t)length);
    if (!data) return;
    GLenum format = 0;
    GLsizei written = 0;
    glGetProgramBinary(gl, length, &written, &format, data);
    if (written > 0) {
        char path[1200], partial[1210];
        binary_path(key, path, sizeof path);
        snprintf(partial, sizeof partial, "%s.part", path);
        FILE *f = fopen(partial, "wb");
        uint32_t header[3] = { PROGRAM_CACHE_MAGIC, (uint32_t)format, (uint32_t)written };
        int ok = f && fwrite(header, sizeof header, 1, f) == 1 && fwrite(data, 1, (size_t)written, f) == (size_t)written;
        if (f && fclose(f)) ok = 0;
        if (ok) rename(partial, path);
        else unlink(partial);
    }
    free(data);
}

/* Link vs and ps; a missing one is replaced by the generated shader object
 * ff_gl (named by ff_id), whose samplers are the stages in ff_samplers. */
static program_t *link_program(d3d_shader *vs, d3d_shader *ps, uint32_t bgra_mask, GLuint ff_gl, uint32_t ff_id,
    uint32_t ff_samplers, int alpha_mode)
{
    program_t *p = (program_t *)calloc(1, sizeof *p);
    p->vs = vs; p->ps = ps; p->bgra_mask = bgra_mask; p->ff_id = ff_id; p->alpha_mode = alpha_mode;
    if (vs) {
        const MOJOSHADER_parseData *vpd = vs->parse;
        p->attr_count = vpd->attribute_count < 16 ? vpd->attribute_count : 16;
        for (int i = 0; i < p->attr_count; ++i) {
            p->attr_usage[i] = vpd->attributes[i].usage;
            p->attr_index[i] = vpd->attributes[i].index;
        }
    } else {
        d3d_ff_attributes(&p->attr_count, p->attr_usage, p->attr_index);   /* fixed layout locations */
    }
    /* The final GLSL of both stages: owned where a variant or a fix applies. */
    char *vs_fixed = NULL, *ps_fixed = NULL, *vs_text = NULL, *ff_text = NULL;
    if (vs && ps) reconcile_varyings(vs->source, ps->source, &vs_fixed, &ps_fixed);
    int vs_ok = 1;
    if (vs_fixed) {
        /* The same fix applied to the BGRA variant's source. */
        char *variant = vertex_source(vs, bgra_mask), *ignored = NULL;
        if (variant) reconcile_varyings(variant, ps->source, &vs_text, &ignored);
        free(variant); free(ignored); free(vs_fixed);
        vs_ok = vs_text != NULL;
    } else if (vs && bgra_mask) {
        vs_text = vertex_source(vs, bgra_mask);
        vs_ok = vs_text != NULL;
    }
    if (!vs_ok) { free(ps_fixed); destroy_program(p); return NULL; }
    if (ps && alpha_mode != 9) {
        char *variant = alpha_test_source(ps_fixed ? ps_fixed : ps->source, alpha_mode);
        free(ps_fixed);
        ps_fixed = variant;
    }
    if (!vs || !ps) {
        GLint length = 0;
        glGetShaderiv(ff_gl, GL_SHADER_SOURCE_LENGTH, &length);
        if (length > 0 && (ff_text = (char *)malloc((size_t)length))) glGetShaderSource(ff_gl, length, NULL, ff_text);
    }
    const char *vs_final = vs ? (vs_text ? vs_text : vs->source) : ff_text;
    const char *ps_final = ps ? (ps_fixed ? ps_fixed : ps->source) : ff_text;
    uint64_t key[2] = {0, 0};
    int cached = 0;
    if (binary_usable() && vs_final && ps_final) {
        program_key(vs_final, ps_final, p, key);
        if ((p->gl = binary_load(key))) cached = 1;
    }
    if (!cached) {
        if (vs_text) {
            p->vs_gl = compile(GL_VERTEX_SHADER, vs_text);
            p->owns_vs = 1;
        } else {
            p->vs_gl = vs ? vertex_variant(vs, 0) : ff_gl;
        }
        if (ps_fixed) {
            p->ps_gl = compile(GL_FRAGMENT_SHADER, ps_fixed);
            p->owns_ps = 1;
        } else {
            if (ps && !ps->gl_plain) ps->gl_plain = compile(GL_FRAGMENT_SHADER, ps->source);
            p->ps_gl = ps ? ps->gl_plain : ff_gl;
        }
    }
    free(vs_text); free(ps_fixed); free(ff_text);
    if (!cached && (!p->vs_gl || !p->ps_gl)) { destroy_program(p); return NULL; }
    if (!cached) {
        uint64_t start = void_perf_now_ns();
        p->gl = glCreateProgram();
        glAttachShader(p->gl, p->vs_gl);
        glAttachShader(p->gl, p->ps_gl);
        if (vs) {
            for (int i = 0; i < p->attr_count; ++i)
                glBindAttribLocation(p->gl, (GLuint)i, vs->parse->attributes[i].name);
        }
        if (binary_state > 0) glProgramParameteri(p->gl, GL_PROGRAM_BINARY_RETRIEVABLE_HINT, GL_TRUE);
        d3d_rt_wait_begin();
        glLinkProgram(p->gl);
        GLint ok = 0;
        glGetProgramiv(p->gl, GL_LINK_STATUS, &ok);
        d3d_rt_wait_end();
        void_perf_add(VOID_PERF_PROGRAM_LINK, void_perf_now_ns() - start, 0);
        if (!ok) {
            char log[2048];
            glGetProgramInfoLog(p->gl, sizeof log, NULL, log);
            void_log("[d3d9] program link failed: %s", log);
            void_log("[d3d9] vs:\n%s\nps:\n%s", vs ? vs->source : "(fixed function)", ps ? ps->source : "(fixed function)");
            destroy_program(p);
            return NULL;
        }
        if (binary_state > 0 && (key[0] | key[1])) binary_store(p->gl, key);
    }
    glUseProgram(p->gl);
    upload_constant_arrays(p->gl, vs ? vs->parse : NULL);
    upload_constant_arrays(p->gl, ps ? ps->parse : NULL);
    p->loc_vs_f = glGetUniformLocation(p->gl, "vs_uniforms_vec4");
    p->loc_vs_i = glGetUniformLocation(p->gl, "vs_uniforms_ivec4");
    p->loc_vs_b = glGetUniformLocation(p->gl, "vs_uniforms_bool");
    p->loc_ps_f = glGetUniformLocation(p->gl, "ps_uniforms_vec4");
    p->loc_ps_i = glGetUniformLocation(p->gl, "ps_uniforms_ivec4");
    p->loc_ps_b = glGetUniformLocation(p->gl, "ps_uniforms_bool");
    p->loc_flip = glGetUniformLocation(p->gl, "vpFlip");
    p->loc_half = glGetUniformLocation(p->gl, "vpHalfPixel");
    p->loc_alpha_func = glGetUniformLocation(p->gl, "vpAlphaFunc");
    p->loc_alpha_ref = glGetUniformLocation(p->gl, "vpAlphaRef");
    p->loc_srgb = glGetUniformLocation(p->gl, "vpSrgb");
    if (p->loc_flip >= 0) glUniform1f(p->loc_flip, -1.0f);
    /* Render targets already store D3D's top-down rows; VPOS needs no second flip. */
    GLint vpos = glGetUniformLocation(p->gl, "vposFlip");
    if (vpos >= 0) glUniform2f(vpos, 1.0f, 0.0f);
    p->last_alpha_func = -1;
    if (vs) build_map(vs->parse, p->vs_map, &p->vs_map_count, &p->vs_f_count, &p->vs_i_count, &p->vs_b_count);
    if (ps) build_map(ps->parse, p->ps_map, &p->ps_map_count, &p->ps_f_count, &p->ps_i_count, &p->ps_b_count);
    p->vs_f = (float *)calloc((size_t)p->vs_f_count * 4 + 4, sizeof(float));
    p->ps_f = (float *)calloc((size_t)p->ps_f_count * 4 + 4, sizeof(float));
    p->vs_i = (int32_t *)calloc((size_t)p->vs_i_count * 4 + 4, sizeof(int32_t));
    p->ps_i = (int32_t *)calloc((size_t)p->ps_i_count * 4 + 4, sizeof(int32_t));
    p->vs_b = (int32_t *)calloc((size_t)p->vs_b_count + 1, sizeof(int32_t));
    p->ps_b = (int32_t *)calloc((size_t)p->ps_b_count + 1, sizeof(int32_t));
    p->vs_f_loc = (GLint *)malloc(((size_t)p->vs_f_count + 1) * sizeof(GLint));
    p->ps_f_loc = (GLint *)malloc(((size_t)p->ps_f_count + 1) * sizeof(GLint));
    for (int i = 0; i <= p->vs_f_count; ++i) p->vs_f_loc[i] = -2;
    for (int i = 0; i <= p->ps_f_count; ++i) p->ps_f_loc[i] = -2;
    /* Samplers: pixel sampler n -> unit n, vertex sampler n -> unit 16 + n. */
    if (!ps) p->ps_sampler_mask = ff_samplers;
    for (int i = 0; ps && i < ps->parse->sampler_count; ++i) {
        const MOJOSHADER_sampler *sm = &ps->parse->samplers[i];
        GLint loc = glGetUniformLocation(p->gl, sm->name);
        if (loc >= 0 && sm->index < 16) {
            glUniform1i(loc, sm->index);
            p->ps_sampler_mask |= 1u << sm->index;
            p->ps_sampler_type[sm->index] = sm->type;
        }
    }
    for (int i = 0; vs && i < vs->parse->sampler_count; ++i) {
        const MOJOSHADER_sampler *sm = &vs->parse->samplers[i];
        GLint loc = glGetUniformLocation(p->gl, sm->name);
        if (loc >= 0 && sm->index < 4) {
            glUniform1i(loc, 16 + sm->index);
            p->vs_sampler_mask |= 1u << sm->index;
            p->vs_sampler_type[sm->index] = sm->type;
        }
    }
    return p;
}

/* Sync the program's held float uniforms with the device's register files
 * through the uniform map and mark every packed element that changed. The
 * copy is unconditional and the changed bit is folded in without a branch:
 * mispredicting "unchanged" per element cost more than storing all of them. */
static void sync_float_map(const umap_t *map, int count, const float (*src)[4], float *held,
    uint64_t changed[4])
{
    for (int k = 0; k < count; ++k) {
        const umap_t *m = &map[k];
        if (m->type != MOJOSHADER_UNIFORM_FLOAT) continue;
        const float *s = &src[m->index][0];
        float *d = &held[4 * m->packed];
        int base = m->packed;
        for (int i = 0; i < m->count; ++i) {
            uint64_t s0, s1, d0, d1;
            memcpy(&s0, s, 8); memcpy(&s1, s + 2, 8);
            memcpy(&d0, d, 8); memcpy(&d1, d + 2, 8);
            memcpy(d, &s0, 8); memcpy(d + 2, &s1, 8);
            uint64_t diff = (s0 ^ d0) | (s1 ^ d1);
            int dst = base + i;
            changed[dst >> 6] |= (uint64_t)(diff != 0) << (dst & 63);
            s += 4; d += 4;
        }
    }
}

static void sync_int_map(const umap_t *map, int count, const int32_t (*src)[4], int32_t *held, int *changed)
{
    for (int k = 0; k < count; ++k) {
        const umap_t *m = &map[k];
        if (m->type != MOJOSHADER_UNIFORM_INT) continue;
        for (int i = 0; i < m->count; ++i) {
            const int32_t *s = src[m->index + i];
            int32_t *d = held + 4 * (m->packed + i);
            if (memcmp(d, s, 16)) { memcpy(d, s, 16); *changed = 1; }
        }
    }
}

static void sync_bool_map(const umap_t *map, int count, const int32_t *src, int32_t *held, int *changed)
{
    for (int k = 0; k < count; ++k) {
        const umap_t *m = &map[k];
        if (m->type != MOJOSHADER_UNIFORM_BOOL) continue;
        for (int i = 0; i < m->count; ++i) {
            int32_t v = src[m->index + i] != 0;
            int dst = m->packed + i;
            if (held[dst] != v) { held[dst] = v; *changed = 1; }
        }
    }
}

static GLint element_location(GLuint prog, const char *name, GLint *locs, int index)
{
    if (locs[index] == -2) {
        char element[64];
        snprintf(element, sizeof element, "%s[%d]", name, index);
        locs[index] = glGetUniformLocation(prog, element);
    }
    return locs[index];
}

/* Upload only the runs of changed elements of a packed vec4 uniform array.
 * A run starting past element 0 goes to that element's own location (GLSL ES
 * does not promise consecutive ones); when the element is not addressable the
 * whole array goes from the base. Unchanged gaps of up to 8 elements inside a
 * run are uploaded with it rather than costing another GL call. */
static void upload_float_changed(GLuint prog, const char *name, GLint base, GLint *locs, const float *held,
    int count, const uint64_t changed[4])
{
    if (base < 0) return;
    int whole = 0, i = 0;
    while (i < count && !whole) {
        while (i < count && !((changed[i >> 6] >> (i & 63)) & 1u)) ++i;
        if (i >= count) break;
        int start = i, end = i, j = i + 1;
        for (;;) {
            while (j < count && !((changed[j >> 6] >> (j & 63)) & 1u)) ++j;
            if (j >= count || j - end > 8) break;
            end = j;
            ++j;
        }
        if (start == 0) glUniform4fv(base, end + 1, held);
        else {
            GLint loc = element_location(prog, name, locs, start);
            if (loc >= 0) glUniform4fv(loc, end - start + 1, held + 4 * start);
            else { glUniform4fv(base, count, held); whole = 1; }
        }
        i = end + 1;
    }
}

void d3d_shader_upload(d3d_device *dev, float half_x, float half_y, int alpha_func, float alpha_ref, uint32_t srgb)
{
    program_t *p = current_program;
    if (!p) return;
    if (p->uploaded_generation != d3d_constant_generation) {
        /* D3D9 limits: 256 vertex and 224 pixel float registers, 16 int and 16 bool each. */
        if (p->vs_f_count > 256 || p->ps_f_count > 256 || p->vs_i_count > 16 || p->ps_i_count > 16 ||
            p->vs_b_count > 16 || p->ps_b_count > 16)
            void_fatal("shader constants beyond the D3D9 register files (%d/%d/%d, %d/%d/%d)",
                p->vs_f_count, p->vs_i_count, p->vs_b_count, p->ps_f_count, p->ps_i_count, p->ps_b_count);
        uint64_t changed_vs[4] = {0, 0, 0, 0}, changed_ps[4] = {0, 0, 0, 0};
        int changed_vi = 0, changed_vb = 0, changed_pi = 0, changed_pb = 0;
        if (p->loc_vs_f >= 0 && p->vs_f_count) {
            sync_float_map(p->vs_map, p->vs_map_count, (const float (*)[4])dev->st.vs_f, p->vs_f, changed_vs);
            upload_float_changed(p->gl, "vs_uniforms_vec4", p->loc_vs_f, p->vs_f_loc, p->vs_f, p->vs_f_count, changed_vs);
        }
        if (p->loc_vs_i >= 0 && p->vs_i_count) {
            sync_int_map(p->vs_map, p->vs_map_count, (const int32_t (*)[4])dev->st.vs_i, p->vs_i, &changed_vi);
            if (changed_vi) glUniform4iv(p->loc_vs_i, p->vs_i_count, p->vs_i);
        }
        if (p->loc_vs_b >= 0 && p->vs_b_count) {
            sync_bool_map(p->vs_map, p->vs_map_count, dev->st.vs_b, p->vs_b, &changed_vb);
            if (changed_vb) glUniform1iv(p->loc_vs_b, p->vs_b_count, p->vs_b);
        }
        if (p->loc_ps_f >= 0 && p->ps_f_count) {
            sync_float_map(p->ps_map, p->ps_map_count, (const float (*)[4])dev->st.ps_f, p->ps_f, changed_ps);
            upload_float_changed(p->gl, "ps_uniforms_vec4", p->loc_ps_f, p->ps_f_loc, p->ps_f, p->ps_f_count, changed_ps);
        }
        if (p->loc_ps_i >= 0 && p->ps_i_count) {
            sync_int_map(p->ps_map, p->ps_map_count, (const int32_t (*)[4])dev->st.ps_i, p->ps_i, &changed_pi);
            if (changed_pi) glUniform4iv(p->loc_ps_i, p->ps_i_count, p->ps_i);
        }
        if (p->loc_ps_b >= 0 && p->ps_b_count) {
            sync_bool_map(p->ps_map, p->ps_map_count, dev->st.ps_b, p->ps_b, &changed_pb);
            if (changed_pb) glUniform1iv(p->loc_ps_b, p->ps_b_count, p->ps_b);
        }
        p->uploaded_generation = d3d_constant_generation;
    }
    if (p->loc_half >= 0 && (p->last_half[0] != half_x || p->last_half[1] != half_y)) {
        glUniform2f(p->loc_half, half_x, half_y);
        p->last_half[0] = half_x; p->last_half[1] = half_y;
    }
    if (p->loc_alpha_func >= 0 && p->last_alpha_func != alpha_func) {
        glUniform1i(p->loc_alpha_func, alpha_func);
        p->last_alpha_func = alpha_func;
    }
    if (p->loc_alpha_ref >= 0 && p->last_alpha_ref != alpha_ref) {
        glUniform1f(p->loc_alpha_ref, alpha_ref);
        p->last_alpha_ref = alpha_ref;
    }
    if (p->loc_srgb >= 0 && p->last_srgb != srgb) {
        glUniform1i(p->loc_srgb, (GLint)srgb);
        p->last_srgb = srgb;
    }
}

/* --------------------------------------------------- program prelinking */
/* A program is linked the first time a draw uses its pair of shaders, and on Adreno that link is
 * tens of milliseconds: the first rocket, explosion or vehicle of a match stalled its frame. The
 * pairs seen so far (userdata/ShaderCache/pairs.txt, plus the ones shipped in shader_pairs.c) are
 * kept as hashes of the two bytecodes and the variant; once the game has created both shaders of a
 * known pair -- while a map loads -- the program is linked right there (or loaded from the binary
 * cache) and the first draw finds it ready. A pair is never linked without both live shaders. */
#include <EGL/egl.h>
extern const uint64_t d3d_shipped_pairs[][3];
extern const uint32_t d3d_shipped_pair_count;

#define PAIR_BUCKETS 4096u
typedef struct { uint64_t vs, ps; uint32_t bgra; int alpha; uint32_t next_vs, next_ps; } pair_t;
typedef struct live_shader { uint64_t hash; d3d_shader *s; struct live_shader *next; } live_shader;
static pair_t *pairs;
static uint32_t pair_count, pair_cap, pair_vs_head[PAIR_BUCKETS], pair_ps_head[PAIR_BUCKETS];
static live_shader *live[PAIR_BUCKETS];
static int pairs_loaded;
static uint32_t prelinked, prelink_reported;
static uint64_t prelink_ns;

static uint64_t bytecode_hash(const d3d_shader *s)
{
    uint64_t h = 1469598103934665603ull;
    for (uint32_t i = 0; i < s->size; ++i) h = (h ^ s->bytecode[i]) * 1099511628211ull;
    return h;
}

static int pair_find(uint64_t vs, uint64_t ps, uint32_t bgra, int alpha)
{
    for (uint32_t i = pair_vs_head[vs % PAIR_BUCKETS]; i != UINT32_MAX; i = pairs[i].next_vs)
        if (pairs[i].vs == vs && pairs[i].ps == ps && pairs[i].bgra == bgra && pairs[i].alpha == alpha) return 1;
    return 0;
}

static int pair_add(uint64_t vs, uint64_t ps, uint32_t bgra, int alpha)
{
    if (pair_find(vs, ps, bgra, alpha)) return 0;
    if (pair_count == pair_cap) {
        uint32_t cap = pair_cap ? pair_cap * 2 : 1024;
        pair_t *grown = (pair_t *)realloc(pairs, (size_t)cap * sizeof *grown);
        if (!grown) return 0;
        pairs = grown; pair_cap = cap;
    }
    pair_t *e = &pairs[pair_count];
    e->vs = vs; e->ps = ps; e->bgra = bgra; e->alpha = alpha;
    e->next_vs = pair_vs_head[vs % PAIR_BUCKETS]; pair_vs_head[vs % PAIR_BUCKETS] = pair_count;
    e->next_ps = pair_ps_head[ps % PAIR_BUCKETS]; pair_ps_head[ps % PAIR_BUCKETS] = pair_count;
    ++pair_count;
    return 1;
}

static void pairs_load(void)
{
    if (pairs_loaded) return;
    pairs_loaded = 1;
    memset(pair_vs_head, 0xFF, sizeof pair_vs_head);
    memset(pair_ps_head, 0xFF, sizeof pair_ps_head);
    for (uint32_t i = 0; i < d3d_shipped_pair_count; ++i)
        pair_add(d3d_shipped_pairs[i][0], d3d_shipped_pairs[i][1], (uint32_t)(d3d_shipped_pairs[i][2] >> 8),
                 (int)(d3d_shipped_pairs[i][2] & 0xFF));
    uint32_t shipped = pair_count;
    const char *dir = void_cache_dir();
    if (dir) {
        char path[1100];
        snprintf(path, sizeof path, "%s/pairs.txt", dir);
        FILE *f = fopen(path, "r");
        unsigned long long vs, ps;
        unsigned bgra;
        int alpha;
        while (f && fscanf(f, "%llx %llx %x %d", &vs, &ps, &bgra, &alpha) == 4)
            pair_add(vs, ps, bgra, alpha);
        if (f) fclose(f);
    }
    void_log("[d3d9] program prelinking: %u shipped and %u recorded shader pairs", shipped, pair_count - shipped);
}

static void prelink_record(d3d_shader *vs, d3d_shader *ps, uint32_t bgra, int alpha)
{
    pairs_load();
    uint64_t hv = bytecode_hash(vs), hp = bytecode_hash(ps);
    const char *dir = void_cache_dir();
    if (!pair_add(hv, hp, bgra, alpha) || !dir) return;
    char path[1100];
    snprintf(path, sizeof path, "%s/pairs.txt", dir);
    FILE *f = fopen(path, "a");
    if (f) {
        fprintf(f, "%016llx %016llx %x %d\n", (unsigned long long)hv, (unsigned long long)hp, bgra, alpha);
        fclose(f);
    }
}

static d3d_shader *live_find(uint64_t hash, int pixel)
{
    for (live_shader *l = live[hash % PAIR_BUCKETS]; l; l = l->next)
        if (l->hash == hash && l->s->pixel == pixel) return l->s;
    return NULL;
}

static void prelink_forget(d3d_shader *s)
{
    if (!s->bytecode) return;
    uint64_t h = bytecode_hash(s);
    for (live_shader **l = &live[h % PAIR_BUCKETS]; *l; l = &(*l)->next)
        if ((*l)->s == s) { live_shader *dead = *l; *l = dead->next; free(dead); return; }
}

static void prelink_created(d3d_shader *s)
{
    pairs_load();
    uint64_t h = bytecode_hash(s);
    live_shader *l = (live_shader *)malloc(sizeof *l);
    if (!l) return;
    l->hash = h; l->s = s; l->next = live[h % PAIR_BUCKETS]; live[h % PAIR_BUCKETS] = l;
    if (eglGetCurrentContext() == EGL_NO_CONTEXT) return;   /* the render thread's: it runs this */
    uint64_t start = void_perf_now_ns();
    uint32_t linked = 0;
    uint32_t i = s->pixel ? pair_ps_head[h % PAIR_BUCKETS] : pair_vs_head[h % PAIR_BUCKETS];
    for (; i != UINT32_MAX; i = s->pixel ? pairs[i].next_ps : pairs[i].next_vs) {
        const pair_t *e = &pairs[i];
        if ((s->pixel ? e->ps : e->vs) != h) continue;
        d3d_shader *vs = s->pixel ? live_find(e->vs, 0) : s, *ps = s->pixel ? s : live_find(e->ps, 1);
        if (!vs || !ps || !vs->parse || !ps->parse) continue;
        uint32_t slot = program_hash(vs, ps, e->bgra, 0, e->alpha);
        program_t *p = programs[slot];
        while (p && !program_matches(p, vs, ps, e->bgra, 0, e->alpha))
            p = p->next;
        if (p) continue;
        p = link_program(vs, ps, e->bgra, 0, 0, 0, e->alpha);
        if (!p) continue;
        p->next = programs[slot];
        programs[slot] = p;
        ++linked;
    }
    if (!linked) return;
    /* link_program leaves its program bound; the draw path tracks what is. */
    glUseProgram(current_program ? current_program->gl : 0);
    prelinked += linked;
    prelink_ns += void_perf_now_ns() - start;
    if (prelinked - prelink_reported >= 50) {
        prelink_reported = prelinked;
        void_log("[d3d9] prelinked %u programs while loading (%.0f ms)", prelinked, (double)prelink_ns / 1e6);
    }
}

/* Bind the program for (vs, ps, D3DCOLOR inputs). bgra_of(usage, index) says
 * whether that input is fed by a D3DCOLOR element. */
int d3d_shader_bind2(d3d_device *dev, d3d_shader *vs, d3d_shader *ps, int (*bgra_of)(d3d_device *, int, int),
    int *attr_count, const int **attr_usage, const int **attr_index, uint32_t *ps_samplers, uint32_t *vs_samplers,
    const int **ps_types, const int **vs_types)
{
    if ((vs && !shader_type_ok(vs, 0)) || (ps && !shader_type_ok(ps, 1)) || (!vs && !ps)) return 0;
    uint32_t mask = 0, ff_id = 0, ff_samplers = 0;
    GLuint ff_gl = 0;
    {
        d3d_decl *decl = (d3d_decl *)dev->st.decl;
        int fast = decl && decl->indexed;
        for (int i = 0; vs && i < vs->parse->attribute_count && i < 16; ++i) {
            int usage = vs->parse->attributes[i].usage, index = vs->parse->attributes[i].index;
            int bgra = 0;
            if (fast && usage >= 0 && usage <= 13 && index >= 0 && index < 16) {
                unsigned slot = decl->lookup[usage][index];
                bgra = slot && decl->elements[slot - 1].type == 4;
            } else bgra = bgra_of(dev, usage, index);
            if (bgra) mask |= 1u << i;
        }
    }
    /* A missing shader is replaced by the fixed-function half for the current state. */
    if (!vs) ff_gl = d3d_ff_vertex_stage(dev, ps->source, &ff_id);
    else if (!ps) ff_gl = d3d_ff_pixel_stage(dev, vs->source, &ff_id, &ff_samplers);
    if ((!vs || !ps) && !ff_gl) return 0;
    int alpha_mode = ps ? alpha_test_mode(dev->st.rs) : 9;
    program_t *p = current_program;
    if (!program_matches(p, vs, ps, mask, ff_id, alpha_mode)) {
        uint32_t h = program_hash(vs, ps, mask, ff_id, alpha_mode);
        p = programs[h];
        while (p && !program_matches(p, vs, ps, mask, ff_id, alpha_mode)) p = p->next;
        if (!p) {
            p = link_program(vs, ps, mask, ff_gl, ff_id, ff_samplers, alpha_mode);
            if (!p) return 0;
            p->next = programs[h];
            programs[h] = p;
            if (vs && ps && !ff_id) prelink_record(vs, ps, mask, alpha_mode);
        }
    }
    if (current_program != p) glUseProgram(p->gl);
    current_program = p;
    if (!vs || !ps) d3d_ff_uniforms(dev, p->gl, !vs, !ps);
    *attr_count = p->attr_count;
    *attr_usage = p->attr_usage;
    *attr_index = p->attr_index;
    *ps_samplers = p->ps_sampler_mask;
    *vs_samplers = p->vs_sampler_mask;
    *ps_types = p->ps_sampler_type;
    *vs_types = p->vs_sampler_type;
    return 1;
}

int d3d_shader_bind(d3d_device *dev, d3d_shader *vs, d3d_shader *ps, uint32_t *attribute_mask,
    int *attribute_usage, int *attribute_index, int *attribute_count, int *needs_bgra)
{
    (void)dev; (void)vs; (void)ps; (void)attribute_mask; (void)attribute_usage; (void)attribute_index;
    (void)attribute_count; (void)needs_bgra;
    return 0;
}

void d3d_shader_forget_current(void) { current_program = NULL; }
void *d3d_shader_current(void) { return current_program; }

/* Frame tracing (d3d9_gl.c): the current program's vertex GLSL, once per
 * program, and the packed vertex constants it was given. */
void d3d_shader_trace(void)
{
    program_t *p = current_program;
    if (!p) return;
    d3d_device *dev = d3d_rt_device();
    for (unsigned slot = 0; dev && slot < 16; ++slot) if (p->ps_sampler_mask & (1u << slot)) {
        d3d_texture *t = (d3d_texture *)dev->st.textures[slot];
        const uint32_t *ss = dev->st.ss[slot];
        void_log("[trace]   sampler p%u texture=%u target=%X format=%u depth=%u levels=%u lod=%u mag=%u min=%u mip=%u maxMip=%u",
            slot, t ? t->gl : 0, t ? t->target : 0, t && t->fmt ? t->fmt->d3d : 0,
            t && t->fmt ? t->fmt->depth : 0, t ? t->levels : 0, t ? t->lod : 0,
            ss[5], ss[6], ss[7], ss[9]);
    }
    static program_t *shown[256];
    static int shown_count;
    int seen = 0;
    for (int i = 0; i < shown_count; ++i) if (shown[i] == p) seen = 1;
    if (!seen && shown_count < 256) {
        shown[shown_count++] = p;
        void_log("[trace]   program %u injected alpha mode %d", p->gl, p->alpha_mode);
        if (p->vs) void_log("[trace]   vertex GLSL of program %u:\n%s", p->gl, p->vs->source);
        if (p->ps) void_log("[trace]   pixel GLSL of program %u:\n%s", p->gl, p->ps->source);
    }
    char line[1024];
    size_t n = 0;
    line[0] = 0;
    for (int i = 0; i < p->vs_map_count && n < sizeof line - 64; ++i)
        n += (size_t)snprintf(line + n, sizeof line - n, " c%d x%d", p->vs_map[i].index, p->vs_map[i].count);
    void_log("[trace]   vs uniform map:%s", line);
    n = 0;
    line[0] = 0;
    for (int i = 0; i < p->vs_f_count && i < 8; ++i)
        n += (size_t)snprintf(line + n, sizeof line - n, " [%d](%g %g %g %g)", i, p->vs_f[4 * i], p->vs_f[4 * i + 1],
            p->vs_f[4 * i + 2], p->vs_f[4 * i + 3]);
    void_log("[trace]   vs uniforms:%s", line);
    n = 0;
    line[0] = 0;
    for (int i = 0; i < p->ps_map_count && n < sizeof line - 64; ++i)
        n += (size_t)snprintf(line + n, sizeof line - n, " c%d x%d", p->ps_map[i].index, p->ps_map[i].count);
    void_log("[trace]   ps uniform map:%s", line);
    n = 0;
    line[0] = 0;
    for (int i = 0; i < p->ps_f_count && i < 8; ++i)
        n += (size_t)snprintf(line + n, sizeof line - n, " [%d](%g %g %g %g)", i, p->ps_f[4 * i], p->ps_f[4 * i + 1],
            p->ps_f[4 * i + 2], p->ps_f[4 * i + 3]);
    void_log("[trace]   ps uniforms:%s", line);
}
