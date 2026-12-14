/* Candidate only: observation of the verified UE3 producer-work interval.
 * No guest state, native CPU policy, thread affinity or pacing is changed. */
#include <stdint.h>
#include <stddef.h>
#include <errno.h>
#include <time.h>
#include <string.h>
#ifdef VOID_ADPF_TEST
#include "test_platform.h"
#else
#include <stdatomic.h>
#include <dlfcn.h>
#include <pthread.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

extern void void_log(const char *, ...);
typedef struct APerformanceHintManager APerformanceHintManager;
typedef struct APerformanceHintSession APerformanceHintSession;
typedef struct AWorkDuration AWorkDuration;
/* Exact API33/API35 C signatures from NDK27 performance_hint.h; dynamic lookup keeps
 * the existing API30 minimum. API35 AWorkDuration enables GPU DVFS hints on Android 15+. */
static struct {
    APerformanceHintManager *(*manager)(void);
    APerformanceHintSession *(*create)(APerformanceHintManager *, const int32_t *, size_t, int64_t);
    int (*report)(APerformanceHintSession *, int64_t);
    void (*close)(APerformanceHintSession *);
    int (*set_threads)(APerformanceHintSession *, const int32_t *, size_t);
    int (*report2)(APerformanceHintSession *, AWorkDuration *);
    AWorkDuration *(*dur_create)(void);
    void (*dur_release)(AWorkDuration *);
    void (*dur_set_start)(AWorkDuration *, int64_t);
    void (*dur_set_total)(AWorkDuration *, int64_t);
    void (*dur_set_cpu)(AWorkDuration *, int64_t);
    void (*dur_set_gpu)(AWorkDuration *, int64_t);
    APerformanceHintManager *instance;
    int ready, has_v2;
} adpf_api;
static int32_t adpf_workers[16];
static _Atomic unsigned adpf_worker_count;
void void_adpf_register_worker(void)
{
#ifndef VOID_ADPF_TEST
    int32_t tid = (int32_t)syscall(SYS_gettid);
    if (tid <= 0) return;
    unsigned n = atomic_load_explicit(&adpf_worker_count, memory_order_relaxed);
    for (unsigned i = 0; i < n && i < 16; ++i) if (adpf_workers[i] == tid) return;
    unsigned idx = atomic_fetch_add_explicit(&adpf_worker_count, 1, memory_order_acq_rel);
    if (idx < 16) adpf_workers[idx] = tid;
#endif
}
static pthread_once_t adpf_once = PTHREAD_ONCE_INIT;
static pthread_key_t adpf_key;
/* Low bit blocks work; upper bits cancel intervals across every lifecycle event.
 * Start blocked until Android publishes the first ready lifecycle snapshot. */
static _Atomic uint64_t adpf_epoch = 1;
static int64_t adpf_target_ns = INT64_C(16666666);

/* Set before starting the game thread and creating its hint session. */
void void_adpf_set_target(int fps)
{
    if (fps >= 1 && fps <= 1000) adpf_target_ns = INT64_C(1000000000) / fps;
}
typedef struct {
    APerformanceHintSession *session;
    AWorkDuration *work_dur;
    int32_t tid;
    unsigned synced_workers;
    int failed, armed;
    uint64_t epoch;
    int64_t start, last_present, last_cpu;
} adpf_thread;
static _Thread_local adpf_thread adpf_tls;

static void adpf_destroy(void *opaque)
{
    adpf_thread *thread = opaque;
    if (thread->work_dur && adpf_api.dur_release) adpf_api.dur_release(thread->work_dur);
    if (thread->session) adpf_api.close(thread->session);
    memset(thread, 0, sizeof *thread);
}

static void adpf_load(void)
{
    /* Keep the system DSO loaded while TLS destructors may still use its API. */
    void *library = dlopen("libandroid.so", RTLD_NOW | RTLD_LOCAL);
    if (!library) { void_log("[adpf] unavailable: libandroid.so"); return; }
    *(void **)&adpf_api.manager = dlsym(library, "APerformanceHint_getManager");
    *(void **)&adpf_api.create = dlsym(library, "APerformanceHint_createSession");
    *(void **)&adpf_api.report = dlsym(library, "APerformanceHint_reportActualWorkDuration");
    *(void **)&adpf_api.close = dlsym(library, "APerformanceHint_closeSession");
    *(void **)&adpf_api.set_threads = dlsym(library, "APerformanceHint_setThreads");
    *(void **)&adpf_api.report2 = dlsym(library, "APerformanceHint_reportActualWorkDuration2");
    *(void **)&adpf_api.dur_create = dlsym(library, "AWorkDuration_create");
    *(void **)&adpf_api.dur_release = dlsym(library, "AWorkDuration_release");
    *(void **)&adpf_api.dur_set_start = dlsym(library, "AWorkDuration_setWorkPeriodStartTimestampNanos");
    *(void **)&adpf_api.dur_set_total = dlsym(library, "AWorkDuration_setActualTotalDurationNanos");
    *(void **)&adpf_api.dur_set_cpu = dlsym(library, "AWorkDuration_setActualCpuDurationNanos");
    *(void **)&adpf_api.dur_set_gpu = dlsym(library, "AWorkDuration_setActualGpuDurationNanos");
    if (!adpf_api.manager || !adpf_api.create || !adpf_api.report || !adpf_api.close) {
        void_log("[adpf] unavailable: native API33 entrypoints"); return;
    }
    adpf_api.has_v2 = adpf_api.report2 && adpf_api.dur_create && adpf_api.dur_release &&
        adpf_api.dur_set_start && adpf_api.dur_set_total && adpf_api.dur_set_cpu && adpf_api.dur_set_gpu;
    adpf_api.instance = adpf_api.manager();
    if (!adpf_api.instance) { void_log("[adpf] unavailable: manager"); return; }
    int error = pthread_key_create(&adpf_key, adpf_destroy);
    if (error) { void_log("[adpf] TLS key failed %d", error); return; }
    adpf_api.ready = 1;
}

