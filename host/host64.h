/* The 64-bit host core: guest memory, the dispatcher and the import (HLE) boundary for x86-64 guests lifted by
 * generate64.py against cpu64.h. It is separate from the 32-bit host (host.h, recomp_types.h): a build uses one or
 * the other. Nothing here names a game.
 *
 * The call model, as the lifted code has it: `call` pushes the return address and runs dispatch(c, target) as an
 * ordinary C call; `ret` adjusts rsp and returns from the C function. So a host shim that stands in for an import
 * only has to compute, write rax/xmm0 and return; the dispatcher pops the return address afterwards.
 */
#ifndef HOST64_H
#define HOST64_H

#include "cpu64.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---- guest memory (host64_mem.c) ------------------------------------------------------------------------- */

#define VOID64_PAGE 4096ull

/* Reserve a guest window of `size` bytes (rounded to pages), inaccessible until committed, and publish it as
 * recomp_guest_base. Returns 0 on success. Once per process. */
int void_guest64_reserve(uint64_t size);
uint64_t void_guest64_size(void);
/* Host pointer for guest address `va`, or NULL when [va, va+len) is outside the window. */
void *void_guest64_ptr(uint64_t va, uint64_t len);

#define VOID64_PROT_NONE  0
#define VOID64_PROT_READ  1
#define VOID64_PROT_WRITE 2
#define VOID64_PROT_EXEC  4

/* Like void_guest64_ptr, but NULL unless every page of [va, va+len) is committed: what a shim uses for a pointer the
 * game passed, since a null or stale guest pointer is the game's bug, not the host's crash. */
void *void_guest64_mapped(uint64_t va, uint64_t len);

/* Make [va, va+size) usable (zero-filled) at exactly `va`; for the loader mapping an image. 0 on success. */
int void_vm64_commit(uint64_t va, uint64_t size, int prot);
int void_vm64_protect(uint64_t va, uint64_t size, int prot);
/* Hand pages back (zero-filled again on the next commit) and make them inaccessible. */
int void_vm64_decommit(uint64_t va, uint64_t size);

/* The dynamic region (VirtualAlloc with no address, heaps, stacks, TEBs) is [lo, hi) of the window. */
void void_vm64_set_arena(uint64_t lo, uint64_t hi);
/* Allocate `size` bytes (page-rounded) of zeroed memory in the arena, aligned to `align` (a power of two, at least
 * a page). Returns the guest address, or 0. Callers hold the host lock. */
uint64_t void_vm64_alloc(uint64_t size, uint64_t align, int prot);
/* Release an allocation made by void_vm64_alloc, by its base. Returns 0, or -1 if `va` is not a base. */
int void_vm64_free(uint64_t va);
/* The arena allocation that contains `va`: its base and size. 0 on success, -1 when `va` is in none. */
int void_vm64_region(uint64_t va, uint64_t *base, uint64_t *size);
/* Size of the allocation whose base is `va`, or 0. */
uint64_t void_vm64_size(uint64_t va);

/* ---- TEB, stacks and per-thread CPU (host64_teb.c) --------------------------------------------------------- */

/* x64 Windows TEB offsets the guest reads through gs: (not the 32-bit ones). */
#define TEB64_STACK_BASE   0x08
#define TEB64_STACK_LIMIT  0x10
#define TEB64_SELF         0x30
#define TEB64_PID          0x40
#define TEB64_TID          0x48
#define TEB64_TLS_POINTER  0x58   /* ThreadLocalStoragePointer: base of the image TLS blocks, for __declspec(thread) */
#define TEB64_PEB          0x60
#define TEB64_LAST_ERROR   0x68
#define TEB64_DEALLOC_STACK 0x1478
#define TEB64_TLS_SLOTS    0x1480 /* TlsSlots[64] */
#define TEB64_TLS_EXPANSION 0x1780
#define TEB64_SIZE         0x2000
#define PEB64_SIZE         0x1000

