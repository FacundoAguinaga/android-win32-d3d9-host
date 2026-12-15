/* Guest threads, the machine lock, handles and Win32 synchronization.
 *
 * One host pthread per guest thread. Only the thread holding the machine runs
 * lifted code or touches the global register file; a host call that blocks
 * releases the machine around the wait (void_blocking_begin/end), and lifted
 * loops hand it over periodically (recomp_yield_hook), as native32 did on
 * Windows. The lock is a FIFO ticket lock so a yield really passes the
 * machine to a waiting thread instead of re-acquiring it immediately. */
#define _GNU_SOURCE
#include "host.h"
#include <signal.h>
#include <dirent.h>
#include <sys/syscall.h>
#include <errno.h>
#include <sched.h>
#include <setjmp.h>
#include <time.h>
#include <unistd.h>

#define TLS_SLOTS 1088
#define STATIC_TLS_MODULES 64
#define GUEST_STACK_DEFAULT (1u << 20)
#define HOST_STACK_SIZE PORT_HOST_STACK_SIZE

struct void_thread {
    void_regs regs;
    int depth;
    uint32_t id;
    uint32_t tib, peb;
    uint32_t stack_lo, stack_hi;
    uint32_t last_error;
    uint32_t tls[TLS_SLOTS];
    uint32_t static_tls;
    void_object *object;
    uint32_t start, param;
    uint32_t exit_code;
    uint32_t affinity_mask, virtual_cpu;
    int suspended;
    int guest_owned;                 /* created by CreateThread */
    jmp_buf exit_jb;
    int exit_armed;
    pthread_t pt;
    struct void_thread *next_thread;   /* every guest thread, for TLS slot resets */
    /* What the thread waits for while it has released the machine (the stall watchdog reads these). */
    volatile int blocked;
    const char *why;
    uint32_t why_arg, why_ret, why_func;
};

static struct void_thread *all_threads;
static pthread_mutex_t threads_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_once_t cpu_model_once = PTHREAD_ONCE_INIT;
static uint32_t guest_cpu_count, guest_system_mask, guest_process_mask;

static void cpu_model_init(void)
{
    long count = sysconf(_SC_NPROCESSORS_CONF);
    if (count < 1) count = 1;
    if (count > 32) count = 32;
    guest_cpu_count = (uint32_t)count;
    guest_system_mask = (uint32_t)((1ull << count) - 1);
    guest_process_mask = guest_system_mask;
}

/* Guest virtual CPU eligibility is separate from pin_guest_thread's Android
 * strong-core placement. Virtual CPUs are multiplexed by the machine lock. */
uint32_t void_guest_cpu_count(void) { pthread_once(&cpu_model_once, cpu_model_init); return guest_cpu_count; }
uint32_t void_guest_cpu_system_mask(void) { pthread_once(&cpu_model_once, cpu_model_init); return guest_system_mask; }

static void select_virtual_cpu(void_thread *thread)
{
    if (!(thread->affinity_mask & (1u << thread->virtual_cpu)))
        thread->virtual_cpu = (uint32_t)__builtin_ctz(thread->affinity_mask);
}

static __thread void_thread *t_self;
static pthread_mutex_t mlock = PTHREAD_MUTEX_INITIALIZER;
/* Each waiter sleeps on the condition of its ticket's slot, and a handoff wakes that slot only: one
 * broadcast on a shared condition woke every waiting guest thread (all pinned to the same core) at each
 * handoff, and they took the CPU from the new owner on their way back to sleep. FIFO order is unchanged. */
#define MACHINE_SLOTS 64
static pthread_cond_t mslot[MACHINE_SLOTS];
static pthread_once_t mslot_once = PTHREAD_ONCE_INIT;
static void mslot_init(void) { for (int i = 0; i < MACHINE_SLOTS; ++i) pthread_cond_init(&mslot[i], NULL); }
#define MCOND(ticket) (&mslot[(ticket) % MACHINE_SLOTS])
static uint64_t ticket_next, ticket_serving;
static uint32_t next_thread_id = 0x104;
static uint32_t peb_va;
static uint8_t tls_used[TLS_SLOTS];
static pthread_mutex_t tls_lock = PTHREAD_MUTEX_INITIALIZER;

/* PE static TLS uses fs:2C; TlsAlloc uses the independent TEB+E10 slots. */
typedef struct {
    uint32_t base, raw, raw_size, total_size, alignment, callbacks;
    int attached;
} static_tls_module;
static static_tls_module static_tls_modules[STATIC_TLS_MODULES];
static uint32_t static_tls_count;
/* shortcut: mapped modules and thread storage stay resident, matching this host; add reclamation with module unloading. */

static void tls_thread_slot(void_thread *t, uint32_t index)
{
    const static_tls_module *m = &static_tls_modules[index];
    uint32_t allocation = void_galloc(m->total_size + m->alignment - 1);
    if (!allocation) void_fatal("static TLS allocation failed");
    uint32_t block = (allocation + m->alignment - 1) & ~(m->alignment - 1);
    memset(GPTR(block), 0, m->total_size);
    if (m->raw_size) memcpy(GPTR(block), GPTR(m->raw), m->raw_size);
    MEM32(t->static_tls + 4 * index) = block;
}

static void tls_thread_init(void_thread *t)
{
    t->static_tls = void_galloc(4 * STATIC_TLS_MODULES);
    if (!t->static_tls) void_fatal("static TLS vector allocation failed");
    MEM32(t->tib + 0x2C) = t->static_tls;
    for (uint32_t i = 0; i < static_tls_count; ++i) tls_thread_slot(t, i);
}

int void_tls_register(uint32_t base, uint32_t directory)
{
    if (!directory) return 1;
    if (!void_vm_readable(directory, 24)) return 0;
    uint32_t raw = MEM32(directory), end = MEM32(directory + 4);
    uint32_t index = MEM32(directory + 8), callbacks = MEM32(directory + 12);
    uint32_t zero_fill = MEM32(directory + 16), align_code = (MEM32(directory + 20) >> 20) & 15;
    uint64_t total = (uint64_t)end - raw + zero_fill;
    if (end < raw || total > UINT32_MAX - 8191u || align_code > 14 ||
        (end != raw && !void_vm_readable(raw, end - raw)) || !void_vm_writable(index, 4)) return 0;
    if (callbacks) {
        uint32_t n;
        for (n = 0; n < 1024; ++n) {
            uint64_t slot = (uint64_t)callbacks + 4 * n;
            if (slot + 4 > 0x100000000ull || !void_vm_readable((uint32_t)slot, 4)) return 0;
            if (!MEM32((uint32_t)slot)) break;
        }
        if (n == 1024) return 0;
    }
    pthread_mutex_lock(&threads_lock);
    for (uint32_t i = 0; i < static_tls_count; ++i) {
        if (static_tls_modules[i].base == base) { MEM32(index) = i; pthread_mutex_unlock(&threads_lock); return 1; }
    }
    if (static_tls_count == STATIC_TLS_MODULES) { pthread_mutex_unlock(&threads_lock); return 0; }
    uint32_t slot = static_tls_count++;
    static_tls_modules[slot] = (static_tls_module){ base, raw, end - raw,
        total ? (uint32_t)total : 1, align_code ? 1u << (align_code - 1) : 16, callbacks, 0 };
    MEM32(index) = slot;
    for (void_thread *t = all_threads; t; t = t->next_thread) tls_thread_slot(t, slot);
    pthread_mutex_unlock(&threads_lock);
    return 1;
}

void void_tls_callbacks(uint32_t base, uint32_t reason)
{
    for (uint32_t i = 0; i < static_tls_count; ++i) {
        static_tls_module *m = &static_tls_modules[i];
        if (m->base != base) continue;
        if (reason == 1) m->attached = 1;
        else if (reason == 0) m->attached = 0;
        uint32_t args[3] = { base, reason, 0 };
        if (m->callbacks) {
            for (uint32_t n = 0; n < 1024; ++n) {
                uint64_t slot = (uint64_t)m->callbacks + 4 * n;
                if (slot + 4 > 0x100000000ull || !void_vm_readable((uint32_t)slot, 4))
                    void_fatal("invalid static TLS callback list for %08X", base);
                uint32_t callback = MEM32((uint32_t)slot);
                if (!callback) return;
                void_call_guest(callback, 3, args, 1);
            }
            void_fatal("unterminated static TLS callback list for %08X", base);
        }
        return;
    }
}

static void tls_thread_callbacks(uint32_t reason)
{
    for (uint32_t n = 0; n < static_tls_count; ++n) {
        uint32_t i = reason == 3 ? static_tls_count - 1 - n : n;
        if (static_tls_modules[i].attached) void_tls_callbacks(static_tls_modules[i].base, reason);
    }
}

/* ---------------------------------------------------------- machine lock */
/* What the lock path keeps per thread, in one thread-local object: a gated shim takes and drops the lock hundreds
 * of thousands of times a second, and each separate thread-local variable cost it a lookup of its own.
 * wait_ns: time this thread spent waiting for the machine (frame statistics). held_ns: nanoseconds it has held the
 * host lock (RECOMP_THREADED), for the per-shim report in core.c; since_ns is when it took it last. pin_calls and
 * pinned_ns pace pin_guest_thread. owned: this thread holds the lock. */
typedef struct {
    uint64_t wait_ns, held_ns, since_ns, pinned_ns;
    uint32_t pin_calls;
    int owned;
} lock_tls_t;
static __thread lock_tls_t t_lock;
uint64_t void_lock_wait_ns(void) { return t_lock.wait_ns; }
uint64_t void_lock_held_ns(void) { return t_lock.held_ns; }
int void_machine_is_owned(void) { return t_self && t_self->depth > 0 && t_lock.owned; }

static uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

/* Android may reset a thread's affinity when the app changes lifecycle state, so the lock path pins the thread again
 * now and then: at its first call and every 1024th after it, and the slow path itself at most once a second. The
 * count costs the lock path nothing; reading the clock at every acquire did. */
static __attribute__((noinline, cold)) void pin_guest_thread_slow(lock_tls_t *lk);
static inline void pin_guest_thread_tls(lock_tls_t *lk)
{
    if (__builtin_expect((lk->pin_calls++ & 1023u) == 0, 0)) pin_guest_thread_slow(lk);
}
static void pin_guest_thread(void) { pin_guest_thread_tls(&t_lock); }

