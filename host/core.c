/* Register file, dispatch, CPUID, x87 helpers and fatal diagnostics. */
#define _GNU_SOURCE
#include "host.h"
#include <dlfcn.h>
#include <errno.h>
#include <signal.h>
#include <ucontext.h>
#include <stdatomic.h>
#include <string.h>
#include <unistd.h>
#include <sys/mman.h>
#ifdef __ANDROID__
#include <android/log.h>
#endif

/* ------------------------------------------------------------ register file */
#ifdef RECOMP_CPU_SLOT
/* A thread's guest CPU block (recomp_types.h): made on its first use, with the reset state the variables had as
 * initialisers, and freed when the thread exits. */
static pthread_key_t cpu_key;
static pthread_once_t cpu_key_once = PTHREAD_ONCE_INIT;
static void cpu_free(void *block)
{
    ((recomp_cpu_t **)__builtin_thread_pointer())[RECOMP_CPU_TP_SLOT] = NULL;
    free(block);
}
static void cpu_key_init(void) { pthread_key_create(&cpu_key, cpu_free); }
VOID_HIDDEN recomp_cpu_t *recomp_cpu_create(void)
{
    /* recomp_cpu's slot read may be shared within a function, so a function entered before the block existed
     * asks again: the existing block is the answer. */
    recomp_cpu_t *existing = ((recomp_cpu_t **)__builtin_thread_pointer())[RECOMP_CPU_TP_SLOT];
    if (existing) return existing;
    recomp_cpu_t *cpu = NULL;
    if (posix_memalign((void **)&cpu, 64, sizeof *cpu) || !cpu) abort();
    memset(cpu, 0, sizeof *cpu);
    cpu->r_fp_sp = RECOMP_X87_SLOTS / 2;
    cpu->r_fp_top = cpu->r_fp_sp;   /* TOP 0 (recomp_types.h: g_fp_top is TOP + sp) */
    cpu->r_fpu_cw = 0x027F;
    cpu->r_fp_round_mask = cpu->r_fp_store_mask = ~0ull;
    cpu->r_mxcsr = 0x1F80;
    cpu->r_fpu_cmp = 1;
    pthread_once(&cpu_key_once, cpu_key_init);
    pthread_setspecific(cpu_key, cpu);
    ((recomp_cpu_t **)__builtin_thread_pointer())[RECOMP_CPU_TP_SLOT] = cpu;
    return cpu;
}
#endif
#ifndef RECOMP_CPU_SLOT
VOID_HIDDEN RECOMP_TLS uint32_t g_eax, g_ecx, g_edx, g_esp, g_ebx, g_esi, g_edi, g_ebp;
#endif
#ifdef RECOMP_X87_WINDOW
#ifndef RECOMP_CPU_SLOT
VOID_HIDDEN RECOMP_TLS double g_st_win[RECOMP_X87_SLOTS];
#endif
#ifndef RECOMP_CPU_SLOT
VOID_HIDDEN RECOMP_TLS int64_t g_st_i64_win[RECOMP_X87_SLOTS];
#endif
#ifndef RECOMP_CPU_SLOT
VOID_HIDDEN RECOMP_TLS int g_fp_sp = RECOMP_X87_SLOTS / 2;
#endif
#else
VOID_HIDDEN RECOMP_TLS double g_st[8];
#endif
#ifndef RECOMP_CPU_SLOT
VOID_HIDDEN RECOMP_TLS int g_fp_top
#ifdef RECOMP_X87_WINDOW
    = RECOMP_X87_SLOTS / 2   /* TOP 0 + sp */
#endif
    ;
#endif
#ifndef RECOMP_CPU_SLOT
VOID_HIDDEN RECOMP_TLS uint16_t g_fpu_cw = 0x027F;
#endif
#ifndef RECOMP_CPU_SLOT
VOID_HIDDEN RECOMP_TLS uint64_t g_fp_round_mask = ~0ull, g_fp_store_mask = ~0ull;   /* of 0x027F (fp_cw_masks) */
#endif
#ifndef RECOMP_CPU_SLOT
VOID_HIDDEN RECOMP_TLS uint16_t g_seg_cs, g_seg_ds, g_seg_es, g_seg_fs, g_seg_gs, g_seg_ss;
#endif
#ifndef RECOMP_CPU_SLOT
VOID_HIDDEN RECOMP_TLS uint64_t g_mm[8];
#endif
#ifndef RECOMP_CPU_SLOT
VOID_HIDDEN RECOMP_TLS xmm_t g_xmm[8];
#endif
#ifndef RECOMP_CPU_SLOT
VOID_HIDDEN RECOMP_TLS uint32_t g_mxcsr = 0x1F80;
#endif
#ifndef RECOMP_CPU_SLOT
VOID_HIDDEN RECOMP_TLS uint32_t g_fs_base, g_gs_base, g_es_base;
#endif
VOID_HIDDEN ptrdiff_t g_mem_base = (ptrdiff_t)VOID_GUEST_BASE;
#ifndef RECOMP_CPU_SLOT
VOID_HIDDEN RECOMP_TLS uint32_t g_cur_func;
#endif
VOID_HIDDEN RECOMP_TLS uint32_t g_icall_trace[ICALL_TRACE_SIZE], g_icall_from[ICALL_TRACE_SIZE];
VOID_HIDDEN RECOMP_TLS uint32_t g_icall_trace_idx, g_icall_count;
#ifndef RECOMP_CPU_SLOT
VOID_HIDDEN RECOMP_TLS uint32_t g_flag_k, g_flag_a, g_flag_b, g_flag_cf;
#endif
#ifndef RECOMP_CPU_SLOT
VOID_HIDDEN RECOMP_TLS int void_fpu_cmp = 1;
#endif
#ifndef RECOMP_X87_WINDOW
VOID_HIDDEN RECOMP_TLS int64_t g_st_i64[8];
#endif
VOID_HIDDEN void (*recomp_yield_hook)(void);
#ifndef RECOMP_CPU_SLOT
VOID_HIDDEN RECOMP_TLS uint32_t g_backedges;
#endif
VOID_HIDDEN volatile int recomp_unaligned_atomic_lock;   /* recomp_types.h: unaligned lock-prefixed operands */
#define VOID_ENTER_RING 1024
VOID_HIDDEN RECOMP_TLS uint32_t g_enter_trace[VOID_ENTER_RING];
VOID_HIDDEN RECOMP_TLS uint32_t g_enter_idx;

int void_verbose;

void void_regs_save(void_regs *r)
{
    r->eax = g_eax; r->ecx = g_ecx; r->edx = g_edx; r->ebx = g_ebx;
    r->esp = g_esp; r->ebp = g_ebp; r->esi = g_esi; r->edi = g_edi;
    r->fs = g_fs_base; r->cur = g_cur_func;
    r->flag_k = g_flag_k; r->flag_a = g_flag_a; r->flag_b = g_flag_b; r->flag_cf = g_flag_cf;
    memcpy(r->st, g_st, sizeof g_st);
    memcpy(r->st_i64, g_st_i64, sizeof g_st_i64);
    r->fp_top = RECOMP_FP_TOP_GET(); r->fpu_cmp = void_fpu_cmp; r->fpu_cw = g_fpu_cw;
    r->fp_round_mask = g_fp_round_mask; r->fp_store_mask = g_fp_store_mask;
    memcpy(r->mm, g_mm, sizeof g_mm);
    memcpy(r->xmm, g_xmm, sizeof g_xmm);
    r->mxcsr = g_mxcsr;
    r->eh_frames = g_eh_frames; r->eh_obj = g_eh_obj; r->eh_info = g_eh_info;
    r->backedges = g_backedges;
}