typedef struct void_thread64 {
    CPU *cpu;                     /* this thread's registers, 16-byte aligned */
    uint64_t teb, stack_base, stack_limit, stack_alloc;   /* guest addresses; stack_base is the high end */
    uint64_t stack_size;
    uint64_t tls_array;           /* the thread's implicit TLS blocks (gs:[0x58]), 0 when no image has any */
    uint32_t tid;
} void_thread64_t;

struct void_pe64;
/* Implicit thread-local storage (the PE TLS directory: __declspec(thread)). Register each mapped image that has a TLS
 * directory before creating threads: it gets its index (written where the image asked) and every new thread gets a
 * copy of the image's template. Returns 0, or -1 when the directory is unusable. */
int void_tls64_add_image(const struct void_pe64 *pe);
/* Run the TLS callbacks of every registered image (reason 1 = process attach, 2 = thread attach, 3 = thread
 * detach, 0 = process detach) on thread `t`. */
void void_tls64_callbacks(void_thread64_t *t, uint32_t reason);

/* One PEB for the process (allocated on first use). Returns its guest address, 0 on failure. */
uint64_t void_peb64(void);
/* Create a thread record: a TEB and a stack in the arena, a CPU in the x87/SSE state Windows starts a thread in, rsp
 * at the top of the stack with 32 bytes of shadow space and a 16-byte-aligned frame as at a function entry. */
void_thread64_t *void_thread64_create(uint64_t stack_size, uint32_t tid);
void void_thread64_destroy(void_thread64_t *t);
/* Make `t` the running guest thread of the calling host thread (sets recomp_gs_base, and returns the record). */
void void_thread64_enter(void_thread64_t *t);
void_thread64_t *void_thread64_current(void);

/* ---- dispatch and the import boundary (host64_dispatch.c) ------------------------------------------------ */

/* Layout-compatible with recomp_entry_t / hle_import_t of the generated recomp_dispatch.h (each module has its own
 * copy of those, so the host cannot include them); callers cast the generated arrays. */
typedef struct { uint64_t va; void (*fn)(CPU *); } void_entry64_t;
typedef struct { uint64_t slot; const char *dll; const char *name; } void_import64_t;

/* Add a module's dispatch table (sorted by va, as emitted). The table must outlive the process. */
int void_dispatch64_add(const void_entry64_t *table, uint32_t count);

/* An import shim: reads its arguments from c (rcx, rdx, r8, r9, then the stack at rsp+0x28...), leaves the result
 * in rax (or xmm0) and returns. The dispatcher pops the return address afterwards. */
typedef void (*void_shim64_fn)(CPU *c);
void void_shim64_register(const char *dll, const char *name, void_shim64_fn fn);

/* Bind one module's imports: the loader has written sentinel(i) = base + i*stride into IAT slot i. An import with no
 * registered shim is bound to a stub that logs the DLL and name and stops. Returns the number left unresolved. */
int void_hle64_bind(const void_import64_t *imports, uint32_t count, uint64_t base, uint64_t stride);

/* The address the host pushes before running guest code from host code. */
#define VOID64_HOST_RETURN 0xE5E1FFF0ull

/* Run guest function `va` on the thread's CPU `c` with Win64 arguments: integer args in rcx/rdx/r8/r9 then the
 * stack; an argument whose bit is set in `float_mask` (bit i = argument i, i < 4) goes to xmm_i as a double.
 * Returns rax. The caller's registers are preserved. */
uint64_t void_call_guest64(CPU *c, uint64_t va, const uint64_t *args, int nargs, unsigned float_mask);

/* What the dispatcher and recomp_todo end in. The default logs to stderr and aborts; a test installs a handler
 * that longjmps. */
void void_host64_set_fatal(void (*fn)(const char *msg));
/* Stop through the installed handler (shims use it for states the host cannot continue from). */
void void_host64_fatal(const char *msg);
int void_dispatch64_history(uint64_t *out, int max);   /* the last guest call targets, oldest first; returns how many */