static volatile uint64_t machine_acquires;   /* progress, for the stall watchdog */
#ifdef RECOMP_THREADED
/* The host lock (RECOMP_THREADED): it no longer schedules guest code, it only guards the host's state for the few
 * microseconds of a shim, and the render thread takes it some 15,000 times a frame (Direct3D). A FIFO ticket lock
 * that slept on every collision spent 25 ms of a 41 ms title-screen frame waiting; this one spins briefly, then
 * sleeps on a futex (0 free, 1 held, 2 held with sleepers). */
#include <linux/futex.h>
static uint32_t hostlock;
static void hostlock_futex(int op, uint32_t value)
{
    syscall(SYS_futex, &hostlock, op | FUTEX_PRIVATE_FLAG, value, NULL, NULL, 0);
}
static __attribute__((noinline, cold)) void machine_acquire_slow(lock_tls_t *lk)
{
    uint64_t start = now_ns();
    int taken = 0;
    for (int spin = 0; spin < 400 && !taken; ++spin) {
        __asm__ volatile("yield");
        uint32_t c = 0;
        taken = __atomic_load_n(&hostlock, __ATOMIC_RELAXED) == 0 &&
                __atomic_compare_exchange_n(&hostlock, &c, 1, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED);
    }
    if (!taken) {
        uint32_t c = __atomic_exchange_n(&hostlock, 2, __ATOMIC_ACQUIRE);
        while (c != 0) {
            hostlock_futex(FUTEX_WAIT, 2);
            c = __atomic_exchange_n(&hostlock, 2, __ATOMIC_ACQUIRE);
        }
    }
    uint64_t end = now_ns();
    lk->wait_ns += end - start;
    lk->since_ns = end;
}
static inline void machine_acquire_tls(lock_tls_t *lk)
{
    uint32_t c = 0;
    /* Untimed fast path: a clock_gettime on each of the hundreds of thousands
     * of shims a second cost ~10% of a game thread (the timer the statistics
     * below keep). Only contended acquires pay for timestamps. */
    lk->since_ns = 0;
    if (__builtin_expect(!__atomic_compare_exchange_n(&hostlock, &c, 1, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED), 0))
        machine_acquire_slow(lk);
    /* Under hostlock: plain store avoids an extra atomic RMW per shim. */
    __atomic_store_n(&machine_acquires, machine_acquires + 1, __ATOMIC_RELAXED);
    lk->owned = 1;
    /* Android may reset affinity when the app changes lifecycle state. */
    pin_guest_thread_tls(lk);
}

static inline void machine_release_tls(lock_tls_t *lk)
{
    lk->owned = 0;
    if (__builtin_expect(lk->since_ns != 0, 0)) lk->held_ns += now_ns() - lk->since_ns;
    if (__builtin_expect(__atomic_exchange_n(&hostlock, 0, __ATOMIC_RELEASE) == 2, 0)) hostlock_futex(FUTEX_WAKE, 1);
}

static int machine_contended(void)
{
    return __atomic_load_n(&hostlock, __ATOMIC_RELAXED) == 2;
}
#else
static inline void machine_acquire_tls(lock_tls_t *lk)
{
    pthread_once(&mslot_once, mslot_init);
    __atomic_add_fetch(&machine_acquires, 1, __ATOMIC_RELAXED);
    pthread_mutex_lock(&mlock);
    uint64_t ticket = ticket_next++;
    if (ticket != ticket_serving) {
        uint64_t start = now_ns();
        while (ticket != ticket_serving) pthread_cond_wait(MCOND(ticket), &mlock);
        lk->wait_ns += now_ns() - start;
    }
    pthread_mutex_unlock(&mlock);
    lk->owned = 1;
    pin_guest_thread_tls(lk);
}

static inline void machine_release_tls(lock_tls_t *lk)
{
    lk->owned = 0;
    pthread_mutex_lock(&mlock);
    ++ticket_serving;
    pthread_cond_broadcast(MCOND(ticket_serving));
    pthread_mutex_unlock(&mlock);
}

#endif
static void machine_acquire(void) { machine_acquire_tls(&t_lock); }
static void machine_release(void) { machine_release_tls(&t_lock); }

/* RECOMP_THREADED: the machine lock guards only the host's own state. Lifted code runs without it; a call into
 * a host shim takes it (core.c's thunk gates) and a call from the host into guest code drops it for the call
 * (void_call_guest). Both are no-ops for a thread already in the matching state, so they nest. */
int void_host_gate_enter(void)
{
    lock_tls_t *lk = &t_lock;
    if (lk->owned) return 0;
    machine_acquire_tls(lk);
    return 1;
}
void void_host_gate_leave(int taken)
{
    if (taken) machine_release_tls(&t_lock);
}
int void_host_gate_owned(void) { return t_lock.owned; }
/* Before a jump into a lifted landing pad (eh.c): lifted code holds no lock. */
void void_host_lock_drop(void)
{
    lock_tls_t *lk = &t_lock;
    if (lk->owned) machine_release_tls(lk);
}

#ifndef RECOMP_THREADED
static int machine_contended(void)
{
    /* Racy read is fine: a missed waiter is picked up at the next edge. */
    return __atomic_load_n(&ticket_next, __ATOMIC_RELAXED) - __atomic_load_n(&ticket_serving, __ATOMIC_RELAXED) > 1;
}
#endif

static uint32_t make_peb(void)
{
    if (peb_va) return peb_va;
    peb_va = void_galloc(0x1000);
    MEM8(peb_va + 2) = 0;                          /* BeingDebugged */
    MEM32(peb_va + 8) = void_module_exe_base();    /* ImageBaseAddress */
    MEM32(peb_va + 0x18) = void_process_heap();    /* ProcessHeap */
    MEM32(peb_va + 0x64) = void_guest_cpu_count();  /* NumberOfProcessors */
    MEM32(peb_va + 0xA4) = 6;                      /* OSMajorVersion */
    MEM32(peb_va + 0xA8) = 2;                      /* OSMinorVersion */
    MEM16(peb_va + 0xAC) = 9200;                   /* OSBuildNumber */
    MEM32(peb_va + 0xB0) = 2;                      /* OSPlatformId: VER_PLATFORM_WIN32_NT */
    return peb_va;
}

static void_thread *thread_new(uint32_t guest_stack)
{
    void_thread *t = (void_thread *)calloc(1, sizeof *t);
    if (!t) void_fatal("thread allocation failed");
    if (!guest_stack) guest_stack = GUEST_STACK_DEFAULT;
    guest_stack = (guest_stack + 0xFFFFu) & ~0xFFFFu;
    uint32_t lo = void_vm_alloc(0, guest_stack, 0x3000u, 0x04u);
    uint32_t tib = void_vm_alloc(0, 0x1000, 0x3000u, 0x04u);
    if (!lo || !tib) void_fatal("guest stack/TIB allocation failed");
    pthread_mutex_lock(&mlock);
    t->id = next_thread_id;
    next_thread_id += 4;
    pthread_mutex_unlock(&mlock);
    t->stack_lo = lo;
    t->stack_hi = lo + guest_stack;
    t->tib = tib;
    MEM32(tib + 0x00) = 0xFFFFFFFFu;        /* ExceptionList: end of chain */
    MEM32(tib + 0x04) = t->stack_hi;        /* StackBase */
    MEM32(tib + 0x08) = t->stack_lo;        /* StackLimit */
    MEM32(tib + 0x18) = tib;                /* Self */
    MEM32(tib + 0x20) = 0x100;              /* ClientId.UniqueProcess */
    MEM32(tib + 0x24) = t->id;              /* ClientId.UniqueThread */
    MEM32(tib + 0x30) = make_peb();         /* ProcessEnvironmentBlock */
    /* The bridge-style headroom native32 kept above the first frame. */
    t->regs.esp = t->stack_hi - 0x100;
    t->regs.fs = tib;
    t->regs.fpu_cw = 0x027F;
    t->regs.fp_round_mask = t->regs.fp_store_mask = ~0ull;   /* fp_cw_masks(0x027F) */
    t->regs.fpu_cmp = 1;
    t->regs.mxcsr = 0x1F80;
    pthread_mutex_lock(&threads_lock);
    pthread_once(&cpu_model_once, cpu_model_init);
    t->affinity_mask = guest_process_mask;
    select_virtual_cpu(t);
    tls_thread_init(t);
    t->next_thread = all_threads;
    all_threads = t;
    pthread_mutex_unlock(&threads_lock);
    return t;
}

/* TlsAlloc and TlsFree zero the slot in every thread, as Windows does: a
 * module that frees its index and one that allocates it next must not see a
 * stale value (the MSVC CRT keeps a function pointer in its slot). */
static void tls_clear_everywhere(uint32_t index)
{
    pthread_mutex_lock(&threads_lock);
    for (void_thread *t = all_threads; t; t = t->next_thread) {
        t->tls[index] = 0;
        if (index < 64) MEM32(t->tib + 0xE10 + 4 * index) = 0;
    }
    pthread_mutex_unlock(&threads_lock);
}

void_thread *void_thread_self(void)
{
    if (!t_self) {
        /* A host thread entering the guest for the first time (the launcher
         * thread, a timer or audio callback) becomes a guest thread. */
        t_self = thread_new(GUEST_STACK_DEFAULT);
        t_self->object = void_object_new(VOID_OBJ_THREAD, 0);
        t_self->object->data = t_self;
        t_self->pt = pthread_self();
        pin_guest_thread();
    }
    return t_self;
}

void void_machine_enter(void)
{
    void_thread *t = void_thread_self();
    if (t->depth++ == 0) {
        machine_acquire();
        select_virtual_cpu(t);
        void_regs_load(&t->regs);
    }
}

uint32_t void_guest_cpu_id(void)
{
    void_thread *thread = void_thread_self();
    select_virtual_cpu(thread);
    return thread->virtual_cpu;
}

void void_machine_leave(void)
{
    void_thread *t = t_self;
    if (!t || t->depth <= 0) void_fatal("machine leave without a claim");
    if (--t->depth == 0) {
        void_regs_save(&t->regs);
        machine_release();
    }
}

