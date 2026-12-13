/* The 64-bit host's side of Direct3D 9 on OpenGL ES (VOID_RENDERER=gles): guest COM objects whose methods are the
 * shared d3d9_*.c implementations, and the host services those files take from the 32-bit host (host64_d3d9gl.h).
 * Compiled as its own translation unit with the D3D9 files; host64_android.c calls void_d3d9gl64_register and
 * routes Direct3DCreate9 here when the renderer is gles.
 *
 * A guest object is 16 bytes of guest memory: the vtable VA and the host object. Each vtable slot is an import
 * sentinel (void_hle64_dynamic "d3d9gl", "<interface>#<slot>") bound to one thunk, which finds the method by the
 * sentinel and runs it with the thread's CPU in void_d3d64_cpu. Shims run under the host lock, so the object
 * table, the guest heap and the vtables need no lock of their own. */
#define VOID_D3D9_HOST64 1
#include "host64_d3d9gl.h"
#include "input.h"
#include <stdarg.h>
#include <sys/stat.h>
#include <time.h>

_Thread_local CPU *void_d3d64_cpu;
uint64_t void_d3d64_low = 1;
int void_verbose;
void (*recomp_yield_hook)(void);
uint32_t g_icall_trace_idx, g_icall_from[1];
/* The shader pairs to link ahead of time: a game that records them ships android/game/shader_pairs.c, which the
 * build compiles in place of these. */
__attribute__((weak)) const uint64_t d3d_shipped_pairs[1][3];
__attribute__((weak)) const uint32_t d3d_shipped_pair_count = 0;


_Noreturn void void_d3d64_bad_pointer(uint64_t va)
{
    char text[96];
    snprintf(text, sizeof text, "Direct3D 9 (gles): guest pointer 0x%llx is below every module", (unsigned long long)va);
    void_log("%s", text);
    void_host64_fatal(text);
    abort();
}

/* ---- logging and time ---- */
extern void void_host64_log_line(const char *line);   /* host64_android.c */

void void_log(const char *fmt, ...)
{
    char line[1024];
    va_list args;
    va_start(args, fmt);
    vsnprintf(line, sizeof line, fmt, args);
    va_end(args);
    void_host64_log_line(line);
}

_Noreturn void void_fatal(const char *fmt, ...)
{
    char line[1024];
    va_list args;
    va_start(args, fmt);
    vsnprintf(line, sizeof line, fmt, args);
    va_end(args);
    void_host64_log_line(line);
    void_host64_fatal(line);
    abort();
}

uint64_t void_monotonic_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}
uint64_t void_perf_now_ns(void) { return void_monotonic_ns(); }
void void_perf_add(int kind, uint64_t ns, uint64_t bytes) { (void)kind; (void)ns; (void)bytes; }
void void_thunk_stats(uint32_t frames) { (void)frames; }

/* ---- what the 32-bit host's post effects and power hints do: nothing here ---- */
int void_postfx_draw(gva_t device, unsigned slot, const uint32_t *args, uint32_t *result)
{
    (void)device; (void)slot; (void)args; (void)result;
    return 0;
}
void void_postfx_present(gva_t device) { (void)device; }
void void_postfx_reset(gva_t device) { (void)device; }
void void_adpf_work_end(void) {}

/* ---- guest memory ---- */
gva_t void_galloc(uint64_t size) { return void_heap64_alloc(size ? size : 1, 1); }
void void_gfree(gva_t va) { if (va) void_heap64_free(va); }
int void_vm_readable(gva_t address, uint64_t size) { return address && void_guest64_mapped(address, size) != NULL; }

gva_t void_utf8_to_ga(const char *s, gva_t dst, uint32_t cap)
{
    char *out = cap ? (char *)void_guest64_mapped(dst, cap) : NULL;
    if (!out) return dst;
    size_t n = strlen(s);
    if (n >= cap) n = cap - 1;
    memcpy(out, s, n);
    out[n] = 0;
    return dst;
}

/* ---- folders ---- */
static char g_data_dir[1024], g_cache_dir[1100];
const char *void_data_dir(void) { return g_data_dir; }
const char *void_cache_dir(void) { return g_cache_dir[0] ? g_cache_dir : NULL; }
void void_files_set_cache(const char *dir) { snprintf(g_cache_dir, sizeof g_cache_dir, "%s", dir ? dir : ""); }

/* ---- the host lock around waits on the render thread ---- */
static _Thread_local int g_blocking, g_blocking_depth;
void void_blocking_begin(void)
{
    if (g_blocking++ == 0) g_blocking_depth = void_host64_unlock_all();
}
void void_blocking_end(void)
{
    if (--g_blocking == 0) void_host64_relock(g_blocking_depth);
}
int void_machine_is_owned(void) { return void_host64_locked() > 0; }