void void_regs_load(const void_regs *r)
{
    g_eax = r->eax; g_ecx = r->ecx; g_edx = r->edx; g_ebx = r->ebx;
    g_esp = r->esp; g_ebp = r->ebp; g_esi = r->esi; g_edi = r->edi;
    g_fs_base = r->fs; g_cur_func = r->cur;
    g_flag_k = r->flag_k; g_flag_a = r->flag_a; g_flag_b = r->flag_b; g_flag_cf = r->flag_cf;
    memcpy(g_st, r->st, sizeof g_st);
    memcpy(g_st_i64, r->st_i64, sizeof g_st_i64);
    RECOMP_FP_TOP_SET(r->fp_top); void_fpu_cmp = r->fpu_cmp; g_fpu_cw = r->fpu_cw;
    g_fp_round_mask = r->fp_round_mask; g_fp_store_mask = r->fp_store_mask;
    memcpy(g_mm, r->mm, sizeof g_mm);
    memcpy(g_xmm, r->xmm, sizeof g_xmm);
    g_mxcsr = r->mxcsr;
    g_eh_frames = (recomp_ehframe_t *)r->eh_frames; g_eh_obj = r->eh_obj; g_eh_info = r->eh_info;
    g_backedges = r->backedges;
}

/* --------------------------------------------------------------- logging */
static pthread_mutex_t log_lock = PTHREAD_MUTEX_INITIALIZER;
static FILE *log_file;
#include "crash.inc"

void void_log_open(const char *path)
{
    pthread_mutex_lock(&log_lock);
    if (log_file) fclose(log_file);
    log_file = path ? fopen(path, "w") : NULL;
    if (log_file) setvbuf(log_file, NULL, _IOLBF, 0);
    pthread_mutex_unlock(&log_lock);
    if (path) void_crash_open(path);
}

static void log_va(const char *fmt, va_list ap)
{
    char line[2048];
    vsnprintf(line, sizeof line, fmt, ap);
    pthread_mutex_lock(&log_lock);
    fprintf(stderr, "%s\n", line);
    if (log_file) fprintf(log_file, "%s\n", line);
#ifdef __ANDROID__
    __android_log_write(ANDROID_LOG_INFO, PORT_LOG_TAG, line);
#endif
    pthread_mutex_unlock(&log_lock);
}

void void_log(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    log_va(fmt, ap);
    va_end(ap);
}

void void_log_flush(void)
{
    pthread_mutex_lock(&log_lock);
    fflush(stderr);
    if (log_file) fflush(log_file);
    pthread_mutex_unlock(&log_lock);
}

/* ------------------------------------------------------------- dispatch */
typedef struct { uint32_t va; void_fn fn; } slot_t;
/* With RECOMP_THREADED guest threads look targets up while the host (holding its lock) may add one: the table is
 * one published block, a slot's function is stored before its VA (release; readers acquire the VA), and a grown
 * table never frees the one it replaced (a reader may still be probing it; it grows a few times at start-up). */
typedef struct { uint32_t mask, used; slot_t s[]; } dtable_t;
static dtable_t *dtab;
static uint32_t image_lo[64], image_hi[64];
static int image_count;

static inline uint32_t hash_va(uint32_t va) { return (va * 0x9E3779B1u) >> 7; }

static void dispatch_put(uint32_t va, void_fn fn);
static void dtab_insert(dtable_t *d, uint32_t va, void_fn fn)
{
    for (uint32_t i = hash_va(va) & d->mask;; i = (i + 1) & d->mask) {
        if (!d->s[i].va) { d->s[i].fn = fn; __atomic_store_n(&d->s[i].va, va, __ATOMIC_RELEASE); ++d->used; return; }
    }
}

static void table_grow(void)
{
    dtable_t *old = dtab;
    uint32_t capacity = old ? (old->mask + 1) * 2 : 1u << 18;
    dtable_t *d = (dtable_t *)calloc(1, sizeof *d + (size_t)capacity * sizeof(slot_t));
    if (!d) void_fatal("dispatch table allocation failed");
    d->mask = capacity - 1;
    if (old)
        for (uint32_t i = 0; i <= old->mask; ++i)
            if (old->s[i].va) dtab_insert(d, old->s[i].va, old->s[i].fn);
    __atomic_store_n(&dtab, d, __ATOMIC_RELEASE);   /* the old block stays: a reader may be inside it */
}

/* A direct-mapped cache in front of the table for void_resolve. Indirect
 * calls (C++ virtual calls above all) hit the same few thousand targets over
 * and over, and the table (megabytes) misses the data cache on nearly every
 * probe. Only the thread holding the machine resolves, so plain stores do.
 * 16K entries: with 4K, a busy level missed into the 8 MiB table
 * (void_dispatch_find + module scan) thousands of times per frame. */
#define RESOLVE_CACHE_BITS 14
/* Each entry is one 64-bit word, read and written whole (no torn VA/function pairs between threads): the VA in
 * the low half, the function's offset from void_resolve in the high half. A function too far away for 32 bits
 * is simply not cached. */
static uint64_t resolve_cache[1u << RESOLVE_CACHE_BITS];
recomp_func_t void_resolve(uint32_t va);
static inline uint64_t resolve_pack(uint32_t va, void_fn fn)
{
    intptr_t offset = (intptr_t)fn - (intptr_t)void_resolve;
    if (offset != (intptr_t)(int32_t)offset) return 0;
    return (uint64_t)(uint32_t)(int32_t)offset << 32 | va;
}
static inline recomp_func_t resolve_unpack(uint64_t entry)
{
    return (recomp_func_t)((intptr_t)void_resolve + (intptr_t)(int32_t)(uint32_t)(entry >> 32));
}
static inline uint32_t resolve_slot(uint32_t va) { return (va * 0x9E3779B1u) >> (32 - RESOLVE_CACHE_BITS); }

/* Every per-site indirect-call cache (recomp_types.h) that was ever filled.
 * A site registers on its first fill; a flush clears the keys and keeps the
 * fill counts, so the list holds each site once. */
static recomp_icache_t **icache_sites;
static size_t icache_count, icache_capacity;

/* Polymorphic sites (site-cache absent or 1). The inline entry keeps the first
 * target a site saw; its second distinct target gives it a 64-byte extension
 * with four more (round-robin), named by the fill word (SITE_EXT | index). In a
 * busy level (2026-11-08) the misses of the single-entry caches were
 * spread over hundreds of virtual-call sites, and 70% of void_resolve_site's
 * samples waited on the shared 256 KiB resolve cache; an extension stays in L1
 * with its site. A site whose extension keeps missing (more misses than hits
 * after SITE_BIG_AFTER misses: a script VM's native dispatch) gets its own
 * 256-entry direct-mapped table (SITE_BIG | index). The pools are reserved
 * address space; only touched pages become resident. site-cache = 0 keeps the
 * single-entry caches (64 fills, then the shared cache); 2 adds a statistics
 * line per frame-statistics interval. Only the machine holder runs lifted code,
 * so nothing here needs synchronisation. */