void void_blocking_begin(void)
{
    void_thread *t = t_self;
    if (!t || t->depth <= 0) void_fatal("blocking call outside the guest machine");
    if (!t->why) { t->why = "blocking host call"; t->why_arg = 0; }
    t->why_ret = MEM32(g_esp);
    t->why_func = g_cur_func;
    t->blocked = 1;
    void_regs_save(&t->regs);
    machine_release();
}

void void_blocking_end(void)
{
    void_thread *t = t_self;
    machine_acquire();
    t->blocked = 0;
    t->why = NULL;
    void_regs_load(&t->regs);
}

static void yield_hook(void)
{
    if (!machine_contended()) return;
    void_thread *t = t_self;
    if (!t || t->depth <= 0) void_fatal("yield outside the guest machine");
    void_regs_save(&t->regs);
    pthread_mutex_lock(&mlock);
    /* Reserve our return before another thread can run. Releasing first lets
     * the next owner mistake a preempted yielding thread for no contender. */
    uint64_t ticket = ticket_next++;
    uint64_t start = now_ns();
    lock_tls_t *lk = &t_lock;
    lk->owned = 0;
    ++ticket_serving;
    pthread_cond_broadcast(MCOND(ticket_serving));
    while (ticket != ticket_serving) pthread_cond_wait(MCOND(ticket), &mlock);
    lk->owned = 1;
    lk->wait_ns += now_ns() - start;
    pthread_mutex_unlock(&mlock);
    pin_guest_thread_tls(lk);
    void_regs_load(&t->regs);
}

uint32_t void_thread_id(void) { return void_thread_self()->id; }
uint32_t void_get_last_error(void) { return void_thread_self()->last_error; }
void void_set_last_error(uint32_t e) { void_thread_self()->last_error = e; MEM32(void_thread_self()->tib + 0x34) = e; }

/* ---------------------------------------------------- guest call helpers */
uint32_t void_call_guest(uint32_t va, int nargs, const uint32_t *args, int stdcall_pops)
{
    recomp_func_t fn = void_resolve(va);
    uint32_t entry_esp = g_esp, caller = g_cur_func;
    uint32_t ebx = g_ebx, esi = g_esi, edi = g_edi, ebp = g_ebp;
    for (int i = nargs; i > 0; --i) PUSH32(g_esp, args[i - 1]);
    PUSH32(g_esp, RECOMP_RETADDR);
#ifdef RECOMP_THREADED
    lock_tls_t *lk = &t_lock;
    int dropped = lk->owned;
    if (dropped) machine_release_tls(lk);
    fn();
    if (dropped) machine_acquire_tls(lk);
#else
    fn();
#endif
    uint32_t expected = stdcall_pops ? entry_esp : entry_esp - 4u * (uint32_t)nargs;
    /* A thread root has no guest caller; old FMOD workers return with plain RET. */
    int thread_cdecl = stdcall_pops == 2 && nargs == 1 && g_esp == entry_esp - 4u;
    if (g_esp != expected && !thread_cdecl) {
        void_log("[void] guest call %08X: ESP %08X, expected %08X (args %d, %s)", va, g_esp, expected, nargs,
            stdcall_pops ? "stdcall" : "cdecl");
        void_lift_trap(va, "guest callback stack imbalance");
    }
    g_esp = entry_esp;
    g_ebx = ebx; g_esi = esi; g_edi = edi; g_ebp = ebp;
    g_cur_func = caller;
    return g_eax;
}

uint32_t void_call_guest_this(uint32_t va, uint32_t this_ptr, int nargs, const uint32_t *args)
{
    g_ecx = this_ptr;
    return void_call_guest(va, nargs, args, 1);
}

/* --------------------------------------------------------------- handles */
#define MAX_HANDLES 65536
static void_object *handles[MAX_HANDLES];
static uint32_t handle_access[MAX_HANDLES]; /* Named event opens may restrict rights. */
static pthread_mutex_t handle_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t wait_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t wait_cond = PTHREAD_COND_INITIALIZER;
/* A wait on one object sleeps on that object's bucket, not on wait_cond: the game signals events some 20,000
 * times a second, and a broadcast on one condition variable woke every waiting thread of the process each time.
 * Waits on several objects (or with an extra condition) still use wait_cond; a signal wakes it only while such a
 * wait sleeps on an object of the signalled object's bucket. Message posts and thread resumes, which no object
 * stands for, wake wait_cond whatever sleeps on it. All of them go with wait_lock. */
#define WAIT_BUCKETS 256u
static pthread_cond_t wait_bucket[WAIT_BUCKETS];
static pthread_once_t wait_bucket_once = PTHREAD_ONCE_INIT;
/* Sleepers per bucket, under wait_lock: bionic's broadcast is a futex system call even with nobody waiting, and
 * UE3 signals the rendering thread's event for every render command it queues. bucket_waiters counts the
 * single-object waits sleeping on the bucket's condition; bucket_wide_waiters counts, for each object of a wait on
 * wait_cond, that wait once in the object's bucket, so a SetEvent no longer wakes every WaitForMultipleObjects of
 * the process. */
static int bucket_waiters[WAIT_BUCKETS];
static int bucket_wide_waiters[WAIT_BUCKETS];
static void wait_bucket_init(void) { for (unsigned i = 0; i < WAIT_BUCKETS; ++i) pthread_cond_init(&wait_bucket[i], NULL); }
static unsigned object_bucket(void_object *o)
{
    uintptr_t key = (uintptr_t)o >> 4;
    return (unsigned)((key ^ (key >> 7) ^ (key >> 13)) & (WAIT_BUCKETS - 1u));
}
static pthread_cond_t *object_cond(void_object *o) { return &wait_bucket[object_bucket(o)]; }
/* With wait_lock held: o changed state; wake its waiters. */
static void object_wake(void_object *o)
{
    pthread_once(&wait_bucket_once, wait_bucket_init);
    unsigned bucket = object_bucket(o);
    if (bucket_waiters[bucket]) pthread_cond_broadcast(&wait_bucket[bucket]);
    if (bucket_wide_waiters[bucket]) pthread_cond_broadcast(&wait_cond);
}
static uint32_t handle_hint;

void_object *void_object_new(int kind, size_t extra)
{
    void_object *o = (void_object *)calloc(1, sizeof *o + extra);
    if (!o) void_fatal("object allocation failed");
    o->kind = kind;
    o->refs = 1;
    if (extra) o->data = (void *)(o + 1);
    return o;
}

void void_object_release(void_object *o)
{
    if (!o) return;
    pthread_mutex_lock(&handle_lock);
    int last = --o->refs == 0;
    pthread_mutex_unlock(&handle_lock);
    if (last) {
        if (o->destroy) o->destroy(o);
        free(o);
    }
}

uint32_t void_handle_new(void_object *o)
{
    pthread_mutex_lock(&handle_lock);
    for (uint32_t n = 0; n < MAX_HANDLES; ++n) {
        uint32_t i = (handle_hint + n) % MAX_HANDLES;
        if (!i) continue;
        if (!handles[i]) {
            handles[i] = o;
            handle_access[i] = UINT32_MAX;
            handle_hint = i + 1;
            pthread_mutex_unlock(&handle_lock);
            return 0x1000u + 4u * i;
        }
    }
    pthread_mutex_unlock(&handle_lock);
    void_fatal("handle table full");
}

static uint32_t handle_index(uint32_t h)
{
    if (h < 0x1000u || (h & 3u)) return 0;
    uint32_t i = (h - 0x1000u) / 4u;
    return i < MAX_HANDLES ? i : 0;
}

void_object *void_handle_get(uint32_t h, int kind)
{
    if (h == 0xFFFFFFFEu) {           /* GetCurrentThread pseudo-handle */
        void_object *o = void_thread_self()->object;
        return (kind == VOID_OBJ_NONE || kind == VOID_OBJ_THREAD) ? o : NULL;
    }
    uint32_t i = handle_index(h);
    pthread_mutex_lock(&handle_lock);
    void_object *o = i ? handles[i] : NULL;
    pthread_mutex_unlock(&handle_lock);
    if (o && kind != VOID_OBJ_NONE && o->kind != kind) return NULL;
    return o;
}

int void_handle_close(uint32_t h)
{
    uint32_t i = handle_index(h);
    pthread_mutex_lock(&handle_lock);
    void_object *o = i ? handles[i] : NULL;
    if (o) handles[i] = NULL;
    pthread_mutex_unlock(&handle_lock);
    if (!o) return 0;
    void_object_release(o);
    return 1;
}

uint32_t void_handle_dup(uint32_t h)
{
    void_object *o = void_handle_get(h, VOID_OBJ_NONE);
    if (!o) return 0;
    pthread_mutex_lock(&handle_lock);
    ++o->refs;
    pthread_mutex_unlock(&handle_lock);
    uint32_t duplicate = void_handle_new(o);
    pthread_mutex_lock(&handle_lock);
    handle_access[handle_index(duplicate)] = handle_access[handle_index(h)];
    pthread_mutex_unlock(&handle_lock);
    return duplicate;
}

static int event_handle_allows(uint32_t handle, uint32_t access)
{
    uint32_t index = handle_index(handle);
    pthread_mutex_lock(&handle_lock);
    int allowed = index && handles[index] && (handle_access[index] & access) == access;
    pthread_mutex_unlock(&handle_lock);
    return allowed;
}

/* ---------------------------------------------------------------- waiting */
static int object_ready(void_object *o, uint32_t tid)
{
    switch (o->kind) {
    case VOID_OBJ_EVENT: case VOID_OBJ_THREAD: case VOID_OBJ_PROCESS: case VOID_OBJ_TIMER:
        return o->signaled;
    case VOID_OBJ_SEMAPHORE:
        return o->count > 0;
    case VOID_OBJ_MUTEX:
        return o->owner == 0 || o->owner == tid;
    default:
        return 1;                     /* files and others: always signaled */
    }
}

static void object_consume(void_object *o, uint32_t tid)
{
    switch (o->kind) {
    case VOID_OBJ_EVENT: case VOID_OBJ_TIMER:
        if (!o->manual_reset) __atomic_store_n(&o->signaled, 0, __ATOMIC_SEQ_CST);
        break;
    case VOID_OBJ_SEMAPHORE:
        --o->count;
        break;
    case VOID_OBJ_MUTEX:
        o->owner = tid;
        ++o->recursion;
        break;
    default:
        break;
    }
}