/* ---- windows ---- */
void void_window_client_size(gva_t hwnd, int *w, int *h)
{
    (void)hwnd;
    void_input_screen_size(w, h);
}

/* ---- COM ---- */
#define SLOT_TABLE 2048u
static struct { uint64_t va; void_com_class *cls; int slot; } g_slots[SLOT_TABLE];
static unsigned slot_hash(uint64_t va) { return (unsigned)((va >> 3) * 2654435761u) & (SLOT_TABLE - 1); }

static void gl_com_thunk(CPU *c)
{
    uint64_t va = void_dispatch64_import_target(c);
    unsigned h = slot_hash(va);
    for (unsigned n = 0; n < SLOT_TABLE && g_slots[h].va; n++, h = (h + 1) & (SLOT_TABLE - 1)) {
        if (g_slots[h].va != va) continue;
        CPU *outer = void_d3d64_cpu;
        void_d3d64_cpu = c;
        g_slots[h].cls->methods[g_slots[h].slot]();
        void_d3d64_cpu = outer;
        return;
    }
    void_host64_fatal("Direct3D 9 (gles): unknown method sentinel");
}

gva_t void_com_vtable(void_com_class *cls)
{
    if (cls->vtable) return cls->vtable;
    gva_t vt = void_heap64_alloc(8ull * (uint64_t)cls->count, 1);
    uint64_t *p = vt ? (uint64_t *)void_guest64_mapped(vt, 8ull * (uint64_t)cls->count) : NULL;
    if (!p) void_host64_fatal("Direct3D 9 (gles): cannot allocate a vtable");
    for (int i = 0; i < cls->count; ++i) {
        char *name = (char *)malloc(96);
        if (!name) abort();
        snprintf(name, 96, "%s#%d", cls->name, i);
        void_shim64_register("d3d9gl", name, gl_com_thunk);
        uint64_t sentinel = void_hle64_dynamic("d3d9gl", name);
        if (!sentinel) void_host64_fatal("import sentinel table full (Direct3D 9 vtable)");
        unsigned h = slot_hash(sentinel);
        while (g_slots[h].va && g_slots[h].va != sentinel) h = (h + 1) & (SLOT_TABLE - 1);
        g_slots[h].va = sentinel; g_slots[h].cls = cls; g_slots[h].slot = i;
        p[i] = sentinel;
    }
    cls->vtable = vt;
    return vt;
}

/* The guest half is [vtable][table index][mark]: the host object is found through the index in a host-side table,
 * never through a pointer kept in guest memory, which the guest can write (a stray byte there would make the host
 * free a wrong pointer). The back-pointer check rejects stale objects; a changed mark is logged, since it means
 * something wrote into the object's header. */
#define GUEST_HEADER 16u
#define GUEST_MARK 0x9D3D0C0Fu
#define MAX_OBJECTS 65536u
static void_com_object *objects[MAX_OBJECTS];
static uint32_t object_hint = 1;
static pthread_mutex_t com_lock = PTHREAD_MUTEX_INITIALIZER;

gva_t void_com_wrap(void_com_object *object, void_com_class *cls, uint32_t extra_guest)
{
    gva_t guest = void_heap64_alloc(GUEST_HEADER + extra_guest, 1);
    uint8_t *g = guest ? (uint8_t *)void_guest64_mapped(guest, GUEST_HEADER) : NULL;
    if (!g) void_host64_fatal("Direct3D 9 (gles): COM object allocation failed");
    pthread_mutex_lock(&com_lock);
    uint32_t index = 0;
    for (uint32_t n = 0; n < MAX_OBJECTS; ++n) {
        uint32_t i = (object_hint + n) % MAX_OBJECTS;
        if (i && !objects[i]) { index = i; break; }
    }
    if (!index) void_host64_fatal("Direct3D 9 (gles): COM object table full");
    objects[index] = object;
    object_hint = index + 1;
    pthread_mutex_unlock(&com_lock);
    object->cls = cls;
    object->guest = guest;
    object->refs = 1;
    uint64_t vt = void_com_vtable(cls);
    uint32_t mark = GUEST_MARK;
    memcpy(g, &vt, 8);
    memcpy(g + 8, &index, 4);
    memcpy(g + 12, &mark, 4);
    return guest;
}

static void_com_object *com_lookup(gva_t guest, uint32_t *index_out)
{
    const uint8_t *g = guest ? (const uint8_t *)void_guest64_mapped(guest, GUEST_HEADER) : NULL;
    if (!g) return NULL;
    uint32_t index, mark;
    memcpy(&index, g + 8, 4);
    memcpy(&mark, g + 12, 4);
    void_com_object *object = index && index < MAX_OBJECTS ? __atomic_load_n(&objects[index], __ATOMIC_ACQUIRE) : NULL;
    if (!object || object->guest != guest) return NULL;
    if (mark != GUEST_MARK) {
        static int reported;
        if (reported++ < 16)
            void_log("[d3d9] the header of %s object 0x%llx was written by someone else (mark %08X)",
                     object->cls ? object->cls->name : "?", (unsigned long long)guest, mark);
        uint32_t fixed = GUEST_MARK;
        memcpy((uint8_t *)g + 12, &fixed, 4);
    }
    if (index_out) *index_out = index;
    return object;
}