#define SITE_EXT 0x80000000u
#define SITE_BIG 0x40000000u
#define SITE_INDEX 0x3FFFFFFFu
#define SITE_EXT_SLOTS 4u
#define SITE_EXT_MAX 65536u
#define SITE_BIG_BITS 8u
#define SITE_BIG_MAX 512u
#define SITE_BIG_AFTER 512u
typedef struct {
    uint32_t key[SITE_EXT_SLOTS];      /* ~VA as the inline key: 0 matches no target */
    uint32_t next, misses;
    uint64_t hits;
    recomp_func_t fn[SITE_EXT_SLOTS];
} site_ext;
typedef struct { uint32_t key, unused; recomp_func_t fn; } site_big_entry;
typedef struct { site_big_entry e[1u << SITE_BIG_BITS]; } site_big;
_Static_assert(sizeof(site_ext) == 64, "an extension is one cache line");
static site_ext *site_exts;
static site_big *site_bigs;
static recomp_icache_t **site_ext_owner;   /* for the statistics */
static uint32_t site_ext_used, site_big_used;
static recomp_icache_t *site_big_owner[SITE_BIG_MAX];
static uint64_t site_big_hits[SITE_BIG_MAX], site_big_misses[SITE_BIG_MAX];
static uint64_t site_slow_calls;
static int site_cache_mode;            /* void_site_cache_init sets it before guest code runs */

static void icache_flush(void)
{
    for (size_t i = 0; i < icache_count; ++i) icache_sites[i]->key = 0;
    for (uint32_t i = 0; i < site_ext_used; ++i) memset(site_exts[i].key, 0, sizeof site_exts[i].key);
    for (uint32_t i = 0; i < site_big_used; ++i)
        for (uint32_t k = 0; k < (1u << SITE_BIG_BITS); ++k) site_bigs[i].e[k].key = 0;
}

static inline uint32_t site_big_slot(uint32_t va) { return (va * 0x9E3779B1u) >> (32 - SITE_BIG_BITS); }

/* The first fill: the site joins the flush list. */
static __attribute__((noinline)) recomp_func_t site_first(recomp_icache_t *site, uint32_t va)
{
    recomp_func_t fn = void_resolve(va);
    if (icache_count == icache_capacity) {
        size_t capacity = icache_capacity ? icache_capacity * 2 : 65536;
        recomp_icache_t **grown = (recomp_icache_t **)realloc(icache_sites, capacity * sizeof *grown);
        if (!grown) return fn;                 /* uncached: still correct */
        icache_sites = grown;
        icache_capacity = capacity;
    }
    icache_sites[icache_count++] = site;
    site->fills = 1;
    site->fn = fn;
    site->key = ~va;
    return fn;
}

/* A filled single-entry site missed: refill (after a flush, in mode 0, or with
 * the pool used up) or move the new target into an extension. */
static __attribute__((noinline)) recomp_func_t site_second(recomp_icache_t *site, uint32_t va)
{
    recomp_func_t fn = void_resolve(va);
    if (site_cache_mode && site->key && site_ext_used < SITE_EXT_MAX) {
        const uint32_t index = site_ext_used++;
        site_ext *x = &site_exts[index];
        x->key[0] = ~va;
        x->fn[0] = fn;
        x->next = 1;
        site_ext_owner[index] = site;
        site->fills = SITE_EXT | index;
        return fn;
    }
    if (site->fills >= RECOMP_ICACHE_FILLS) return fn;
    ++site->fills;
    site->fn = fn;
    site->key = ~va;
    return fn;
}

static __attribute__((noinline)) recomp_func_t site_ext_miss(recomp_icache_t *site, site_ext *x, uint32_t va)
{
    recomp_func_t fn = void_resolve(va);
    if (!site->key) {                          /* flushed: the inline entry first */
        site->fn = fn;
        site->key = ~va;
        return fn;
    }
    ++x->misses;
    if (x->misses >= SITE_BIG_AFTER && x->misses > x->hits && site_big_used < SITE_BIG_MAX) {
        const uint32_t index = site_big_used++;
        site_big *t = &site_bigs[index];
        for (uint32_t i = 0; i < SITE_EXT_SLOTS; ++i) {
            if (!x->key[i]) continue;
            site_big_entry *e = &t->e[site_big_slot(~x->key[i])];
            e->key = x->key[i];
            e->fn = x->fn[i];
        }
        site_big_entry *e = &t->e[site_big_slot(va)];
        e->key = ~va;
        e->fn = fn;
        site_big_owner[index] = site;
        site_big_misses[index] = x->misses;
        site_big_hits[index] = x->hits;
        site->fills = SITE_BIG | index;
        return fn;
    }
    const uint32_t slot = x->next;
    x->next = (slot + 1) & (SITE_EXT_SLOTS - 1);
    x->key[slot] = ~va;
    x->fn[slot] = fn;
    return fn;
}

static __attribute__((noinline)) recomp_func_t site_big_miss(recomp_icache_t *site, uint32_t index, uint32_t va)
{
    recomp_func_t fn = void_resolve(va);
    if (!site->key) {
        site->fn = fn;
        site->key = ~va;
        return fn;
    }
    ++site_big_misses[index];
    site_big_entry *e = &site_bigs[index].e[site_big_slot(va)];
    e->key = ~va;
    e->fn = fn;
    return fn;
}

recomp_func_t void_resolve_site(recomp_icache_t *site, uint32_t va)
{
    const uint32_t fills = site->fills, key = ~va;
    ++site_slow_calls;
    if (fills & SITE_EXT) {
        site_ext *x = &site_exts[fills & SITE_INDEX];
        for (uint32_t i = 0; i < SITE_EXT_SLOTS; ++i)
            if (x->key[i] == key) { ++x->hits; return x->fn[i]; }
        return site_ext_miss(site, x, va);
    }
    if (fills & SITE_BIG) {
        const uint32_t index = fills & SITE_INDEX;
        const site_big_entry *e = &site_bigs[index].e[site_big_slot(va)];
        if (e->key == key) { ++site_big_hits[index]; return e->fn; }
        return site_big_miss(site, index, va);
    }
    if (!fills) return site_first(site, va);
    return site_second(site, va);
}