void void_object_signal(void_object *o)
{
    pthread_mutex_lock(&wait_lock);
    o->signaled = 1;
    object_wake(o);
    pthread_mutex_unlock(&wait_lock);
}

void void_wait_broadcast(void)
{
    pthread_once(&wait_bucket_once, wait_bucket_init);
    pthread_mutex_lock(&wait_lock);
    pthread_cond_broadcast(&wait_cond);
    for (unsigned i = 0; i < WAIT_BUCKETS; ++i) pthread_cond_broadcast(&wait_bucket[i]);
    pthread_mutex_unlock(&wait_lock);
}

/* Optional extra wake condition (MsgWaitForMultipleObjects: queued input). */
typedef int (*void_wait_extra)(void *);

static uint32_t wait_core(int count, void_object **objects, int wait_all, uint32_t timeout,
    void_wait_extra extra, void *extra_arg)
{
    uint32_t tid = void_thread_self()->id;
    struct timespec deadline;
    if (timeout != INFINITE_) {
        clock_gettime(CLOCK_REALTIME, &deadline);
        deadline.tv_sec += timeout / 1000u;
        deadline.tv_nsec += (long)(timeout % 1000u) * 1000000L;
        if (deadline.tv_nsec >= 1000000000L) { deadline.tv_sec++; deadline.tv_nsec -= 1000000000L; }
    }
    /* Single-object waits run without the host lock (core.c's lock-free list); others hold it here. */
    int blocking = timeout != 0 && void_host_gate_owned();
    if (blocking) {
        void_thread *self = void_thread_self();
        self->why = wait_all ? "WaitForMultipleObjects(all)" : count > 1 ? "WaitForMultipleObjects(any)" : "WaitForSingleObject";
        self->why_arg = timeout;
        void_blocking_begin();
    }
    pthread_once(&wait_bucket_once, wait_bucket_init);
    pthread_cond_t *cond = count == 1 && !extra ? object_cond(objects[0]) : &wait_cond;
    int *sleepers = cond == &wait_cond ? NULL : &bucket_waiters[object_bucket(objects[0])];
    pthread_mutex_lock(&wait_lock);
    uint32_t result = WAIT_TIMEOUT_;
    for (;;) {
        if (wait_all) {
            int all = 1;
            for (int i = 0; i < count; ++i) if (!object_ready(objects[i], tid)) { all = 0; break; }
            if (all) {
                for (int i = 0; i < count; ++i) object_consume(objects[i], tid);
                result = WAIT_OBJECT_0_;
                break;
            }
        } else {
            int hit = -1;
            for (int i = 0; i < count; ++i) if (object_ready(objects[i], tid)) { hit = i; break; }
            if (hit >= 0) {
                object_consume(objects[hit], tid);
                result = WAIT_OBJECT_0_ + (uint32_t)hit;
                break;
            }
        }
        if (extra && extra(extra_arg)) { result = WAIT_OBJECT_0_ + (uint32_t)count; break; }
        if (!timeout) break;
        /* Counted while asleep only: a waker holds wait_lock, so it sees every sleeper it must wake. */
        if (sleepers) ++*sleepers;
        else for (int i = 0; i < count; ++i) ++bucket_wide_waiters[object_bucket(objects[i])];
        int rc = timeout == INFINITE_ ? pthread_cond_wait(cond, &wait_lock)
                                      : pthread_cond_timedwait(cond, &wait_lock, &deadline);
        if (sleepers) --*sleepers;
        else for (int i = 0; i < count; ++i) --bucket_wide_waiters[object_bucket(objects[i])];
        if (rc == ETIMEDOUT) {
            result = WAIT_TIMEOUT_;
            /* One last check: a signal may have raced the timeout. */
            timeout = 0;
        }
    }
    pthread_mutex_unlock(&wait_lock);
    if (blocking) void_blocking_end();
    return result;
}

uint32_t void_wait(int count, const uint32_t *hs, int wait_all, uint32_t timeout)
{
    void_object *objects[64];
    if (count <= 0 || count > 64) { void_set_last_error(ERROR_INVALID_PARAMETER_); return WAIT_FAILED_; }
    for (int i = 0; i < count; ++i) {
        objects[i] = void_handle_get(hs[i], VOID_OBJ_NONE);
        if (!objects[i]) {
            void_log("[void] wait on invalid handle %08X (caller %08X)", hs[i], g_cur_func);
            void_set_last_error(ERROR_INVALID_HANDLE_);
            return WAIT_FAILED_;
        }
        if (objects[i]->kind == VOID_OBJ_EVENT && !event_handle_allows(hs[i], 0x100000u)) {
            void_set_last_error(ERROR_ACCESS_DENIED_); return WAIT_FAILED_;
        }
    }
    return wait_core(count, objects, wait_all, timeout, NULL, NULL);
}

uint32_t void_wait_extra_cond(int count, const uint32_t *hs, uint32_t timeout, int (*extra)(void *), void *arg)
{
    void_object *objects[64];
    if (count < 0 || count > 63) { void_set_last_error(ERROR_INVALID_PARAMETER_); return WAIT_FAILED_; }
    for (int i = 0; i < count; ++i) {
        objects[i] = void_handle_get(hs[i], VOID_OBJ_NONE);
        if (!objects[i]) { void_set_last_error(ERROR_INVALID_HANDLE_); return WAIT_FAILED_; }
        if (objects[i]->kind == VOID_OBJ_EVENT && !event_handle_allows(hs[i], 0x100000u)) {
            void_set_last_error(ERROR_ACCESS_DENIED_); return WAIT_FAILED_;
        }
    }
    return wait_core(count, objects, 0, timeout, extra, arg);
}

/* ------------------------------------------------------------- kernel32 */
#define K32 "kernel32.dll"

WINAPI_EXPORT(K32, GetLastError, 0) { return void_get_last_error(); }
WINAPI_EXPORT(K32, SetLastError, 1) { void_set_last_error(ARG(0)); return 0; }
WINAPI_EXPORT(K32, GetCurrentThreadId, 0) { return void_thread_id(); }
WINAPI_EXPORT(K32, GetCurrentThread, 0) { return 0xFFFFFFFEu; }
WINAPI_EXPORT(K32, GetCurrentProcess, 0) { return 0xFFFFFFFFu; }
WINAPI_EXPORT(K32, GetCurrentProcessId, 0) { return 0x100u; }

WINAPI_EXPORT(K32, TlsAlloc, 0)
{
    pthread_mutex_lock(&tls_lock);
    for (uint32_t i = 0; i < TLS_SLOTS; ++i) {
        if (!tls_used[i]) {
            tls_used[i] = 1;
            pthread_mutex_unlock(&tls_lock);
            tls_clear_everywhere(i);
            return i;
        }
    }
    pthread_mutex_unlock(&tls_lock);
    return 0xFFFFFFFFu;              /* TLS_OUT_OF_INDEXES */
}

WINAPI_EXPORT(K32, TlsFree, 1)
{
    uint32_t i = ARG(0);
    if (i >= TLS_SLOTS || !tls_used[i]) { void_set_last_error(ERROR_INVALID_PARAMETER_); return 0; }
    tls_clear_everywhere(i);
    tls_used[i] = 0;
    return 1;
}

WINAPI_EXPORT(K32, TlsGetValue, 1)
{
    uint32_t i = ARG(0);
    if (i >= TLS_SLOTS) { void_set_last_error(ERROR_INVALID_PARAMETER_); return 0; }
    void_set_last_error(0);
    return void_thread_self()->tls[i];
}

WINAPI_EXPORT(K32, TlsSetValue, 2)
{
    uint32_t i = ARG(0);
    if (i >= TLS_SLOTS) { void_set_last_error(ERROR_INVALID_PARAMETER_); return 0; }
    void_thread *t = void_thread_self();
    t->tls[i] = ARG(1);
    if (i < 64) MEM32(t->tib + 0xE10 + 4 * i) = ARG(1);
    return 1;
}

/* Critical sections live in guest memory; contention waits on a generation
 * counter so an unlock between the owner check and the wait is never lost.
 * cs_waiters counts threads parked on it: a waiter registers while it still
 * holds the machine and only then lets it go, and a release runs on the
 * machine too, so a release that sees no waiters skips the wake-up (the
 * game's CRT takes a few thousand uncontended sections a frame). */
static pthread_mutex_t cs_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cs_cond = PTHREAD_COND_INITIALIZER;
static uint64_t cs_generation;
static uint32_t cs_waiters;

static uint32_t cs_effective_spin(uint32_t spin)
{
    return sysconf(_SC_NPROCESSORS_CONF) > 1 ? spin : 0;
}

static void cs_init(uint32_t cs, uint32_t spin)
{
    MEM32(cs + 0) = 0xFFFFFFFFu;     /* DebugInfo: none, as Windows 8+ leaves it */
    MEM32(cs + 4) = 0xFFFFFFFFu;     /* LockCount: free */
    MEM32(cs + 8) = 0;               /* RecursionCount */
    MEM32(cs + 12) = 0;              /* OwningThread */
    MEM32(cs + 16) = 0;              /* LockSemaphore */
    MEM32(cs + 20) = cs_effective_spin(spin); /* SpinCount */
}

WINAPI_EXPORT(K32, InitializeCriticalSection, 1) { cs_init(ARG(0), 0); return 0; }
WINAPI_EXPORT(K32, InitializeCriticalSectionAndSpinCount, 2) { cs_init(ARG(0), ARG(1)); return 1; }
WINAPI_EXPORT(K32, SetCriticalSectionSpinCount, 2)
{
    uint32_t cs = ARG(0);
    if (!void_vm_writable(cs, 24)) void_lift_trap(cs, "invalid critical-section storage");
    uint32_t previous = MEM32(cs + 20);
    /* Only one guest runs at a time; cs_enter parks to let the owner progress. */
    MEM32(cs + 20) = cs_effective_spin(ARG(1));
    return previous;
}
WINAPI_EXPORT(K32, DeleteCriticalSection, 1) { MEM32(ARG(0) + 12) = 0; MEM32(ARG(0) + 8) = 0; return 0; }