/* ---- PE32+ loader (host64_pe.c) ------------------------------------------------------------------------- */

typedef struct void_pe64 {
    uint64_t base, size, entry;            /* entry is 0 for an image without one */
    uint32_t export_rva, export_size, pdata_rva, pdata_size, tls_rva, tls_size;
    uint32_t imports_bound;
} void_pe64_t;

/* Move an x86-64 image file in memory to `new_base`, as Windows' loader does: every DIR64 relocation and the header's
 * ImageBase change, nothing else (the result equals tools/pe_rebase.py's). Returns 0, or -1 with *err set. */
int void_pe64_rebase(uint8_t *file, size_t size, uint64_t new_base, const char **err);
/* Map `file` (an x86-64 image already rebased to `expected_base`) into the guest window. `imports` is the lifter's
 * table for this image, sorted by IAT slot; every slot gets sentinel hle_base + index * hle_stride, and the table
 * and the image's import directory must list the same slots. Returns 0, or -1 with *err set. */
int void_pe64_map(const uint8_t *file, size_t size, uint64_t expected_base, const void_import64_t *imports,
                  uint32_t nimports, uint64_t hle_base, uint64_t hle_stride, void_pe64_t *out, const char **err);
/* An export of a mapped image by name (ordinal ignored) or, with name NULL, by ordinal. 0 if absent or forwarded. */
uint64_t void_pe64_export(const void_pe64_t *m, const char *name, uint32_t ordinal);

/* ---- guest heap (host64_heap.c) -------------------------------------------------------------------------- */

/* malloc-style allocator for guest memory, 16-byte aligned, on top of the arena. Size classes up to 128 KiB come from
 * 1 MiB chunks and are recycled; larger blocks are arena allocations of their own. Callers hold the host lock. */
uint64_t void_heap64_alloc(uint64_t size, int zero);
int void_heap64_free(uint64_t va);                 /* -1 when va was not returned by void_heap64_alloc */
uint64_t void_heap64_size(uint64_t va);            /* usable size, 0 when unknown */
uint64_t void_heap64_realloc(uint64_t va, uint64_t size, int zero);

/* ---- kernel32 and friends (host64_kernel32.c) ------------------------------------------------------------- */

/* Register the shims of this file with the dispatcher. Call before void_hle64_bind. */
void void_kernel32_64_register(void);

/* Standard handles, console, environment and code-page conversion calls (host64_io.c). */
void void_io64_register(void);
void void_files64_register(void);                 /* kernel objects and files: handle table, CreateFile*, events, mutexes, waits */
/* Where the guest's Windows paths land: <guest_root> (e.g. "C:\Games\Game") maps to <host_root>, <guest_home> to
 * <host_data>; call before running guest code. */
void void_files64_set_roots(const char *guest_root, const char *host_root, const char *guest_home, const char *host_data);
void void_files64_set_cwd(const char *guest_dir);   /* the guest's current directory, e.g. the game's bin folder */
void void_ole64_register(void);                   /* ole32, oleaut32, usp10, wsock32, xinput1_4: GUIDs and BSTRs work, services report absent */
void void_user32_64_register(void);               /* user32, gdi32 and advapi32 pieces: windows, messages, metrics */
void void_window64_set_screen(int32_t w, int32_t h);
int void_window64_post(uint64_t hwnd, uint32_t msg, uint64_t wp, uint64_t lp);   /* platform input and events; -1 when the queue is full */
void void_input64_attach(void);                  /* a platform backend feeds input: GetMessage waits for it instead of stopping */
void void_input64_key(uint32_t vk, int down);     /* a Windows virtual-key code */
void void_input64_mouse(int32_t x, int32_t y, uint32_t buttons);   /* client pixels; buttons: bit 0 left, 1 right, 2 middle */
void void_input64_pointer(float nx, float ny, uint32_t buttons);  /* fractions of the surface, scaled to the main window */
void void_input64_gamepad(int present, uint32_t buttons, uint32_t lt, uint32_t rt, int32_t lx, int32_t ly, int32_t rx, int32_t ry);   /* XInput units, sticks up positive */

