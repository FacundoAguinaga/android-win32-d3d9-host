/* What the Direct3D 9 on OpenGL ES files (d3d9_*.c) need from a host, for the 64-bit host: the 32-bit host gives
 * them com.h and host.h, this header gives them the same names over host64.h. The D3D9 files are shared by both
 * hosts and compiled apart from host64_android.c, with VOID_D3D9_HOST64 defined.
 *
 * The calling convention is Win64: `this` and the first three arguments in rcx, rdx, r8, r9, the rest on the
 * stack above the 32-byte home area. A method runs as an import shim (host64_d3d9gl.c), with the host lock held
 * and the thread's CPU in void_d3d64_cpu. ARG(i) is argument i (0 is `this`) cut to 32 bits, which is what an
 * integer argument is; ARGP(i) is the whole 64 bits, for pointers. Guest addresses are gva_t. */
#ifndef VOID_HOST64_D3D9GL_H
#define VOID_HOST64_D3D9GL_H

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include "host64.h"
#include "port_game.h"

typedef uint64_t gva_t;
typedef void (*void_fn)(void);

extern _Thread_local CPU *void_d3d64_cpu;
extern uint8_t *recomp_guest_base;
extern uint64_t void_d3d64_low;          /* the lowest guest address in use: anything below it (but 0) is no pointer */
_Noreturn void void_d3d64_bad_pointer(uint64_t va);

static inline uint64_t void_d3d64_arg(unsigned i)
{
    CPU *c = void_d3d64_cpu;
    switch (i) {
    case 0: return c->rcx;
    case 1: return c->rdx;
    case 2: return c->r8;
    case 3: return c->r9;
    default: {
        /* rsp holds the return address: argument i is at rsp + 8 + 8i. */
        uint64_t v;
        memcpy(&v, recomp_guest_base + c->rsp + 8u + 8u * i, 8);
        return v;
    }
    }
}

static inline void *void_d3d64_ptr(uint64_t va)
{
    if (__builtin_expect(va - 1u < void_d3d64_low - 1u, 0)) void_d3d64_bad_pointer(va);
    return recomp_guest_base + va;
}

#define ARG(i) ((uint32_t)void_d3d64_arg(i))
#define ARGP(i) void_d3d64_arg(i)
#define THIS_ ARGP(0)
#define GPTR(va) void_d3d64_ptr(va)
#define MEM8(va) (*(uint8_t *)GPTR(va))
#define MEM16(va) (*(uint16_t *)GPTR(va))
#define MEM32(va) (*(uint32_t *)GPTR(va))
#define MEM64(va) (*(uint64_t *)GPTR(va))
/* A pointer-sized guest store: an interface or a pointer the method hands back. */
#define GSTORE_PTR(va, v) (MEM64(va) = (uint64_t)(v))
#define GUEST_PTR_BYTES 8u
#define E_NOINTERFACE_ 0x80004002u

/* ---- COM objects: [vtable][host object] in guest memory, methods on import sentinels ---- */
typedef struct void_com_class {
    const char *name;
    int count;
    const void_fn *methods;
    gva_t vtable;         /* built on first use */
} void_com_class;

typedef struct void_com_object {
    void_com_class *cls;
    gva_t guest;          /* the guest object VA */
    int64_t refs;         /* the guest's references in the low half, the device's bindings above (COM_BIND) */
    void (*destroy)(struct void_com_object *);
} void_com_object;

gva_t void_com_vtable(void_com_class *cls);
gva_t void_com_wrap(void_com_object *object, void_com_class *cls, uint32_t extra_guest);
void *void_com_host(gva_t guest_this);
uint32_t void_com_addref(void_com_object *object);
uint32_t void_com_release(void_com_object *object);
/* A device binding (a set texture, stream, declaration, shader, render target, or a state block's): a private
 * reference, as in Direct3D 9, where Set* calls leave the count AddRef and Release report unchanged. The object
 * lives while it has either kind. */
void void_com_bind(void_com_object *object);
void void_com_unbind(void_com_object *object);

int void_guid_equal(gva_t guid_va, const uint8_t guid[16]);
void void_guid_format(gva_t guid_va, char out[40]);

#define COM_METHOD(prefix, name, nargs) \
    static uint32_t prefix##_##name##_impl(void); \
    static void prefix##_##name(void) { uint32_t _r = prefix##_##name##_impl(); void_d3d64_cpu->rax = _r; } \
    static uint32_t prefix##_##name##_impl(void)

#define COM_TODO(prefix, name) \
    static void prefix##_##name(void) { \
        void_log("[com] %s::%s is not implemented", #prefix, #name); \
        void_host64_fatal("unimplemented COM method " #prefix "::" #name); }

/* Run guest function `va` (a COM method) with arguments `args`; returns eax. */
uint32_t d3d_call_guest(gva_t va, int nargs, const gva_t *args);

/* ---- host services ---- */
enum {
    VOID_PERF_FILE_OPEN, VOID_PERF_FILE_MAP, VOID_PERF_FIND, VOID_PERF_FILE_READ,
    VOID_PERF_SHADER_COMPILE, VOID_PERF_PROGRAM_LINK, VOID_PERF_PROGRAM_CACHE, VOID_PERF_TEXTURE,
    VOID_PERF_COUNT
};
uint64_t void_perf_now_ns(void);
void void_perf_add(int kind, uint64_t ns, uint64_t bytes);
void void_perf_frame_end(uint32_t frame);
uint64_t void_monotonic_ns(void);
void void_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
_Noreturn void void_fatal(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
extern int void_verbose;
#define VLOG(...) do { if (void_verbose) void_log(__VA_ARGS__); } while (0)

gva_t void_galloc(uint64_t size);
void void_gfree(gva_t va);
int void_vm_readable(gva_t address, uint64_t size);
gva_t void_utf8_to_ga(const char *s, gva_t dst, uint32_t cap);

const char *void_data_dir(void);
const char *void_cache_dir(void);
void void_files_set_cache(const char *dir);

/* Waits on the render thread drop the host lock, as the 32-bit host's machine lock. */
void void_blocking_begin(void);
void void_blocking_end(void);
uint64_t void_lock_wait_ns(void);
void void_thunk_stats(uint32_t frames);

void void_window_client_size(gva_t hwnd, int *w, int *h);
int void_android_display_size(int *w, int *h);
int void_android_render_ready(void);
extern void (*recomp_yield_hook)(void);

/* The 32-bit host's call-site trace: absent here. */
#define ICALL_TRACE_SIZE 1
extern uint32_t g_icall_trace_idx, g_icall_from[1];

#endif