#ifdef RECOMP_THREADED
/* Lock-free critical sections (core.c's list): Enter/Leave came in at 35,000 calls a second each. The guest's
 * CRITICAL_SECTION is the lock: OwningThread (+12) taken with a compare-and-swap, RecursionCount (+8) touched only
 * by the owner, and the number of sleeping waiters in LockSemaphore (+16), which no guest code reads. A waiter
 * spins briefly, then sleeps on a futex on the owner word; Leave wakes one when any sleeps. LockCount (+4) keeps
 * its free/held look (-1 / 0) for code that peeks at it. */
#include <linux/futex.h>
static int cs_futex(uint32_t *word, int op, uint32_t value)
{
    return (int)syscall(SYS_futex, word, op | FUTEX_PRIVATE_FLAG, value, NULL, NULL, 0);
}

static int cs_try(uint32_t cs, uint32_t tid)
{
    uint32_t *owner = (uint32_t *)GPTR(cs + 12), expected = 0;
    if (__atomic_compare_exchange_n(owner, &expected, tid, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
        MEM32(cs + 8) = 1;
        MEM32(cs + 4) = 0;
        return 1;
    }
    if (expected == tid) { MEM32(cs + 8) += 1; MEM32(cs + 4) += 1; return 1; }
    return 0;
}

static void cs_enter(uint32_t cs)
{
    uint32_t tid = void_thread_id();
    if (!void_vm_writable(cs, 24)) void_lift_trap(cs, "invalid critical-section storage");
    uint32_t *owner = (uint32_t *)GPTR(cs + 12), *waiters = (uint32_t *)GPTR(cs + 16);
    for (int spin = 0;; ++spin) {
        if (cs_try(cs, tid)) return;
        if (spin < 64) { __asm__ volatile("yield"); continue; }
        __atomic_add_fetch(waiters, 1u, __ATOMIC_SEQ_CST);
        uint32_t seen = __atomic_load_n(owner, __ATOMIC_SEQ_CST);
        if (seen && seen != tid) cs_futex(owner, FUTEX_WAIT, seen);
        __atomic_sub_fetch(waiters, 1u, __ATOMIC_SEQ_CST);
        spin = 0;
    }
}

static void cs_leave(uint32_t cs)
{
    uint32_t tid = void_thread_id();
    uint32_t *owner = (uint32_t *)GPTR(cs + 12), *waiters = (uint32_t *)GPTR(cs + 16);
    if (__atomic_load_n(owner, __ATOMIC_RELAXED) != tid) {
        void_log("[void] LeaveCriticalSection(%08X) by non-owner %u (owner %u, caller %08X)",
            cs, tid, MEM32(cs + 12), g_cur_func);
        return;
    }
    if (--MEM32(cs + 8) == 0) {
        MEM32(cs + 4) = 0xFFFFFFFFu;
        __atomic_store_n(owner, 0, __ATOMIC_SEQ_CST);
        if (__atomic_load_n(waiters, __ATOMIC_SEQ_CST)) cs_futex(owner, FUTEX_WAKE, 1);
    } else {
        MEM32(cs + 4) -= 1;
    }
}
#else
static void cs_enter(uint32_t cs)
{
    uint32_t tid = void_thread_id();
    for (;;) {
        uint32_t owner = MEM32(cs + 12);
        if (!owner) {
            MEM32(cs + 12) = tid;
            MEM32(cs + 8) = 1;
            MEM32(cs + 4) = 0;
            return;
        }
        if (owner == tid) {
            MEM32(cs + 8) += 1;
            MEM32(cs + 4) += 1;
            return;
        }
        pthread_mutex_lock(&cs_lock);
        uint64_t seen = cs_generation;
        __atomic_add_fetch(&cs_waiters, 1, __ATOMIC_RELEASE);
        pthread_mutex_unlock(&cs_lock);
        t_self->why = "EnterCriticalSection";
        t_self->why_arg = cs;
        void_blocking_begin();
        pthread_mutex_lock(&cs_lock);
        while (cs_generation == seen) pthread_cond_wait(&cs_cond, &cs_lock);
        __atomic_sub_fetch(&cs_waiters, 1, __ATOMIC_RELEASE);
        pthread_mutex_unlock(&cs_lock);
        void_blocking_end();
    }
}

static void cs_leave(uint32_t cs)
{
    uint32_t tid = void_thread_id();
    if (MEM32(cs + 12) != tid) {
        void_log("[void] LeaveCriticalSection(%08X) by non-owner %u (owner %u, caller %08X)",
            cs, tid, MEM32(cs + 12), g_cur_func);
        return;
    }
    if (--MEM32(cs + 8) == 0) {
        MEM32(cs + 12) = 0;
        MEM32(cs + 4) = 0xFFFFFFFFu;
        if (__atomic_load_n(&cs_waiters, __ATOMIC_ACQUIRE)) {
            pthread_mutex_lock(&cs_lock);
            ++cs_generation;
            pthread_cond_broadcast(&cs_cond);
            pthread_mutex_unlock(&cs_lock);
        }
    } else {
        MEM32(cs + 4) -= 1;
    }
}
#endif

WINAPI_EXPORT(K32, EnterCriticalSection, 1) { cs_enter(ARG(0)); return 0; }
WINAPI_EXPORT(K32, LeaveCriticalSection, 1) { cs_leave(ARG(0)); return 0; }
WINAPI_EXPORT(K32, TryEnterCriticalSection, 1)
{
    uint32_t cs = ARG(0), tid = void_thread_id();
#ifdef RECOMP_THREADED
    return (uint32_t)cs_try(cs, tid);
#else
    uint32_t owner = MEM32(cs + 12);
    if (owner && owner != tid) return 0;
    cs_enter(cs);
    return 1;
#endif
}

/* Interlocked operations are real atomics: with RECOMP_THREADED the same words are updated by lifted lock-prefixed
 * instructions running outside the machine lock (and they cost nothing more under it). */
#define GUEST_U32(va) ((uint32_t *)GPTR(va))
WINAPI_EXPORT(K32, InterlockedIncrement, 1) { return __atomic_add_fetch(GUEST_U32(ARG(0)), 1u, __ATOMIC_SEQ_CST); }
WINAPI_EXPORT(K32, InterlockedDecrement, 1) { return __atomic_sub_fetch(GUEST_U32(ARG(0)), 1u, __ATOMIC_SEQ_CST); }
WINAPI_EXPORT(K32, InterlockedExchange, 2) { return __atomic_exchange_n(GUEST_U32(ARG(0)), ARG(1), __ATOMIC_SEQ_CST); }
WINAPI_EXPORT(K32, InterlockedExchangeAdd, 2) { return __atomic_fetch_add(GUEST_U32(ARG(0)), ARG(1), __ATOMIC_SEQ_CST); }
WINAPI_EXPORT(K32, InterlockedCompareExchange, 3)
{
    uint32_t expected = ARG(2);
    __atomic_compare_exchange_n(GUEST_U32(ARG(0)), &expected, ARG(1), 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    return expected;
}

/* Events, mutexes, semaphores. Names are accepted and ignored except for
 * the single-instance mutex the launcher creates, which is process-local. */
uint32_t void_event_create(int manual, int initial)
{
    void_object *o = void_object_new(VOID_OBJ_EVENT, 0);
    o->manual_reset = manual;
    o->signaled = initial;
    return void_handle_new(o);
}

typedef struct named_event {
    char *name;
    void_object *object;
    struct named_event *next;
} named_event;
static named_event *named_events;
static pthread_mutex_t event_names_lock = PTHREAD_MUTEX_INITIALIZER;

static void named_event_destroy(void_object *object)
{
    named_event *entry = object->data;
    pthread_mutex_lock(&event_names_lock);
    named_event **link = &named_events;
    while (*link && *link != entry) link = &(*link)->next;
    if (*link) *link = entry->next;
    pthread_mutex_unlock(&event_names_lock);
    free(entry->name); free(entry);
}

static char *event_name(uint32_t address, int wide, uint32_t *error)
{
    *error = 0;
    if (!address) return NULL;
    unsigned width = wide ? 2 : 1;
    for (uint32_t i = 0; i <= 32767; ++i) {
        uint64_t at = (uint64_t)address + (uint64_t)i * width;
        if (at + width > 0x100000000ull || !void_vm_readable((uint32_t)at, width)) { *error = 998; return NULL; }
        if (wide ? !MEM16((uint32_t)at) : !MEM8((uint32_t)at)) {
            char *name = wide ? void_wstr_utf8(address) : void_astr_utf8(address);
            if (!name) { *error = ERROR_NOT_ENOUGH_MEMORY_; return NULL; }
            /* Local\\X and X identify the same virtual session object. */
            if (!strncmp(name, "Local\\", 6)) memmove(name, name + 6, strlen(name + 6) + 1);
            return name;
        }
    }
    *error = 206; return NULL;
}

static uint32_t event_named_api(int wide, int create)
{
    uint32_t previous_error = void_get_last_error();
    uint32_t error, access = create ? 0x1F0003u : ARG(0);
    char *name = event_name(ARG(create ? 3 : 2), wide, &error);
    if (error) { void_set_last_error(error); return 0; }
    if (!name || !*name) {
        int null_name = !name;
        free(name);
        if (!create) { void_set_last_error(null_name ? ERROR_INVALID_PARAMETER_ : ERROR_INVALID_HANDLE_); return 0; }
        uint32_t event = void_event_create(ARG(1) != 0, ARG(2) != 0);
        void_set_last_error(0); return event;
    }
    if (access == 0x02000000u || access == 0x10000000u) access = 0x1F0003u;
    if (access & ~0x1F0003u) { free(name); void_set_last_error(ERROR_ACCESS_DENIED_); return 0; }
    /* shortcut: This namespace contains events owned by this process only.
     * Cross-type collisions and external/global IPC are not modeled; add a
     * shared namespace only when an actual consumer requires those objects. */
    pthread_mutex_lock(&event_names_lock);
    void_object *object = NULL;
    for (named_event *entry = named_events; entry; entry = entry->next) {
        if (strcmp(entry->name, name)) continue;
        pthread_mutex_lock(&handle_lock);
        if (entry->object->refs > 0) { object = entry->object; ++object->refs; }
        pthread_mutex_unlock(&handle_lock);
        if (object) break;
    }
    uint32_t handle;
    if (object) {
        pthread_mutex_unlock(&event_names_lock);
        free(name); handle = void_handle_new(object);
        error = create ? 183u : previous_error; /* ERROR_ALREADY_EXISTS; Open preserves LastError. */
    } else if (!create) {
        pthread_mutex_unlock(&event_names_lock); free(name);
        void_set_last_error(ERROR_FILE_NOT_FOUND_); return 0;
    } else {
        handle = void_event_create(ARG(1) != 0, ARG(2) != 0);
        object = void_handle_get(handle, VOID_OBJ_EVENT);
        named_event *entry = calloc(1, sizeof *entry);
        if (!entry) void_fatal("named event allocation failed");
        entry->name = name; entry->object = object; entry->next = named_events;
        named_events = entry; object->data = entry; object->destroy = named_event_destroy;
        pthread_mutex_unlock(&event_names_lock); error = 0;
    }
    pthread_mutex_lock(&handle_lock);
    handle_access[handle_index(handle)] = access;
    pthread_mutex_unlock(&handle_lock);
    void_set_last_error(error); return handle;
}
WINAPI_EXPORT(K32, CreateEventA, 4) { return event_named_api(0, 1); }
WINAPI_EXPORT(K32, CreateEventW, 4) { return event_named_api(1, 1); }
WINAPI_EXPORT(K32, OpenEventA, 3) { return event_named_api(0, 0); }
WINAPI_EXPORT(K32, OpenEventW, 3) { return event_named_api(1, 0); }

uint32_t void_event_op(uint32_t h, int op)
{
    void_object *o = void_handle_get(h, VOID_OBJ_EVENT);
    if (!o) { void_set_last_error(ERROR_INVALID_HANDLE_); return 0; }
    if (!event_handle_allows(h, 2)) { void_set_last_error(ERROR_ACCESS_DENIED_); return 0; }
    if (op == 1) {
        /* Fast path: if already signaled, state does not change and no waiter
         * needs waking. Fence pairs with the SEQ_CST reset in object_consume
         * and ResetEvent so a concurrent consume is never missed. */
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        if (__atomic_load_n(&o->signaled, __ATOMIC_RELAXED)) return 1;
        pthread_mutex_lock(&wait_lock);
        if (!o->signaled) {
            __atomic_store_n(&o->signaled, 1, __ATOMIC_RELAXED);
            object_wake(o);
        }
        pthread_mutex_unlock(&wait_lock);
        return 1;
    }
    pthread_mutex_lock(&wait_lock);
    if (op == 0) __atomic_store_n(&o->signaled, 0, __ATOMIC_SEQ_CST);
    else { __atomic_store_n(&o->signaled, 1, __ATOMIC_RELAXED); object_wake(o); }
    pthread_mutex_unlock(&wait_lock);
    if (op == 2) {
        /* PulseEvent: release current waiters, then reset. */
        void_blocking_begin();
        sched_yield();
        void_blocking_end();
        pthread_mutex_lock(&wait_lock);
        __atomic_store_n(&o->signaled, 0, __ATOMIC_SEQ_CST);
        pthread_mutex_unlock(&wait_lock);
    }
    return 1;
}

WINAPI_EXPORT(K32, SetEvent, 1) { return void_event_op(ARG(0), 1); }
WINAPI_EXPORT(K32, ResetEvent, 1) { return void_event_op(ARG(0), 0); }
WINAPI_EXPORT(K32, PulseEvent, 1) { return void_event_op(ARG(0), 2); }

/* Waitable timers: FMOD's WASAPI output paces its mixer thread with one
 * (CreateWaitableTimerA trapped as unimplemented). VOID_OBJ_TIMER already
 * waits like an event; a detached thread per arming signals the object at
 * each due time. State lives in a static pool, re-armed by generation, so
 * a timer thread never dereferences a closed handle's object. */
typedef struct {
    void_object *object;
    volatile int active;
    volatile uint32_t generation;
    int64_t first_delay_100ns, period_100ns;
    uint32_t completion, completion_arg;
} wtimer_t;
static wtimer_t wtimer_pool[16];

static void *wtimer_thread(void *arg)
{
    wtimer_t *t = (wtimer_t *)arg;
    uint32_t generation = t->generation;
    int64_t period = t->period_100ns, delay = t->first_delay_100ns;
    struct timespec next;
    clock_gettime(CLOCK_MONOTONIC, &next);
    for (;;) {
        next.tv_sec += (time_t)(delay / 10000000);
        next.tv_nsec += (long)((delay % 10000000) * 100);
        while (next.tv_nsec >= 1000000000L) { next.tv_nsec -= 1000000000L; next.tv_sec++; }
        while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &next, NULL) == EINTR) {}
        if (!t->active || generation != t->generation) return NULL;
        if (t->object) void_object_signal(t->object);
        if (t->completion) {
            void_machine_enter();
            uint32_t args[2] = { t->completion_arg, 0 };
            void_call_guest(t->completion, 2, args, 1);
            void_machine_leave();
        }
        if (!period) return NULL;
        delay = period;
    }
}