/* Stand-ins for third-party DLLs the host does not run (crash reporting) (host64_thirdparty.c). */
void void_thirdparty64_register(void);

/* The imported part of the C runtime: start-up tables, atexit, errno, secure string copies, qsort_s, memory blocks,
 * OpenMP locks (host64_crt.c). */
void void_crt64_register(void);

/* The command line GetCommandLineA/W return, and what ExitProcess / TerminateProcess do (default: exit). */
void void_process64_set_command_line(const char *line);
void void_process64_set_exit(void (*fn)(uint32_t code));

/* Called before every import is entered (shim, lifted export or missing), with its DLL and name. For tracing. */
void void_host64_set_trace(void (*fn)(const char *dll, const char *name));

/* True when some registered shim belongs to DLL `name` (lowercase). */
int void_shim64_has_dll(const char *name);

/* ---- module list (host64_modules.c) ----------------------------------------------------------------------- */

struct void_pe64;
/* Record a mapped image under its file name (what other images import it by). Returns its index, -1 when full. */
int void_modules64_add(const char *file_name, const char *path, const struct void_pe64 *pe, int is_exe);
/* Register GetModuleHandle*, GetProcAddress, LoadLibraryExW and friends. */
void void_modules64_register(void);
/* Export of a mapped module by DLL and name; pass to void_hle64_set_resolver. */
uint64_t void_modules64_resolve(const char *dll, const char *name);

/* A callable sentinel for (dll, name), for GetProcAddress: the shim, a lifted export, or a stub that stops naming
 * the import when called. The same pair always gives the same address. 0 when the table is full. */
uint64_t void_hle64_dynamic(const char *dll, const char *name);
/* Direct3D 9 (host64_d3d9.c): Direct3DCreate9 and the guest's COM objects over the native bridge. */
void void_d3d9_64_register(void);
/* Direct3D 9 on OpenGL ES (host64_d3d9gl.c and the shared d3d9_*.c), for VOID_RENDERER=gles: the data folder, the
 * lowest guest address in use (pointers below it are reported as bad), then Direct3DCreate9 through it. */
void void_d3d9gl64_setup(const char *data_dir, uint64_t lowest_guest);
uint64_t void_d3d9gl64_create9(CPU *c, uint32_t sdk);

/* ---- guest threads and the host lock (host64_sched.c) ----
 * Guest threads run lifted code in parallel. Host state is guarded by one recursive host lock: dispatch() holds it
 * around every shim and void_call_guest64 drops it for the guest call. Blocking is "wait until ready(arg) is true"
 * (tested with the host lock held, so it may read any guest or host64 state but must not call the scheduler);
 * whatever could make a predicate true calls void_sched64_notify(). Timeouts are in milliseconds, UINT64_MAX waits
 * forever. */
uint64_t void_host64_lock(void);                 /* recursive; returns ns waited when HOST64_GATES is on, else 0 */
void void_host64_unlock(void);
int void_host64_unlock_all(void);                /* releases every level this thread holds; returns how many */
void void_host64_relock(int depth);              /* takes the lock back at that depth (0: nothing) */
int void_host64_locked(void);                    /* this thread's depth, 0 when it does not hold the lock */
uint64_t void_host64_now_ns(void);
uint64_t void_host64_lock_wait_ns(void);         /* time all threads waited for the lock since the last call */
extern int void_host64_gates;                    /* HOST64_GATES: per-shim calls and lock times */
void void_dispatch64_gates_report(void (*log)(const char *line));
uint64_t void_dispatch64_imports(void);          /* imports called so far, all threads (approximate while running);
                                                  * imports a call site's cache runs directly are not counted */