static int64_t adpf_now(void)
{
    struct timespec time;
    if (clock_gettime(CLOCK_MONOTONIC, &time) || time.tv_sec < 0 || time.tv_nsec < 0 ||
        time.tv_nsec >= 1000000000 || time.tv_sec > (INT64_MAX - time.tv_nsec) / INT64_C(1000000000)) return 0;
    return (int64_t)time.tv_sec * INT64_C(1000000000) + time.tv_nsec;
}

/* UI thread: a pure atomic cancellation, never an API close/report. `blocked`
 * is the combined (paused || Surface missing) snapshot from android_main. */
void void_adpf_cancel(int blocked)
{
    uint64_t before = atomic_load_explicit(&adpf_epoch, memory_order_acquire), after;
    do {
        after = ((before & ~UINT64_C(1)) + 2u) | (blocked ? 1u : 0u);
    } while (!atomic_compare_exchange_weak_explicit(&adpf_epoch, &before, after,
                                                   memory_order_acq_rel, memory_order_acquire));
}

/* Exact begin: original 00407E9D, after the tick limiter returned, including
 * its no-wait path. Never substitute Present-return or generic Sleep-return. */
void void_adpf_work_begin(void)
{
    int saved_errno = errno;
    adpf_thread *thread = &adpf_tls;
    thread->armed = 0;
    uint64_t epoch = atomic_load_explicit(&adpf_epoch, memory_order_acquire);
    if ((epoch & 1u) || thread->failed) goto done;
    pthread_once(&adpf_once, adpf_load);
    if (!adpf_api.ready) goto done;
    if (!thread->session) {
        thread->tid = (int32_t)syscall(SYS_gettid);
        if (thread->tid <= 0) { thread->failed = 1; goto done; }
        thread->session = adpf_api.create(adpf_api.instance, &thread->tid, 1, adpf_target_ns);
        if (!thread->session) {
            thread->failed = 1;
            void_log("[adpf] session unavailable for tid %d", thread->tid);
            goto done;
        }
        int error = pthread_setspecific(adpf_key, thread);
        if (error) {
            adpf_api.close(thread->session); thread->session = NULL; thread->failed = 1;
            void_log("[adpf] TLS registration failed %d", error); goto done;
        }
        void_log("[adpf] session tid %d target %lld ns", thread->tid, (long long)adpf_target_ns);
        /* The one-time lookup/session setup is not a steady workload sample. */
        goto done;
    }
    thread->start = adpf_now();
    if (thread->start > 0 && atomic_load_explicit(&adpf_epoch, memory_order_acquire) == epoch) {
        thread->epoch = epoch; thread->armed = 1;
    }
done:
    errno = saved_errno;
}

/* End of producer work: incoming guest Present, BEFORE the opaque native
 * Present/host limiter. This does not claim GPU or native-submission duration. */
void void_adpf_work_end(void)
{
    int saved_errno = errno;
    adpf_thread *thread = &adpf_tls;
    if (!thread->armed) goto done;
    thread->armed = 0; /* Multiple viewport Presents do not duplicate a sample. */
    int64_t end = adpf_now();
    uint64_t epoch = atomic_load_explicit(&adpf_epoch, memory_order_acquire);
    if (epoch != thread->epoch || (epoch & 1u) || end <= thread->start) goto done;
    int error = adpf_api.report(thread->session, end - thread->start);
    if (error) {
        /* Owner-only close; UI cancellation never races this API operation.
         * Disable after communication/argument failure rather than churn per frame. */
        adpf_api.close(thread->session); thread->session = NULL; thread->failed = 1;
        pthread_setspecific(adpf_key, NULL);
        void_log("[adpf] report failed tid %d status %d", thread->tid, error);
    }
done:
    errno = saved_errno;
}