static wtimer_t *wtimer_slot(uint32_t handle)
{
    void_object *o = void_handle_get(handle, VOID_OBJ_TIMER);
    if (!o) return NULL;
    for (uint32_t i = 0; i < 16; ++i)
        if (wtimer_pool[i].object == o) return &wtimer_pool[i];
    return NULL;
}

static uint32_t wtimer_create_api(int manual_reset)
{
    for (uint32_t i = 0; i < 16; ++i) {
        wtimer_t *t = &wtimer_pool[i];
        if (t->object) continue;
        void_object *o = void_object_new(VOID_OBJ_TIMER, 0);
        if (!o) return 0;
        o->manual_reset = manual_reset ? 1 : 0;
        t->object = o;
        t->active = 0;
        t->generation++;
        t->completion = 0;
        uint32_t handle = void_handle_new(o);
        void_log("[timer] CreateWaitableTimer manual=%d handle=%08X", manual_reset, handle);
        return handle;
    }
    void_set_last_error(ERROR_NOT_ENOUGH_MEMORY_);
    return 0;
}
WINAPI_EXPORT(K32, CreateWaitableTimerA, 3) { return wtimer_create_api(ARG(1) != 0); }
WINAPI_EXPORT(K32, CreateWaitableTimerW, 3) { return wtimer_create_api(ARG(1) != 0); }

WINAPI_EXPORT(K32, SetWaitableTimer, 6)
{
    wtimer_t *t = wtimer_slot(ARG(0));
    if (!t) { void_set_last_error(ERROR_INVALID_HANDLE_); return 0; }
    t->generation++;                 /* retire any thread from a previous arming */
    t->active = 0;
    if (!ARG(1)) return 1;           /* no due time: cancel (with no completion routine) */
    if (!void_vm_readable(ARG(1), 8)) { void_set_last_error(ERROR_INVALID_PARAMETER_); return 0; }
    int64_t due = (int64_t)MEM64(ARG(1));
    int64_t delay;
    if (due < 0) {
        delay = -due;                /* relative, in 100 ns units */
    } else {
        struct timespec now;
        clock_gettime(CLOCK_REALTIME, &now);
        int64_t filetime_now = ((int64_t)now.tv_sec + 11644473600LL) * 10000000LL + now.tv_nsec / 100;
        delay = due - filetime_now;
        if (delay < 0) delay = 0;
    }
    t->first_delay_100ns = delay;
    t->period_100ns = (int64_t)ARG(2) * 10000;
    t->completion = ARG(3);
    t->completion_arg = ARG(4);
    t->active = 1;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 8u << 20);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_create(&(pthread_t){0}, &attr, wtimer_thread, t);
    pthread_attr_destroy(&attr);
    void_log("[timer] SetWaitableTimer handle=%08X first=%lldms period=%dms completion=%08X",
             ARG(0), (long long)(delay / 10000), (int)ARG(2), ARG(3));
    return 1;
}

WINAPI_EXPORT(K32, CancelWaitableTimer, 1)
{
    wtimer_t *t = wtimer_slot(ARG(0));
    if (!t) { void_set_last_error(ERROR_INVALID_HANDLE_); return 0; }
    t->generation++;
    t->active = 0;
    pthread_mutex_lock(&wait_lock);
    t->object->signaled = 0;
    pthread_mutex_unlock(&wait_lock);
    return 1;
}


static uint32_t create_mutex(int initial_owner)
{
    void_object *o = void_object_new(VOID_OBJ_MUTEX, 0);
    if (initial_owner) { o->owner = void_thread_id(); o->recursion = 1; }
    void_set_last_error(0);
    return void_handle_new(o);
}

WINAPI_EXPORT(K32, CreateMutexA, 3) { return create_mutex(ARG(1) != 0); }
WINAPI_EXPORT(K32, CreateMutexW, 3) { return create_mutex(ARG(1) != 0); }
WINAPI_EXPORT(K32, ReleaseMutex, 1)
{
    void_object *o = void_handle_get(ARG(0), VOID_OBJ_MUTEX);
    if (!o) { void_set_last_error(ERROR_INVALID_HANDLE_); return 0; }
    pthread_mutex_lock(&wait_lock);
    if (o->owner != void_thread_id()) { pthread_mutex_unlock(&wait_lock); void_set_last_error(ERROR_NOT_OWNER_); return 0; }
    if (--o->recursion == 0) { o->owner = 0; object_wake(o); }
    pthread_mutex_unlock(&wait_lock);
    return 1;
}

static uint32_t create_semaphore(int initial, int maximum)
{
    void_object *o = void_object_new(VOID_OBJ_SEMAPHORE, 0);
    o->count = initial;
    o->max_count = maximum;
    return void_handle_new(o);
}

WINAPI_EXPORT(K32, CreateSemaphoreA, 4) { return create_semaphore((int)ARG(1), (int)ARG(2)); }
WINAPI_EXPORT(K32, CreateSemaphoreW, 4) { return create_semaphore((int)ARG(1), (int)ARG(2)); }
WINAPI_EXPORT(K32, ReleaseSemaphore, 3)
{
    void_object *o = void_handle_get(ARG(0), VOID_OBJ_SEMAPHORE);
    if (!o) { void_set_last_error(ERROR_INVALID_HANDLE_); return 0; }
    pthread_mutex_lock(&wait_lock);
    int previous = o->count;
    if ((int)ARG(1) <= 0 || previous + (int)ARG(1) > o->max_count) {
        pthread_mutex_unlock(&wait_lock);
        void_set_last_error(0x12Au);  /* ERROR_TOO_MANY_POSTS */
        return 0;
    }
    o->count += (int)ARG(1);
    object_wake(o);
    pthread_mutex_unlock(&wait_lock);
    if (ARG(2)) MEM32(ARG(2)) = (uint32_t)previous;
    return 1;
}