uint64_t void_dispatch64_main_calls(void);       /* calls that reached the dispatcher on the first guest thread:
                                                  * dispatch() and call-site cache misses */
void void_dispatch64_thread_end(CPU *c);         /* frees the thread's dispatch cache */
struct void_hthread;
void void_sched64_register(void);                /* CreateThread, Sleep, ...: after void_sched64_init */
void void_sched64_init(void);                    /* the calling thread becomes the first guest thread */
int void_sched64_wait(int (*ready)(void *), void *arg, uint64_t timeout_ms);   /* 1 ready, 0 timed out */
void void_sched64_notify(void);
/* The same, for waits that name what they wait on (keys: addresses of locks, event objects) and for changes of one
 * such thing: a change nobody waits for then wakes nobody. */
int void_sched64_wait_keys(int (*ready)(void *), void *arg, uint64_t timeout_ms, const uint64_t *keys, int nkeys);
void void_sched64_notify_key(uint64_t key);
void void_sched64_notify_async(void);              /* the same from a host thread that does not hold the host lock */
void void_sched64_yield(void);                     /* drops the host lock across the yield */
void void_sched64_sleep(uint32_t ms);
extern int void_sched64_multi;                   /* more than one guest thread is alive */
/* Called for every new thread (attach 1) and every ending one (attach 0): the harness runs DllMain from here. */
extern void (*void_sched64_thread_hook)(void_thread64_t *t, int attach);
int void_hthread_exited(const struct void_hthread *h);
uint32_t void_hthread_exit_code(const struct void_hthread *h);
/* The handle table (host64_files.c): a handle for a thread record, and back. */
uint64_t void_handle64_new_thread(struct void_hthread *h);
struct void_hthread *void_handle64_thread(uint64_t handle);

/* FMOD without an audio device (host64_fmod.c). */
void void_fmod64_register(void);
void void_audio64_register(void);                 /* winmm and msacm32 for an audio library, and the WASAPI device */
uint64_t void_audio64_enumerator(void);          /* a new IMMDeviceEnumerator (CoCreateInstance), 0 when out of memory */
int void_audio64_is_enumerator(const uint8_t *clsid);   /* CLSID_MMDeviceEnumerator */
void void_files64_set_event_async(uint64_t handle);   /* SetEvent from a host thread */
/* A guest path as a host path (host64_files.c); 0 when it lies outside the mapped folders. */
int void_files64_resolve(const char *guest, char *host, size_t cap);
/* A whole file by its guest path, from the game's folder or the stored ZIP the game is played from; NULL if neither
 * has it. The caller frees it. */
uint8_t *void_files64_read(const char *guest, size_t *size);

/* D3DX 9 (host64_d3dx.c). */
void void_d3dx64_register(void);
void void_fx64_register(void);
/* hlsl_vkd3d.c: HLSL to Direct3D 9 bytecode (vkd3d-shader). The desktop runner links it too. */
int void_hlsl_compile(const char *source, size_t size, const char *entry, const char *profile, uint32_t flags,
    const char *const *macro_names, const char *const *macro_values, unsigned macro_count,
    const char *const *include_names, const unsigned char *const *include_data, const uint32_t *include_sizes,
    unsigned include_count, void **code, size_t *code_size, char **messages);
int void_hlsl_preprocess(const char *source, size_t size,
    const char *const *macro_names, const char *const *macro_values, unsigned macro_count,
    const char *const *include_names, const unsigned char *const *include_data, const uint32_t *include_sizes,
    unsigned include_count, char **text, size_t *text_size, char **messages);

/* The import sentinel the shim now running was called through: lets one shim serve many imports (COM method tables). */
uint64_t void_dispatch64_import_target(CPU *c);

/* Resolve an import that no shim answers to the export of a lifted module (cross-module call). Returns the guest
 * address, or 0. Set before void_hle64_bind. */
void void_hle64_set_resolver(uint64_t (*fn)(const char *dll, const char *name));

#ifdef __cplusplus
}
#endif
#endif