/* Read once before guest code runs (main.c). */
void void_site_cache_init(void);
void void_site_cache_init(void)
{
    char path[1100];
    snprintf(path, sizeof path, "%s/site-cache", void_data_dir());
    FILE *file = fopen(path, "rb");
    const int value = file ? fgetc(file) : '1';
    if (file) fclose(file);
    site_cache_mode = value == '0' ? 0 : value == '2' ? 2 : 1;
    if (site_cache_mode) {
        void *exts = mmap(NULL, (size_t)SITE_EXT_MAX * sizeof(site_ext), PROT_READ | PROT_WRITE,
                          MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
        void *bigs = mmap(NULL, (size_t)SITE_BIG_MAX * sizeof(site_big), PROT_READ | PROT_WRITE,
                          MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
        void *owners = mmap(NULL, (size_t)SITE_EXT_MAX * sizeof *site_ext_owner, PROT_READ | PROT_WRITE,
                            MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
        if (exts == MAP_FAILED || bigs == MAP_FAILED || owners == MAP_FAILED) {
            if (exts != MAP_FAILED) munmap(exts, (size_t)SITE_EXT_MAX * sizeof(site_ext));
            if (bigs != MAP_FAILED) munmap(bigs, (size_t)SITE_BIG_MAX * sizeof(site_big));
            if (owners != MAP_FAILED) munmap(owners, (size_t)SITE_EXT_MAX * sizeof *site_ext_owner);
            site_cache_mode = 0;
        } else {
            site_exts = (site_ext *)exts;
            site_bigs = (site_big *)bigs;
            site_ext_owner = (recomp_icache_t **)owners;
        }
    }
    void_log("[void] call-site caches: %s", site_cache_mode == 0 ? "single entry (site-cache 0)" :
             site_cache_mode == 2 ? "polymorphic extensions, statistics (site-cache 2)" : "polymorphic extensions");
}

static void site_cache_stats(uint32_t frames)
{
    static uint64_t last_calls, last_ext_hits, last_ext_misses, last_big_hits, last_big_misses;
    if (site_cache_mode != 2 || !frames) return;
    uint64_t ext_hits = 0, ext_misses = 0, big_hits = 0, big_misses = 0;
    for (uint32_t i = 0; i < site_ext_used; ++i) { ext_hits += site_exts[i].hits; ext_misses += site_exts[i].misses; }
    for (uint32_t i = 0; i < site_big_used; ++i) { big_hits += site_big_hits[i]; big_misses += site_big_misses[i]; }
    void_log("[sites] per frame: %.0f slow calls, extensions %.0f hits %.0f misses, tables %.0f hits %.0f misses; "
             "%zu sites, %u extensions, %u tables",
             (double)(site_slow_calls - last_calls) / frames, (double)(ext_hits - last_ext_hits) / frames,
             (double)(ext_misses - last_ext_misses) / frames, (double)(big_hits - last_big_hits) / frames,
             (double)(big_misses - last_big_misses) / frames, icache_count, site_ext_used, site_big_used);
    last_calls = site_slow_calls; last_ext_hits = ext_hits; last_ext_misses = ext_misses;
    last_big_hits = big_hits; last_big_misses = big_misses;
    /* The extensions with the most misses so far, by the site's offset in the game's library (nm names
     * the site caches <function>._ic.N), and every table's owner. */
    Dl_info info;
    const uintptr_t base = dladdr((void *)site_cache_stats, &info) ? (uintptr_t)info.dli_fbase : 0;
    uint32_t best[8];
    int found = 0;
    for (uint32_t i = 0; i < site_ext_used; ++i) {
        const uint32_t misses = site_exts[i].misses;
        if (found == 8 && misses <= site_exts[best[7]].misses) continue;
        int k = found < 8 ? found++ : 7;
        while (k > 0 && site_exts[best[k - 1]].misses < misses) { best[k] = best[k - 1]; --k; }
        best[k] = i;
    }
    char line[1024];
    size_t used = (size_t)snprintf(line, sizeof line, "[sites] top extension misses (site:misses/hits):");
    for (int k = 0; k < found && used < sizeof line - 64; ++k)
        used += (size_t)snprintf(line + used, sizeof line - used, " +%#llx:%u/%llu",
                                 (unsigned long long)((uintptr_t)site_ext_owner[best[k]] - base),
                                 site_exts[best[k]].misses, (unsigned long long)site_exts[best[k]].hits);
    if (found) void_log("%s", line);
    for (uint32_t i = 0; i < site_big_used; ++i)
        void_log("[sites] table %u: site +%#llx, %llu hits, %llu misses", i,
                 (unsigned long long)((uintptr_t)site_big_owner[i] - base), (unsigned long long)site_big_hits[i],
                 (unsigned long long)site_big_misses[i]);
}

/* A registration at a guest image address would replace a lifted body of the game; a port that needs one
 * enables it; otherwise one is refused. The core's own tables, thunks and anything outside the
 * images go through. */
int void_game_hooks_enabled;
void void_dispatch_add(uint32_t va, void_fn fn)
{
    if (va && va < GUEST_THUNK_BASE && !void_game_hooks_enabled) {
        static int said;
        if (said++ < 64) void_log("[void] game hook at 0x%08X not installed (not this game's address)", va);
        return;
    }
    dispatch_put(va, fn);
}
static void dispatch_put(uint32_t va, void_fn fn)
{
    if (!va) void_fatal("dispatch: VA 0 cannot be registered");
    __atomic_store_n(&resolve_cache[resolve_slot(va)], 0, __ATOMIC_RELAXED);   /* a re-registered VA must not keep its old target */
    if (!dtab || (dtab->used + 1) * 2 > dtab->mask + 1) table_grow();
    dtable_t *d = dtab;
    for (uint32_t i = hash_va(va) & d->mask;; i = (i + 1) & d->mask) {
        if (d->s[i].va == va) {
            if (d->s[i].fn != fn) icache_flush();   /* call sites may hold the old target */
            __atomic_store_n(&d->s[i].fn, fn, __ATOMIC_RELEASE);
            __atomic_store_n(&resolve_cache[resolve_slot(va)], 0, __ATOMIC_RELAXED);
            return;
        }
        if (!d->s[i].va) { dtab_insert(d, va, fn); return; }
    }
}

void_fn void_dispatch_find(uint32_t va)
{
    dtable_t *d = __atomic_load_n(&dtab, __ATOMIC_ACQUIRE);
    if (!va || !d) return NULL;
    for (uint32_t i = hash_va(va) & d->mask;; i = (i + 1) & d->mask) {
        uint32_t key = __atomic_load_n(&d->s[i].va, __ATOMIC_ACQUIRE);
        if (key == va) return __atomic_load_n(&d->s[i].fn, __ATOMIC_ACQUIRE);
        if (!key) return NULL;
    }
}

void void_dispatch_image(uint32_t lo, uint32_t hi)
{
    if (image_count < 64) { image_lo[image_count] = lo; image_hi[image_count] = hi; ++image_count; }
}

static int in_image(uint32_t va)
{
    for (int i = 0; i < image_count; ++i) if (va >= image_lo[i] && va < image_hi[i]) return 1;
    return 0;
}

void void_dispatch_init(void)
{
    for (uint32_t i = 0; i < recomp_dispatch_count; ++i) {
        if (i && recomp_dispatch_table[i].address <= recomp_dispatch_table[i - 1].address)
            void_fatal("dispatch table not strictly sorted at %u", i);
        dispatch_put(recomp_dispatch_table[i].address, recomp_dispatch_table[i].func);
    }
    void_log("[void] dispatch: %u lifted entries", recomp_dispatch_count);
}

/* Synthetic VAs. Each thunk owns 16 bytes of a reserved, inaccessible range,
 * so a stray data access through one faults instead of reading garbage. */
#define MAX_THUNKS ((GUEST_THUNK_LIMIT - GUEST_THUNK_BASE) / 16u)
static const char **thunk_names;
static uint32_t thunk_count;

#ifdef RECOMP_THREADED
/* Thunk gates: lifted code runs without the machine lock, the host's shims need it. Thunk i is registered as
 * gate i, which takes the lock (unless this thread holds it already: a shim calling a shim, or the host calling
 * a thunk's address) around the shim. The gates are compile-time functions, one per thunk slot. */
int void_host_gate_enter(void);
void void_host_gate_leave(int taken);
/* The thunk slot whose shim is running on this thread: a trap through a gate
 * names its import even when the indirect-call trace has no entry. */
__thread uint32_t g_gate_thunk;
#include "thunk_gates.inc"
/* The busiest shims since the last report (all gates' calls, then the top 12 by name). */
void void_thunk_gate_report(void);
void void_thunk_gate_report(void)
{
    static uint32_t last[THUNK_GATES];
    uint32_t top[12] = {0}, top_n[12] = {0}, total = 0;
    for (uint32_t i = 0; i < THUNK_GATES; ++i) {
        uint32_t now = __atomic_load_n(&thunk_gate_calls[i], __ATOMIC_RELAXED), d = now - last[i];
        last[i] = now;
        total += d;
        for (int k = 0; k < 12; ++k) if (d > top_n[k]) {
            for (int j = 11; j > k; --j) { top[j] = top[j - 1]; top_n[j] = top_n[j - 1]; }
            top[k] = i; top_n[k] = d; break;
        }
    }
    char line[1400];
    int used = snprintf(line, sizeof line, "[gates] %u shim calls:", total);
    for (int k = 0; k < 12 && top_n[k]; ++k) {
        const char *name = thunk_names && thunk_names[top[k]] ? thunk_names[top[k]] : "?";
        used += snprintf(line + used, sizeof line - (size_t)used, " %s %u;", name, top_n[k]);
        if (used > (int)sizeof line - 80) break;
    }
    void_log("%s", line);
    /* The shims that held the host lock longest, and those whose callers waited longest for it (ms). */
    static uint64_t last_hold[THUNK_GATES], last_wait[THUNK_GATES];
    for (int pass = 0; pass < 2; ++pass) {
        uint64_t *now_v = pass ? thunk_gate_wait_ns : thunk_gate_hold_ns, *last_v = pass ? last_wait : last_hold;
        uint32_t best[10] = {0}; uint64_t best_ns[10] = {0}, sum = 0;
        for (uint32_t i = 0; i < THUNK_GATES; ++i) {
            uint64_t now = __atomic_load_n(&now_v[i], __ATOMIC_RELAXED), d = now - last_v[i];
            last_v[i] = now; sum += d;
            for (int k = 0; k < 10; ++k) if (d > best_ns[k]) {
                for (int j = 9; j > k; --j) { best[j] = best[j - 1]; best_ns[j] = best_ns[j - 1]; }
                best[k] = i; best_ns[k] = d; break;
            }
        }
        used = snprintf(line, sizeof line, "[gates] lock %s %.1f ms:", pass ? "wait" : "hold", sum / 1e6);
        for (int k = 0; k < 10 && best_ns[k]; ++k) {
            const char *name = thunk_names && thunk_names[best[k]] ? thunk_names[best[k]] : "?";
            used += snprintf(line + used, sizeof line - (size_t)used, " %s %.1f;", name, best_ns[k] / 1e6);
            if (used > (int)sizeof line - 80) break;
        }
        void_log("%s", line);
    }
}
#endif

uint32_t void_thunk(void_fn fn, const char *name)
{
    if (!thunk_names) thunk_names = (const char **)calloc(MAX_THUNKS, sizeof *thunk_names);
    if (thunk_count >= MAX_THUNKS) void_fatal("thunk space exhausted");
    uint32_t va = GUEST_THUNK_BASE + 16u * thunk_count;
#ifdef RECOMP_THREADED
    /* Shims that touch only their own thread's state or nothing shared (and are thread-safe themselves) skip the
     * gate: the game calls them hundreds of thousands of times a second. */
    static const char *const lock_free[] = {
        "Sleep", "SleepEx", "SwitchToThread", "EnterCriticalSection", "LeaveCriticalSection",
        "TryEnterCriticalSection", "InterlockedIncrement", "InterlockedDecrement", "InterlockedExchange",
        "InterlockedExchangeAdd", "InterlockedCompareExchange", "GetLastError", "SetLastError", "TlsGetValue",
        "TlsSetValue", "GetCurrentThreadId", "GetCurrentThread", "GetCurrentProcess", "GetCurrentProcessId",
        "QueryPerformanceCounter", "QueryPerformanceFrequency", "GetTickCount", "timeGetTime", "lstrlenA",
        "lstrlenW", "MultiByteToWideChar", "WideCharToMultiByte",
        /* Kernel objects: the handle table and the wait state have their own locks (threads.c). */
        "SetEvent", "ResetEvent", "ReleaseMutex", "ReleaseSemaphore", "WaitForSingleObject", "WaitForSingleObjectEx",
        "D3DXMatrixInverse",   /* arithmetic on guest memory only (d3dx_math.c) */
    };
    /* Direct3D (the DXVK bridge, d3d9_dxvk.c) has its own lock and takes the host lock only for host state.
     * COM AddRef (#1) and Release (#2) on host COM objects are atomic/lock-free (void_com_release takes the
     * host gate itself only on the final release).
     * Pure D3D9 device state setters only touch the device's own state mirror and dirty bits (single-threaded
     * by D3D9 contract) plus atomic COM refcounts; draws, locks, creates and present remain gated. */
    int gated = !(name && !strncmp(name, "DXVK::", 6));
    if (gated && name && !strncmp(name, "IDirect", 7)) {
        const char *hash = strchr(name, '#');
        if (hash && (hash[1] == '1' || hash[1] == '2') && hash[2] == '\0') gated = 0;
        else if (hash && !strncmp(name, "IDirect3DDevice9#", 17)) {
            int slot = atoi(hash + 1);
            switch (slot) {
            case 47: case 57: case 65: case 67: case 69: case 75:
            case 87: case 92: case 94: case 96: case 98: case 100:
            case 102: case 104: case 107: case 109: case 111: case 113:
                gated = 0;
                break;
            default:
                break;
            }
        }
    }
    for (size_t i = 0; gated && name && i < sizeof lock_free / sizeof lock_free[0]; ++i)
        if (!strcmp(name, lock_free[i])) gated = 0;
    if (gated) {
        if (thunk_count >= THUNK_GATES) void_fatal("thunk gates exhausted (%u)", THUNK_GATES);
        thunk_gate_fn[thunk_count] = fn;
        fn = thunk_gates[thunk_count];
    }
#endif
    thunk_names[thunk_count++] = name;
    dispatch_put(va, fn);
    return va;
}

const char *void_thunk_name(uint32_t va)
{
    if (va < GUEST_THUNK_BASE || va >= GUEST_THUNK_BASE + 16u * thunk_count || (va & 15u)) return NULL;
    return thunk_names[(va - GUEST_THUNK_BASE) / 16u];
}

/* x86 recomp_lookup*: the host code ported from Windows asks by kind. */
recomp_func_t recomp_lookup(uint32_t va)
{
    return in_image(va) ? (recomp_func_t)void_dispatch_find(va) : NULL;
}

recomp_func_t recomp_lookup_import(uint32_t va)
{
    return void_thunk_name(va) ? (recomp_func_t)void_dispatch_find(va) : NULL;
}

recomp_func_t recomp_lookup_manual(uint32_t va)
{
    (void)va;
    return NULL;
}

/* VOID_COUNT_THUNKS=1: count guest calls into each host thunk (Win32 and COM
 * methods all go through void_resolve) and log the busiest per frame. */
static int count_thunks = -1;
static uint32_t *thunk_calls;

void void_thunk_stats(uint32_t frames)
{
    site_cache_stats(frames);
    if (count_thunks <= 0 || !thunk_calls || !frames) return;
    for (int rank = 0; rank < 12; ++rank) {
        uint32_t best = 0, best_i = 0;
        for (uint32_t i = 0; i < thunk_count; ++i) if (thunk_calls[i] > best) { best = thunk_calls[i]; best_i = i; }
        if (!best) break;
        void_log("[thunks] %8.1f/frame %s", (double)best / frames, thunk_names[best_i]);
        thunk_calls[best_i] = 0;
    }
    memset(thunk_calls, 0, thunk_count * sizeof *thunk_calls);
}

/* VOID_TRACE_CALLS=va[,va...] (hex, up to 8): indirect calls to these guest
 * functions log the object (ECX), the calling function and the EAX returned,
 * whenever the result for that object changes. Only the machine holder runs
 * guest code, so the bookkeeping needs no lock. */
#define TRACE_MAX 8
#define TRACE_OBJECTS 32
static int trace_n = -1;
static uint32_t trace_va[TRACE_MAX];
static void_fn trace_real[TRACE_MAX];
static struct { uint32_t ecx, eax, calls; } trace_obj[TRACE_MAX][TRACE_OBJECTS];

static void trace_call(int k)
{
    uint32_t ecx = g_ecx, caller = g_cur_func;
    trace_real[k]();
    uint32_t eax = g_eax;
    int i = 0;
    while (i < TRACE_OBJECTS - 1 && trace_obj[k][i].ecx && trace_obj[k][i].ecx != ecx) ++i;
    if (trace_obj[k][i].ecx != ecx || trace_obj[k][i].eax != eax || !trace_obj[k][i].calls) {
        char peek[80] = "";
        if (eax >= 0x10000u && void_vm_readable(eax, 32)) {
            /* What the result points at: printable bytes, '.' for the rest (UTF-16 shows as "n.a.m.e."). */
            size_t n = (size_t)snprintf(peek, sizeof peek, " [");
            for (uint32_t b = 0; b < 32 && n < sizeof peek - 2; ++b) {
                uint8_t c = MEM8(eax + b);
                peek[n++] = (char)(c >= 32 && c < 127 ? c : '.');
            }
            peek[n++] = ']';
            peek[n] = 0;
        }
        void_log("[trace] %08X(ecx=%08X) from %08X -> %08X after %u calls%s", trace_va[k], ecx, caller, eax,
            trace_obj[k][i].calls, peek);
        trace_obj[k][i].ecx = ecx;
        trace_obj[k][i].eax = eax;
        trace_obj[k][i].calls = 0;
    }
    ++trace_obj[k][i].calls;
}

#define TRACE_TRAMPOLINE(k) static void trace_trampoline##k(void) { trace_call(k); }
TRACE_TRAMPOLINE(0) TRACE_TRAMPOLINE(1) TRACE_TRAMPOLINE(2) TRACE_TRAMPOLINE(3)
TRACE_TRAMPOLINE(4) TRACE_TRAMPOLINE(5) TRACE_TRAMPOLINE(6) TRACE_TRAMPOLINE(7)
static const void_fn trace_trampolines[TRACE_MAX] = {
    trace_trampoline0, trace_trampoline1, trace_trampoline2, trace_trampoline3,
    trace_trampoline4, trace_trampoline5, trace_trampoline6, trace_trampoline7,
};

static void_fn trace_wrap(uint32_t va, void_fn fn)
{
    if (trace_n < 0) {
        trace_n = 0;
        const char *env = getenv("VOID_TRACE_CALLS");
        for (char *end; env && *env && trace_n < TRACE_MAX; env = *end ? end + 1 : end) {
            uint32_t v = (uint32_t)strtoul(env, &end, 16);
            if (end == env) break;
            trace_va[trace_n++] = v;
        }
    }
    for (int k = 0; k < trace_n; ++k) {
        if (trace_va[k] != va) continue;
        trace_real[k] = fn;
        return trace_trampolines[k];
    }
    return fn;
}

static __attribute__((noinline)) recomp_func_t resolve_slow(uint32_t va)
{
    void_module_prepare_call(va);
    if (__builtin_expect(count_thunks != 0, 0)) {
        if (count_thunks < 0) {
            const char *env = getenv("VOID_COUNT_THUNKS");
            count_thunks = env && *env == '1';
            if (count_thunks) thunk_calls = (uint32_t *)calloc(MAX_THUNKS, sizeof *thunk_calls);
        }
        if (count_thunks && va >= GUEST_THUNK_BASE && va < GUEST_THUNK_BASE + 16u * thunk_count)
            ++thunk_calls[(va - GUEST_THUNK_BASE) >> 4];
    }
    uint32_t slot = resolve_slot(va);
    uint64_t entry = __atomic_load_n(&resolve_cache[slot], __ATOMIC_RELAXED);
    if (__builtin_expect((uint32_t)entry == va && va, 1)) return resolve_unpack(entry);
    void_fn fn = void_dispatch_find(va);
    if (__builtin_expect(fn != NULL, 1)) {
        if (__builtin_expect(trace_n != 0, 0)) fn = trace_wrap(va, fn);
        __atomic_store_n(&resolve_cache[slot], resolve_pack(va, fn), __ATOMIC_RELAXED);
        return (recomp_func_t)fn;
    }
    if (va == RECOMP_RETADDR) void_lift_trap(va, "return-address marker used as a call target");
    if (va < 0x10000u) void_lift_trap(va, "null or low guest control-flow target");
    if (in_image(va)) void_lift_trap(va, "unresolved guest control-flow target (not lifted)");
    void_lift_trap(va, "control-flow target outside every lifted image and thunk");
    return NULL;
}

/* Keep the common cache hit free of the diagnostic/miss path's saved registers. */
recomp_func_t void_resolve(uint32_t va)
{
    if (__builtin_expect(count_thunks == 0, 1)) {
        uint64_t entry = __atomic_load_n(&resolve_cache[resolve_slot(va)], __ATOMIC_RELAXED);
        if (__builtin_expect(va && (uint32_t)entry == va, 1)) return resolve_unpack(entry);
    }
    return resolve_slow(va);
}

/* ---------------------------------------------------------------- traps */
static atomic_int dumping;

void void_dump_state(const char *why)
{
    void_log("[void] ===== state dump: %s =====", why ? why : "");
    void_log("[void] cur=%08X EAX=%08X ECX=%08X EDX=%08X EBX=%08X ESP=%08X EBP=%08X ESI=%08X EDI=%08X FS=%08X",
        g_cur_func, g_eax, g_ecx, g_edx, g_ebx, g_esp, g_ebp, g_esi, g_edi, g_fs_base);
    /* A register or stack slot holding a synthetic import VA names the import a trap came through. */
    {
        static const char *const names[8] = { "EAX", "ECX", "EDX", "EBX", "ESP", "EBP", "ESI", "EDI" };
        uint32_t values[8] = { g_eax, g_ecx, g_edx, g_ebx, g_esp, g_ebp, g_esi, g_edi };
        for (int i = 0; i < 8; ++i) {
            const char *import = void_thunk_name(values[i]);
            if (import) void_log("[void] %s=%08X holds import %s", names[i], values[i], import);
        }
        if (void_vm_readable(g_esp, 128)) {
            for (uint32_t i = 0; i < 32; ++i) {
                uint32_t value = MEM32(g_esp + 4u * i);
                const char *import = void_thunk_name(value);
                if (import) void_log("[void] stack+%u=%08X holds import %s", 4u * i, value, import);
            }
        }
    }
    void_log("[void] x87 top=%d cw=%04X st0=%g st1=%g flags k=%u a=%08X b=%08X cf=%u",
        RECOMP_FP_TOP_GET(), g_fpu_cw, g_st[0], g_st[1], g_flag_k, g_flag_a, g_flag_b, g_flag_cf);
    if (void_vm_readable(g_esp, 64)) {
        void_log("[void] stack %08X: %08X %08X %08X %08X %08X %08X %08X %08X", g_esp,
            MEM32(g_esp), MEM32(g_esp + 4), MEM32(g_esp + 8), MEM32(g_esp + 12),
            MEM32(g_esp + 16), MEM32(g_esp + 20), MEM32(g_esp + 24), MEM32(g_esp + 28));
    }
    char line[1024];
    size_t used = 0;
    uint32_t end = g_enter_idx, count = end < 48 ? end : 48;
    used += (size_t)snprintf(line + used, sizeof line - used, "[void] last entries:");
    for (uint32_t i = end - count; i != end; ++i) {
        used += (size_t)snprintf(line + used, sizeof line - used, " %08X", g_enter_trace[i & (VOID_ENTER_RING - 1)]);
        if (used > sizeof line - 16) { void_log("%s", line); used = 0; line[0] = 0; }
    }
    if (used) void_log("%s", line);
    end = g_icall_trace_idx; count = end < 24 ? end : 24;
    used = 0;
    used += (size_t)snprintf(line + used, sizeof line - used, "[void] last icalls (from->to):");
    for (uint32_t i = end - count; i != end; ++i) {
        uint32_t k = i & (ICALL_TRACE_SIZE - 1);
        const char *name = void_thunk_name(g_icall_trace[k]);
        used += (size_t)snprintf(line + used, sizeof line - used, " %08X->%08X%s%s",
            g_icall_from[k], g_icall_trace[k], name ? ":" : "", name ? name : "");
        if (used > sizeof line - 80) { void_log("%s", line); used = 0; line[0] = 0; }
    }
    if (used) void_log("%s", line);
    void_log_flush();
}

static void log_code_address(const char *what, uintptr_t pc);

/* The lifted callers of a host trap: generated functions keep frame records. */
static void log_caller_backtrace(void)
{
#if defined(__aarch64__)
    uintptr_t fp = (uintptr_t)__builtin_frame_address(0), low = fp;
    for (int depth = 0; depth < 48 && fp >= low && fp - low < (96u << 20) && !(fp & 15); ++depth) {
        const uintptr_t *record = (const uintptr_t *)fp;
        uintptr_t next = record[0], ret = record[1];
        log_code_address("caller", ret);
        if (next <= fp) break;
        fp = next;
    }
#endif
}

_Noreturn void void_fatal(const char *fmt, ...)
{
    va_list ap;
    char message[1024];
    va_start(ap, fmt);
    vsnprintf(message, sizeof message, fmt, ap);
    va_end(ap);
    void_crash_record(message);
    void_log("[void] FATAL: %s", message);
    if (!atomic_exchange(&dumping, 1)) {
        log_caller_backtrace();
        void_dump_state(message);
    }
    void_log_flush();
    _exit(70);
}

void void_lift_trap(uint32_t address, const char *instruction)
{
    const char *name = void_thunk_name(address);
    void_fatal("guest trap at %08X%s%s: %s (caller %08X)", address, name ? " " : "", name ? name : "",
        instruction, g_cur_func);
}

/* Validation builds (build_android.py --protocol-check) report each call site
 * whose callee changed a register its summary keeps, and each x87-rewritten
 * body that left the global stack window at the wrong depth; once each. */
static int seen_once(uint32_t key)
{
    static uint32_t seen[4096];
    static unsigned count;
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    int fresh = 1;
    pthread_mutex_lock(&lock);
    for (unsigned i = 0; i < count; ++i)
        if (seen[i] == key) { fresh = 0; break; }
    if (fresh && count < sizeof seen / sizeof seen[0]) seen[count++] = key;
    pthread_mutex_unlock(&lock);
    return fresh;
}

void recomp_protocol_violation(uint32_t site, uint32_t target, uint32_t regs)
{
    if (seen_once(site ^ (regs << 24)))
        void_log("[protocol] site %08X target %08X regs %02X", site, target, regs);
}

void recomp_x87_violation(uint32_t va, int found, int expected)
{
    if (seen_once(va ^ 0x80000000u))
        void_log("[x87] %08X net %d expected %d", va, found, expected);
}

/* A host code address as module+offset (llvm-symbolizer resolves it against
 * the unstripped game library); production builds keep no guest call trace. */
static void log_code_address(const char *what, uintptr_t pc)
{
    Dl_info info;
    if (pc && dladdr((void *)pc, &info) && info.dli_fbase) {
        const char *slash = info.dli_fname ? strrchr(info.dli_fname, '/') : NULL;
        const char *module = slash ? slash + 1 : info.dli_fname ? info.dli_fname : "?";
        void_log("[void] %s %p = %s+0x%lx%s%s", what, (void *)pc, module,
                 (unsigned long)(pc - (uintptr_t)info.dli_fbase), info.dli_sname ? " " : "",
                 info.dli_sname ? info.dli_sname : "");
    } else {
        void_log("[void] %s %p", what, (void *)pc);
    }
}

static void log_host_backtrace(const void *context)
{
#if defined(__aarch64__)
    const ucontext_t *uc = (const ucontext_t *)context;
    if (!uc) return;
    uintptr_t sp = (uintptr_t)uc->uc_mcontext.sp, fp = (uintptr_t)uc->uc_mcontext.regs[29];
    log_code_address("pc", (uintptr_t)uc->uc_mcontext.pc);
    log_code_address("lr", (uintptr_t)uc->uc_mcontext.regs[30]);
    /* Frame records live on the faulting thread's stack, above its SP. */
    for (int depth = 0; depth < 48 && fp >= sp && fp - sp < (96u << 20) && !(fp & 15); ++depth) {
        const uintptr_t *record = (const uintptr_t *)fp;
        uintptr_t next = record[0], ret = record[1];
        log_code_address("frame", ret);
        if (next <= fp) break;
        fp = next;
    }
#else
    (void)context;
#endif
}

/* The stall watchdog (threads.c) has a thread that holds the machine log where it sleeps (SIGUSR2). */
static void on_stall_signal(int signo, siginfo_t *info, void *context) { (void)signo; (void)info; log_host_backtrace(context); }
void void_install_stall_signal(void)
{
    struct sigaction action;
    memset(&action, 0, sizeof action);
    action.sa_sigaction = on_stall_signal;
    action.sa_flags = SA_SIGINFO | SA_RESTART;
    sigaction(SIGUSR2, &action, NULL);
}

static struct sigaction fault_previous[NSIG];
static void on_signal(int signo, siginfo_t *info, void *context)
{
    uintptr_t pc = 0, lr = 0;
#if defined(__aarch64__)
    const ucontext_t *uc = context;
    if (uc) { pc = uc->uc_mcontext.pc; lr = uc->uc_mcontext.regs[30]; }
#endif
    void_crash_signal(signo, info->si_code, info->si_code > 0 ? (uintptr_t)info->si_addr : 0, pc, lr, g_cur_func, g_esp);
    /* Android's debuggerd receives the original fault context and writes its tombstone. */
    struct sigaction *previous = &fault_previous[signo];
    if (previous->sa_handler != SIG_DFL && previous->sa_handler != SIG_IGN) {
        if (previous->sa_flags & SA_SIGINFO) previous->sa_sigaction(signo, info, context);
        else previous->sa_handler(signo);
    }
    signal(signo, SIG_DFL);
    raise(signo);
}

void void_install_fault_handlers(void)
{
    static char alt[256 * 1024];
    stack_t ss = { .ss_sp = alt, .ss_size = sizeof alt, .ss_flags = 0 };
    sigaltstack(&ss, NULL);
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = on_signal;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigemptyset(&sa.sa_mask);
    int signals[] = { SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGABRT };
    for (size_t i = 0; i < sizeof signals / sizeof signals[0]; ++i)
        sigaction(signals[i], &sa, &fault_previous[signals[i]]);
}

/* ---------------------------------------------------------------- CPUID */
/* Captured on the Windows PC the x86 build was validated on (Ryzen 7 5700X),
 * so the guest picks the same MMX/SSE/SSE2 library paths it ran there. */
static const uint32_t cpuid_table[][5] = {
    {0x00000000u, 0x00000010u, 0x68747541u, 0x444D4163u, 0x69746E65u},
    {0x00000001u, 0x00A20F12u, 0x08100800u, 0x7EF8320Bu, 0x178BFBFFu},
    {0x00000007u, 0x00000000u, 0x219C97A9u, 0x0040068Cu, 0x00000010u},
    {0x80000000u, 0x80000023u, 0x68747541u, 0x444D4163u, 0x69746E65u},
    {0x80000001u, 0x00A20F12u, 0x20000000u, 0x75C237FFu, 0x2FC3FBFFu},
    {0x80000002u, 0x20444D41u, 0x657A7952u, 0x2037206Eu, 0x30303735u},
    {0x80000003u, 0x2D382058u, 0x65726F43u, 0x6F725020u, 0x73736563u},
    {0x80000004u, 0x2020726Fu, 0x20202020u, 0x20202020u, 0x00202020u},
    {0x80000005u, 0xFF40FF40u, 0xFF40FF40u, 0x20080140u, 0x20080140u},
    {0x80000006u, 0x48002200u, 0x68004200u, 0x02006140u, 0x01009140u},
};

extern uint32_t void_guest_cpu_count(void);
extern uint32_t void_guest_cpu_id(void);
void void_cpuid(uint32_t leaf, uint32_t subleaf)
{
    (void)subleaf;
    if (leaf == 0x80000008u) {
        uint32_t count = void_guest_cpu_count();
        g_eax = 0x00002020u; /* Virtual 32-bit physical/linear address widths. */
        g_ebx = g_edx = 0;
        /* Legacy UE3 reads the entire ECX + 1 as its core count. A zero
         * APIC-width field also selects Valve's exact NC + 1 fallback. */
        g_ecx = count - 1;
        return;
    }
    for (size_t i = 0; i < sizeof cpuid_table / sizeof cpuid_table[0]; ++i) {
        if (cpuid_table[i][0] == leaf) {
            g_eax = cpuid_table[i][1]; g_ebx = cpuid_table[i][2];
            g_ecx = cpuid_table[i][3]; g_edx = cpuid_table[i][4];
            if (leaf == 1) {
                uint32_t count = void_guest_cpu_count();
                g_ebx = (g_ebx & 0x0000FFFFu) | (count << 16) | (void_guest_cpu_id() << 24);
                if (count == 1) g_edx &= ~(1u << 28);
            }
            return;
        }
    }
    g_eax = g_ebx = g_ecx = g_edx = 0;
}

uint64_t void_cmpxchg8b(uint32_t address, uint64_t expected, uint64_t replacement, uint32_t instruction)
{
    /* The caller owns the FIFO machine lock: no other guest load/store can run
     * during this instruction. Byte accesses also support unaligned and split
     * cache-line/page operands without ARM64's unaligned atomic fault. */
    if (!void_vm_readable(address, 8) || !void_vm_writable(address, 8))
        void_lift_trap(instruction, "CMPXCHG8B requires a readable/writable 8-byte operand");
    uint64_t *word = (uint64_t *)GPTR(address);
    if (((uintptr_t)word & 7u) == 0) {
        /* One 64-bit compare-and-swap: lock-free lists (UE3's, PhysX's) pop with cmpxchg8b while other guest
         * threads run at the same time (RECOMP_THREADED). */
        __atomic_compare_exchange_n(word, &expected, replacement, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
        return expected;
    }
    recomp_unaligned_enter();
    volatile uint8_t *bytes = (volatile uint8_t *)word;
    uint64_t old = 0;
    for (unsigned i = 0; i < 8; ++i) old |= (uint64_t)bytes[i] << (8 * i);
    uint64_t value = old == expected ? replacement : old;
    /* x86 performs a write cycle on failure too; validate all bytes before any write. */
    for (unsigned i = 0; i < 8; ++i) bytes[i] = (uint8_t)(value >> (8 * i));
    recomp_unaligned_leave();
    return old;
}

void void_fpu_clear_exceptions(uint32_t address)
{
    /* FNCLEX clears IE..ES/SF and B; the existing condition/TOP encoding survives. */
    if (void_fpu_cmp >= 0x10000 && void_fpu_cmp <= 0x1FFFF)
        void_fpu_cmp &= ~0x80FF;
    else if (void_fpu_cmp < -1 || void_fpu_cmp > 2)
        void_lift_trap(address, "invalid x87 status encoding at FNCLEX");
    /* shortcut: arithmetic does not accumulate x87 sticky exceptions; extend producers and FNSTSW before claiming full exception status. */
}

/* ----------------------------------------------------------- FPREM/FPREM1 */
/* The x86 host executed the real instruction on the two doubles; here the
 * same double-model operation is computed exactly: the IEEE remainder of two
 * doubles is exact, and so is the partial-remainder step for exponent gaps
 * below 64, which is every case the Windows host accepted. */
void void_fpu_remainder(uint32_t address, int nearest)
{
    if (RECOMP_FP_TOP_GET() < 2 || RECOMP_FP_TOP_GET() > 8 || (nearest != 0 && nearest != 1))
        void_lift_trap(address, "unsupported FPREM stack/control word");
    double x = g_st[0], y = g_st[1];
    uint16_t status = 0;
    if (isnan(x) || isnan(y) || isinf(x) || y == 0.0) {
        /* Masked invalid operation: the x87 "real indefinite" QNaN. */
        uint64_t indefinite = 0xFFF8000000000000ull;
        memcpy(&g_st[0], &indefinite, sizeof indefinite);
        g_st_i64[0] = 0;
        void_fpu_cmp = (int)0x10000u;
        return;
    }
    if (isinf(y) || x == 0.0) {
        g_st_i64[0] = 0;          /* x unchanged, quotient 0 */
        void_fpu_cmp = (int)0x10000u;
        return;
    }
    int ex, ey;
    frexp(x, &ex); frexp(y, &ey);
    if (ex - ey < 64) {
        /* fmod and remainder are exact in IEEE arithmetic. The quotient's
         * low three bits (C0 C3 C1 = Q2 Q1 Q0) come from the exact truncated
         * remainder modulo 8|y|: r8 - rt = q8 * y with q8 in 0..7, so the
         * rounded division is within an ulp of a small integer. */
        double rt = fmod(x, y);
        double r8 = fmod(x, 8.0 * y);
        if (isinf(8.0 * y)) r8 = x;   /* |y| near DBL_MAX: |q| < 8 already */
        uint32_t q = (uint32_t)nearbyint(fabs((r8 - rt) / y)) & 7u;
        double r = rt;
        if (nearest) {
            double rn = remainder(x, y);
            if (rn != rt) q = (q + 1u) & 7u;  /* quotient rounded away from zero */
            r = rn;
        }
        if (q & 1u) status |= 0x0200u;   /* C1 = Q0 */
        if (q & 2u) status |= 0x4000u;   /* C3 = Q1 */
        if (q & 4u) status |= 0x0100u;   /* C0 = Q2 */
        g_st[0] = r;
    } else {
        /* Partial reduction (C2 = 1): reduce by y * 2^(D - N), N in 32..63,
         * exactly; callers loop until C2 clears, and the remainder they reach
         * is the same exact fmod/remainder whichever N the hardware used. */
        int n = 32 + ((ex - ey) & 31);
        g_st[0] = fmod(x, ldexp(y, ex - ey - n));
        status |= 0x0400u;
    }
    g_st_i64[0] = 0;
    void_fpu_cmp = (int)(0x10000u | status);
}