WINAPI_EXPORT(K32, WaitForSingleObject, 2)
{
    uint32_t h = ARG(0);
    return void_wait(1, &h, 0, ARG(1));
}

WINAPI_EXPORT(K32, WaitForSingleObjectEx, 3)
{
    uint32_t h = ARG(0);
    return void_wait(1, &h, 0, ARG(1));
}

WINAPI_EXPORT(K32, WaitForMultipleObjects, 4)
{
    uint32_t count = ARG(0), list[64];
    if (!count || count > 64) { void_set_last_error(ERROR_INVALID_PARAMETER_); return WAIT_FAILED_; }
    for (uint32_t i = 0; i < count; ++i) list[i] = MEM32(ARG(1) + 4 * i);
    return void_wait((int)count, list, ARG(2) != 0, ARG(3));
}

#ifdef RECOMP_THREADED
/* Lock-free shim (core.c's list): Sleep(0) spin-waits came in at up to 600,000 calls a second, and through the
 * machine lock each one was a hand-over. Nothing here touches the host's state. */
static void sleep_ms(uint32_t ms)
{
    if (!ms) { sched_yield(); return; }
    struct timespec ts = { (time_t)(ms / 1000u), (long)(ms % 1000u) * 1000000L };
    while (nanosleep(&ts, &ts) && errno == EINTR) {}
}
#else
static void sleep_ms(uint32_t ms)
{
    if (!ms) {
        if (machine_contended()) yield_hook();
        else sched_yield();
        return;
    }
    void_blocking_begin();
    struct timespec ts = { (time_t)(ms / 1000u), (long)(ms % 1000u) * 1000000L };
    while (nanosleep(&ts, &ts) && errno == EINTR) {}
    void_blocking_end();
}
#endif

WINAPI_EXPORT(K32, Sleep, 1) { sleep_ms(ARG(0)); return 0; }
WINAPI_EXPORT(K32, SleepEx, 2) { sleep_ms(ARG(0)); return 0; }
WINAPI_EXPORT(K32, SwitchToThread, 0) { sleep_ms(0); return 1; }

/* ---------------------------------------------------------------- threads */
static void thread_object_destroy(void_object *o) { (void)o; }

/* Every guest thread waits while another holds the machine, so a holder on a
 * little core stretches everyone's time: on the Helio G90T the Sound.dll
 * stream thread decoded Vorbis on an A55 (cpu_capacity 435 against the A76's
 * 1024) while the main thread waited for the machine. Guest threads run on
 * the biggest cores (cpu_capacity, else the highest maximum frequency).
 * Host threads may inherit their creator's mask; this code does not restore
 * a default mask for the mixer or workers created inside a driver.
 * VOID_BIG_CORES=0 turns this off. */
static cpu_set_t big_cores;
static int big_cores_count;
static pthread_once_t big_cores_once = PTHREAD_ONCE_INIT;
static cpu_set_t native_worker_original_mask;
static int native_worker_original_valid;

static long cpu_value(int cpu, const char *name)
{
    char path[96];
    snprintf(path, sizeof path, "/sys/devices/system/cpu/cpu%d/%s", cpu, name);
    FILE *f = fopen(path, "r");
    if (!f) return -1;
    long value = -1;
    if (fscanf(f, "%ld", &value) != 1) value = -1;
    fclose(f);
    return value;
}

static void big_cores_init(void)
{
    /* Capture Android's allowed mask before the first guest pin. Native
     * audio/driver pthreads otherwise inherit the guest's single prime core. */
    native_worker_original_valid = sched_getaffinity(0, sizeof native_worker_original_mask,
                                                    &native_worker_original_mask) == 0;
    const char *env = getenv("VOID_BIG_CORES");
    if (env && *env == '0') return;
    long value[CPU_SETSIZE];
    int cpus = 0, use_capacity = cpu_value(0, "cpu_capacity") > 0;
    for (; cpus < CPU_SETSIZE; ++cpus) {
        value[cpus] = use_capacity ? cpu_value(cpus, "cpu_capacity") : cpu_value(cpus, "cpufreq/cpuinfo_max_freq");
        if (value[cpus] <= 0) break;
    }
    long best = 0, worst = 0;
    for (int i = 0; i < cpus; ++i) {
        if (value[i] > best) best = value[i];
        if (!worst || value[i] < worst) worst = value[i];
    }
    if (cpus < 2 || best == worst) return;       /* homogeneous or unknown: leave the scheduler alone */
    CPU_ZERO(&big_cores);
#ifdef RECOMP_THREADED
    /* Guest threads run at once: every core above the little ones (the 865's prime and three big cores). */
    for (int i = 0; i < cpus; ++i) if (value[i] > worst) { CPU_SET(i, &big_cores); ++big_cores_count; }
#else
    for (int i = 0; i < cpus; ++i) if (value[i] == best) { CPU_SET(i, &big_cores); ++big_cores_count; }
#endif
    char list[64] = "";
    for (int i = 0, n = 0; i < cpus && n < 56; ++i)
        if (CPU_ISSET(i, &big_cores)) n += snprintf(list + n, sizeof list - (size_t)n, "%s%d", n ? "," : "", i);
    void_log("[void] guest threads run on cpus %s (%s %ld; others %ld)", list,
        use_capacity ? "capacity" : "max frequency", best, worst);
}

static __attribute__((noinline, cold)) void pin_guest_thread_slow(lock_tls_t *lk)
{
    /* At most once a second per thread: machine_acquire runs at every shim call with RECOMP_THREADED (hundreds of
     * thousands a second, Direct3D's above all), and a sched_setaffinity each time cost the render thread over half
     * its time in the kernel. Android's lifecycle affinity resets are rare. */
    uint64_t now = now_ns();
    if (lk->pinned_ns && now - lk->pinned_ns < 1000000000ull) return;
    lk->pinned_ns = now;
    pthread_once(&big_cores_once, big_cores_init);
    if (big_cores_count) sched_setaffinity(0, sizeof big_cores, &big_cores);
}

enum { NATIVE_AFFINITY_SCOPES = 16 };
static __thread cpu_set_t native_affinity_saved[NATIVE_AFFINITY_SCOPES];
static __thread unsigned char native_affinity_valid[NATIVE_AFFINITY_SCOPES];
static __thread unsigned native_affinity_depth;

/* Private creation-only scope. Existing guest threads retain their policy;
 * newly created native workers may use Android's original allowed CPUs. */
void void_native_worker_affinity_begin(void)
{
    int saved_errno = errno;
    pthread_once(&big_cores_once, big_cores_init);
    unsigned slot = native_affinity_depth++;
    if (slot < NATIVE_AFFINITY_SCOPES) {
        native_affinity_valid[slot] = native_worker_original_valid &&
            sched_getaffinity(0, sizeof native_affinity_saved[slot], &native_affinity_saved[slot]) == 0;
        /* Never expand a mask that cannot subsequently be restored. */
        if (native_affinity_valid[slot])
            (void)sched_setaffinity(0, sizeof native_worker_original_mask, &native_worker_original_mask);
    }
    errno = saved_errno;
}

void void_native_worker_affinity_end(void)
{
    int saved_errno = errno;
    if (native_affinity_depth) {
        unsigned slot = --native_affinity_depth;
        if (slot < NATIVE_AFFINITY_SCOPES && native_affinity_valid[slot]) {
            if (sched_setaffinity(0, sizeof native_affinity_saved[slot], &native_affinity_saved[slot]))
                void_log("[void] native creation affinity restore failed: %s", strerror(errno));
            native_affinity_valid[slot] = 0;
        }
    }
    errno = saved_errno;
}

/* Native worker entry only, before its user function. Lazy driver workers
 * may be born after a creation scope has ended; they need a permanent reset
 * on their own thread, with no scope stack and no parent-affinity change. */
int void_native_worker_affinity_apply(void)
{
    extern void void_adpf_register_worker(void);
    void_adpf_register_worker();
    int saved_errno = errno, result = 0;
    pthread_once(&big_cores_once, big_cores_init);
    if (t_self && t_self->depth > 0)
        void_log("[void] refused native-worker affinity reset on a guest machine holder");
    else if (!native_worker_original_valid)
        void_log("[void] native-worker original Android affinity is unavailable");
    else if (sched_setaffinity(0, sizeof native_worker_original_mask, &native_worker_original_mask))
        void_log("[void] native-worker affinity reset failed: %s", strerror(errno));
    else result = 1;
    errno = saved_errno;
    return result;
}

static void *thread_main(void *arg)
{
    void_thread *t = (void_thread *)arg;
    t_self = t;
    pin_guest_thread();
    if (t->suspended) {
        pthread_mutex_lock(&wait_lock);
        while (t->suspended) pthread_cond_wait(&wait_cond, &wait_lock);
        pthread_mutex_unlock(&wait_lock);
    }
    void_machine_enter();
    if (!setjmp(t->exit_jb)) {
        t->exit_armed = 1;
        uint32_t args[1] = { t->param };
        g_esp = t->stack_hi - 0x100;
        g_fs_base = t->tib;
        tls_thread_callbacks(2);            /* DLL_THREAD_ATTACH */
        t->exit_code = void_call_guest(t->start, 1, args, 2);
    }
    t->exit_armed = 0;
    g_esp = t->stack_hi - 0x100;
    g_fs_base = t->tib;
    tls_thread_callbacks(3);                /* DLL_THREAD_DETACH, including ExitThread */
    VLOG("[void] guest thread %u exits with %u", t->id, t->exit_code);
    void_machine_leave();
    pthread_mutex_lock(&wait_lock);
    t->object->signaled = 1;
    t->object->count = (int)t->exit_code;
    object_wake(t->object);
    pthread_cond_broadcast(&wait_cond);
    pthread_mutex_unlock(&wait_lock);
    void_object_release(t->object);
    return NULL;
}