static int64_t adpf_thread_cpu(void)
{
    struct timespec time;
    if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &time) || time.tv_sec < 0 || time.tv_nsec < 0) return 0;
    return (int64_t)time.tv_sec * INT64_C(1000000000) + time.tv_nsec;
}

/* Frame-to-frame ADPF report for DXVK Present when void_adpf_work_begin() is not
 * wired into the game loop. Uses API 35 AWorkDuration (CPU + GPU) when available
 * and includes DXVK worker threads so PowerHAL can boost CPU and GPU clocks. */
void void_adpf_dxvk_present(void)
{
#ifndef VOID_ADPF_TEST
    int saved_errno = errno;
    adpf_thread *thread = &adpf_tls;
    if (thread->armed) { void_adpf_work_end(); goto done; }
    uint64_t epoch = atomic_load_explicit(&adpf_epoch, memory_order_acquire);
    if ((epoch & 1u) || thread->failed) { thread->last_present = 0; goto done; }
    pthread_once(&adpf_once, adpf_load);
    if (!adpf_api.ready) goto done;
    int64_t now = adpf_now(), cpu = adpf_thread_cpu();
    if (!thread->session) {
        thread->tid = (int32_t)syscall(SYS_gettid);
        if (thread->tid <= 0) { thread->failed = 1; goto done; }
        int32_t tids[17];
        size_t count = 0;
        tids[count++] = thread->tid;
        unsigned wn = atomic_load_explicit(&adpf_worker_count, memory_order_acquire);
        if (wn > 16) wn = 16;
        for (unsigned i = 0; i < wn; ++i) if (adpf_workers[i] > 0 && adpf_workers[i] != thread->tid) tids[count++] = adpf_workers[i];
        thread->session = adpf_api.create(adpf_api.instance, tids, count, adpf_target_ns);
        if (!thread->session) {
            thread->failed = 1;
            void_log("[adpf] dxvk session unavailable for tid %d", thread->tid);
            goto done;
        }
        thread->synced_workers = wn;
        if (adpf_api.has_v2) thread->work_dur = adpf_api.dur_create();
        int error = pthread_setspecific(adpf_key, thread);
        if (error) {
            adpf_destroy(thread); thread->failed = 1;
            void_log("[adpf] TLS registration failed %d", error); goto done;
        }
        void_log("[adpf] dxvk session tid %d (%zu threads, v2=%d) target %lld ns",
                 thread->tid, count, adpf_api.has_v2, (long long)adpf_target_ns);
        thread->last_present = now; thread->last_cpu = cpu; thread->epoch = epoch;
        goto done;
    }
    if (adpf_api.set_threads) {
        unsigned wn = atomic_load_explicit(&adpf_worker_count, memory_order_acquire);
        if (wn > 16) wn = 16;
        if (wn > thread->synced_workers) {
            int32_t tids[17];
            size_t count = 0;
            tids[count++] = thread->tid;
            for (unsigned i = 0; i < wn; ++i) if (adpf_workers[i] > 0 && adpf_workers[i] != thread->tid) tids[count++] = adpf_workers[i];
            if (adpf_api.set_threads(thread->session, tids, count) == 0) thread->synced_workers = wn;
        }
    }
    if (thread->last_present > 0 && thread->epoch == epoch && now > thread->last_present) {
        int64_t total = now - thread->last_present;
        int64_t cpu_dur = (cpu > thread->last_cpu) ? (cpu - thread->last_cpu) : total / 2;
        if (cpu_dur < 100000) cpu_dur = 100000;
        if (total >= 1000000 && total <= INT64_C(500000000)) {
            int error;
            if (thread->work_dur && adpf_api.has_v2) {
                int64_t gpu_dur = total > cpu_dur ? (total - cpu_dur) : total;
                if (gpu_dur < 1000000) gpu_dur = 1000000;
                adpf_api.dur_set_start(thread->work_dur, thread->last_present);
                adpf_api.dur_set_total(thread->work_dur, total);
                adpf_api.dur_set_cpu(thread->work_dur, cpu_dur);
                adpf_api.dur_set_gpu(thread->work_dur, gpu_dur);
                error = adpf_api.report2(thread->session, thread->work_dur);
            } else {
                error = adpf_api.report(thread->session, total);
            }
            if (error) {
                adpf_destroy(thread); thread->failed = 1;
                pthread_setspecific(adpf_key, NULL);
                void_log("[adpf] dxvk report failed status %d", error);
                goto done;
            }
        }
    }
    thread->last_present = now; thread->last_cpu = cpu; thread->epoch = epoch;
done:
    errno = saved_errno;
#endif
}

/* Owner-only normal shutdown; pthread TLS destruction is the fallback. */
void void_adpf_thread_close(void)
{
    int saved_errno = errno;
    if (adpf_tls.session) {
        pthread_setspecific(adpf_key, NULL);
        adpf_destroy(&adpf_tls);
    }
    errno = saved_errno;
}