void *void_com_host(gva_t guest)
{
    void_com_object *object = com_lookup(guest, NULL);
    if (!object) {
        void_log("[d3d9] COM call on 0x%llx, which is no live object", (unsigned long long)guest);
        void_host64_fatal("Direct3D 9 (gles): COM call on an invalid or released object");
    }
    return object;
}

#define COM_PUBLIC 0xFFFFFFFFll
#define COM_BIND (1ll << 32)

static void com_destroy(void_com_object *object);

uint32_t void_com_addref(void_com_object *object)
{
    return (uint32_t)(__atomic_add_fetch(&object->refs, 1, __ATOMIC_RELAXED) & COM_PUBLIC);
}

uint32_t void_com_release(void_com_object *object)
{
    int64_t old = __atomic_load_n(&object->refs, __ATOMIC_RELAXED), now;
    do {
        if (!(old & COM_PUBLIC)) {          /* more Releases than references: Direct3D 9 would not survive it either */
            static int reported;
            if (reported++ < 16)
                void_log("[d3d9] Release of a %s object nobody holds (0x%llx)", object->cls ? object->cls->name : "?",
                         (unsigned long long)object->guest);
            return 0;
        }
        now = old - 1;
    } while (!__atomic_compare_exchange_n(&object->refs, &old, now, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED));
    if (!now) com_destroy(object);
    return (uint32_t)(now & COM_PUBLIC);
}

void void_com_bind(void_com_object *object) { __atomic_add_fetch(&object->refs, COM_BIND, __ATOMIC_RELAXED); }

void void_com_unbind(void_com_object *object)
{
    if (!__atomic_sub_fetch(&object->refs, COM_BIND, __ATOMIC_ACQ_REL)) com_destroy(object);
}

static void com_destroy(void_com_object *object)
{
    gva_t guest = object->guest;
    uint8_t *g = (uint8_t *)void_guest64_mapped(guest, GUEST_HEADER);
    if (g) {
        uint32_t index;
        memcpy(&index, g + 8, 4);
        pthread_mutex_lock(&com_lock);
        if (index && index < MAX_OBJECTS && objects[index] == object) objects[index] = NULL;
        pthread_mutex_unlock(&com_lock);
        memset(g, 0, GUEST_HEADER);
    }

    void_heap64_free(guest);
    if (object->destroy) object->destroy(object);
    else free(object);
}


int void_guid_equal(gva_t guid_va, const uint8_t guid[16])
{
    const void *g = guid_va ? void_guest64_mapped(guid_va, 16) : NULL;
    return g && !memcmp(g, guid, 16);
}

void void_guid_format(gva_t g, char out[40])
{
    const uint8_t *b = g ? (const uint8_t *)void_guest64_mapped(g, 16) : NULL;
    if (!b) { strcpy(out, "(null)"); return; }
    uint32_t d1; uint16_t d2, d3;
    memcpy(&d1, b, 4); memcpy(&d2, b + 4, 2); memcpy(&d3, b + 6, 2);
    snprintf(out, 40, "{%08X-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X}", d1, d2, d3, b[8], b[9], b[10], b[11], b[12],
        b[13], b[14], b[15]);
}

uint32_t d3d_call_guest(gva_t va, int nargs, const gva_t *args)
{
    return (uint32_t)void_call_guest64(void_d3d64_cpu, va, args, nargs, 0);
}

/* ---- start ---- */
gva_t d3d_gl_create9(uint32_t sdk);   /* d3d9_device.c */
uint64_t void_d3d9gl64_create9(CPU *c, uint32_t sdk)
{
    CPU *outer = void_d3d64_cpu;
    void_d3d64_cpu = c;
    gva_t r = d3d_gl_create9(sdk);
    void_d3d64_cpu = outer;
    return r;
}

void void_d3d9gl64_setup(const char *data_dir, uint64_t lowest_guest)
{
    snprintf(g_data_dir, sizeof g_data_dir, "%s", data_dir);
    snprintf(g_cache_dir, sizeof g_cache_dir, "%s/glcache", data_dir);
    mkdir(g_cache_dir, 0755);
    void_d3d64_low = lowest_guest ? lowest_guest : 1;
    const char *v = getenv("VOID_VERBOSE");
    void_verbose = v && *v && *v != '0';
}