WINAPI_EXPORT(K32, CreateThread, 6)
{
    uint32_t stack = ARG(1), start = ARG(2), param = ARG(3), flags = ARG(4), tid_out = ARG(5);
    void_thread *t = thread_new((flags & 0x10000u) ? stack : (stack > GUEST_STACK_DEFAULT ? stack : 0));
    t->start = start;
    t->param = param;
    t->guest_owned = 1;
    t->suspended = (flags & 4u) != 0;     /* CREATE_SUSPENDED */
    t->object = void_object_new(VOID_OBJ_THREAD, 0);
    t->object->data = t;
    t->object->destroy = thread_object_destroy;
    t->object->refs = 2;                  /* the handle and the running thread */
    uint32_t handle = void_handle_new(t->object);
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, HOST_STACK_SIZE);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    if (pthread_create(&t->pt, &attr, thread_main, t)) {
        pthread_attr_destroy(&attr);
        void_handle_close(handle);
        void_set_last_error(ERROR_NOT_ENOUGH_MEMORY_);
        return 0;
    }
    pthread_attr_destroy(&attr);
    if (tid_out) MEM32(tid_out) = t->id;
    VLOG("[void] CreateThread start=%08X param=%08X id=%u handle=%08X%s", start, param, t->id, handle,
        t->suspended ? " suspended" : "");
    return handle;
}

WINAPI_EXPORT(K32, ResumeThread, 1)
{
    void_object *o = void_handle_get(ARG(0), VOID_OBJ_THREAD);
    if (!o || !o->data) return 0xFFFFFFFFu;
    void_thread *t = (void_thread *)o->data;
    pthread_mutex_lock(&wait_lock);
    uint32_t previous = (uint32_t)t->suspended;
    t->suspended = 0;
    pthread_cond_broadcast(&wait_cond);
    pthread_mutex_unlock(&wait_lock);
    return previous;
}

RAW_EXPORT(K32, ExitThread)
{
    void_thread *t = void_thread_self();
    t->exit_code = ARG(0);
    if (!t->exit_armed) void_fatal("ExitThread on a thread without a guest root frame");
    void_eh_reset_thread();
    longjmp(t->exit_jb, 1);
}

WINAPI_EXPORT(K32, GetExitCodeThread, 2)
{
    void_object *o = void_handle_get(ARG(0), VOID_OBJ_THREAD);
    if (!o) { void_set_last_error(ERROR_INVALID_HANDLE_); return 0; }
    MEM32(ARG(1)) = o->signaled ? (uint32_t)o->count : 259u;   /* STILL_ACTIVE */
    return 1;
}

WINAPI_EXPORT(K32, TerminateThread, 2)
{
    void_log("[void] TerminateThread(%08X, %u) requested by %08X: unsupported, ignored", ARG(0), ARG(1), g_cur_func);
    return 0;
}

WINAPI_EXPORT(K32, GetThreadPriority, 1) { return 0; }
WINAPI_EXPORT(K32, SetThreadPriority, 2) { return 1; }
static int current_process_handle(uint32_t handle)
{
    return handle == 0xFFFFFFFFu || void_handle_get(handle, VOID_OBJ_PROCESS) != NULL;
}

WINAPI_EXPORT(K32, GetProcessAffinityMask, 3)
{
    if (!current_process_handle(ARG(0))) { void_set_last_error(ERROR_INVALID_HANDLE_); return 0; }
    if (!ARG(1) || !ARG(2) || !void_vm_writable(ARG(1), 4) || !void_vm_writable(ARG(2), 4)) {
        void_set_last_error(998); return 0;
    }
    pthread_once(&cpu_model_once, cpu_model_init);
    MEM32(ARG(1)) = guest_process_mask;
    MEM32(ARG(2)) = guest_system_mask;
    return 1;
}

WINAPI_EXPORT(K32, SetProcessAffinityMask, 2)
{
    uint32_t mask = ARG(1);
    if (!mask) { void_set_last_error(ERROR_INVALID_PARAMETER_); return 0; }
    if (!current_process_handle(ARG(0))) { void_set_last_error(ERROR_INVALID_HANDLE_); return 0; }
    pthread_once(&cpu_model_once, cpu_model_init);
    if (mask & ~guest_system_mask) { void_set_last_error(ERROR_INVALID_PARAMETER_); return 0; }
    pthread_mutex_lock(&threads_lock);
    guest_process_mask = mask;
    /* Native SetProcess resets every existing thread's mask, including when
     * the new process mask equals the previous value. New threads inherit it. */
    for (void_thread *thread = all_threads; thread; thread = thread->next_thread) {
        thread->affinity_mask = mask; select_virtual_cpu(thread);
    }
    pthread_mutex_unlock(&threads_lock);
    return 1;
}

WINAPI_EXPORT(K32, SetThreadAffinityMask, 2)
{
    void_object *object = void_handle_get(ARG(0), VOID_OBJ_THREAD);
    void_thread *thread = object ? object->data : NULL;
    if (!thread) { void_set_last_error(ERROR_INVALID_HANDLE_); return 0; }
    uint32_t mask = ARG(1);
    pthread_once(&cpu_model_once, cpu_model_init);
    if (!mask || (mask & ~guest_process_mask)) { void_set_last_error(ERROR_INVALID_PARAMETER_); return 0; }
    uint32_t previous = thread->affinity_mask;
    thread->affinity_mask = mask; select_virtual_cpu(thread);
    return previous;
}
WINAPI_EXPORT(K32, SetThreadIdealProcessor, 2) { return 0; }

WINAPI_EXPORT(K32, DuplicateHandle, 7)
{
    uint32_t source = ARG(1), target_out = ARG(3), options = ARG(6);
    uint32_t h;
    if (source == 0xFFFFFFFEu) {
        void_object *o = void_thread_self()->object;
        pthread_mutex_lock(&handle_lock);
        ++o->refs;
        pthread_mutex_unlock(&handle_lock);
        h = void_handle_new(o);
    } else if (source == 0xFFFFFFFFu) {
        void_object *o = void_object_new(VOID_OBJ_PROCESS, 0);
        h = void_handle_new(o);
    } else {
        h = void_handle_dup(source);
    }
    if (!h) { void_set_last_error(ERROR_INVALID_HANDLE_); return 0; }
    if (options & 1u) void_handle_close(source);   /* DUPLICATE_CLOSE_SOURCE */
    if (target_out) MEM32(target_out) = h;
    return 1;
}

WINAPI_EXPORT(K32, CloseHandle, 1)
{
    uint32_t h = ARG(0);
    if (h == 0xFFFFFFFEu || h == 0xFFFFFFFFu) return 1;
    if (!void_handle_close(h)) {
        void_set_last_error(ERROR_INVALID_HANDLE_);
        return 0;
    }
    return 1;
}

/* Stall watchdog: when no guest thread has taken the machine for 5 s, log once what every guest thread is
 * doing (blocked in which call, from which guest return address, or holding the machine in host code). */
static void *stall_watchdog(void *unused)
{
    (void)unused;
    uint64_t seen = 0;
    int quiet = 0, dumped = 0;
    for (int second = 0;; ++second) {
        sleep(1);
#ifdef RECOMP_THREADED
        if (second % 10 == 9) { extern void void_thunk_gate_report(void); void_thunk_gate_report(); }
#endif
        uint64_t now = __atomic_load_n(&machine_acquires, __ATOMIC_RELAXED);
        if (now != seen) { seen = now; quiet = 0; dumped = 0; continue; }
        if (++quiet < 5 || dumped) continue;
        dumped = 1;
        void_log("[stall] no guest thread took the machine for %d s; guest threads:", quiet);
        pthread_mutex_lock(&threads_lock);
        for (void_thread *t = all_threads; t; t = t->next_thread) {
            if (t->blocked) {
                uint32_t owner = t->why && !strcmp(t->why, "EnterCriticalSection") && t->why_arg ? MEM32(t->why_arg + 12) : 0;
                void_log("[stall]  thread %u (start %08X): %s %08X, returns to %08X (in %08X)%s%u", t->id, t->start,
                         t->why ? t->why : "?", t->why_arg, t->why_ret, t->why_func, owner ? ", owner thread " : "",
                         owner);
            } else {
                void_log("[stall]  thread %u (start %08X): depth %d, not in a guest wait (holds the machine in host "
                         "code, or outside the guest); esp %08X ret %08X", t->id, t->start, t->depth, t->regs.esp,
                         t->regs.esp ? MEM32(t->regs.esp) : 0);
                if (t->depth > 0 && t->pt) {
                    void_log("[stall]  thread %u host stack:", t->id);
                    pthread_kill(t->pt, SIGUSR2);
                    usleep(200000);
                }
            }
        }
        pthread_mutex_unlock(&threads_lock);
        /* And DXVK's own threads (dxvk-cs, -submit, -queue, ...): where each sleeps. */
        DIR *tasks = opendir("/proc/self/task");
        struct dirent *entry;
        while (tasks && (entry = readdir(tasks))) {
            char path[96], name[32] = "";
            snprintf(path, sizeof path, "/proc/self/task/%s/comm", entry->d_name);
            FILE *comm = fopen(path, "r");
            if (!comm) continue;
            if (fgets(name, sizeof name, comm)) name[strcspn(name, "\n")] = 0;
            fclose(comm);
            if (strncmp(name, "dxvk", 4)) continue;
            void_log("[stall]  host thread %s %s:", entry->d_name, name);
            syscall(SYS_tgkill, getpid(), atoi(entry->d_name), SIGUSR2);
            usleep(200000);
        }
        if (tasks) closedir(tasks);
        void_log_flush();
    }
    return NULL;
}

void void_install_stall_signal(void);

void void_threads_init(void)
{
#ifdef RECOMP_THREADED
    void_log("[void] RECOMP_THREADED: guest threads run lifted code in parallel; the lock guards the host only");
#else
    recomp_yield_hook = yield_hook;
#endif
    void_install_stall_signal();
    pthread_t watchdog;
    if (!pthread_create(&watchdog, NULL, stall_watchdog, NULL)) pthread_detach(watchdog);
}

/* The thread that runs the game's entry point. */
void void_thread_bind_main(void)
{
    void_thread *t = void_thread_self();
    (void)t;
}

void void_thread_exit_current_for_process(void) {}
