/* Production waits (threads.c): a wait on several objects is counted in each object's bucket while it sleeps, so
 * a signal wakes wait_cond only when such a wait holds an object of the signalled one's bucket, and every waker it
 * needs still reaches it: SetEvent, ReleaseSemaphore, ReleaseMutex, a wait for all, a timeout, a message wait's
 * broadcast. Single-object waits never touch wait_cond.
 * Build: android-port-build's tools/build_host_test.py tests/test_wait_buckets.c --objects build/<task>/obj
 * --define RECOMP_THREADED --define RECOMP_PLAIN_STACK (the flags of the production objects it links with). */
#define _GNU_SOURCE   /* as threads.c, which this includes after pthread.h */
#include <pthread.h>
static pthread_cond_t *counted_cond;
static unsigned counted_broadcasts;
static int count_broadcast(pthread_cond_t *cond)
{
    if (cond == counted_cond) __atomic_add_fetch(&counted_broadcasts, 1, __ATOMIC_RELAXED);
    return pthread_cond_broadcast(cond);
}
#define pthread_cond_broadcast count_broadcast
#include "../host/threads.c"
#undef pthread_cond_broadcast
#include <assert.h>

void void_process_exit(uint32_t code, int detach) { (void)detach; _exit((int)code); }

static uint32_t api(const char *name, unsigned count, const uint32_t *args)
{
    const void_shim *shim = void_shim_find("kernel32.dll", name, 0); assert(shim);
    uint32_t before = g_esp, result = void_call_guest(void_thunk(shim->fn, name), count, args, 1);
    assert(g_esp == before); return result;
}
static unsigned bucket_of(uint32_t handle) { return object_bucket(void_handle_get(handle, VOID_OBJ_NONE)); }
static int wide(unsigned bucket)
{
    pthread_mutex_lock(&wait_lock);
    int n = bucket_wide_waiters[bucket];
    pthread_mutex_unlock(&wait_lock);
    return n;
}
static int narrow(unsigned bucket)
{
    pthread_mutex_lock(&wait_lock);
    int n = bucket_waiters[bucket];
    pthread_mutex_unlock(&wait_lock);
    return n;
}
static unsigned broadcasts(void) { return __atomic_load_n(&counted_broadcasts, __ATOMIC_RELAXED); }

/* A waiter on a host thread of its own: it takes no machine lock, the test thread keeps it. */
typedef struct { int count, all; uint32_t handles[4], timeout, result; pthread_t thread; int (*extra)(void *); } waiter_t;
static void *waiter_main(void *arg)
{
    waiter_t *w = (waiter_t *)arg;
    w->result = w->extra ? void_wait_extra_cond(w->count, w->handles, w->timeout, w->extra, NULL)
                         : void_wait(w->count, w->handles, w->all, w->timeout);
    return NULL;
}
static void start(waiter_t *w) { w->result = 0xDEAD; assert(!pthread_create(&w->thread, NULL, waiter_main, w)); }
static void finish(waiter_t *w) { assert(!pthread_join(w->thread, NULL)); }
/* Until the waiter sleeps counted in the bucket (a wait counts only while asleep). */
static void until_wide(unsigned bucket, int n)
{
    for (int i = 0; wide(bucket) != n; ++i) { assert(i < 5000); usleep(1000); }
    usleep(2000);
}
static void until_narrow(unsigned bucket, int n)
{
    for (int i = 0; narrow(bucket) != n; ++i) { assert(i < 5000); usleep(1000); }
    usleep(2000);
}
static int message_ready;
static int message_check(void *unused) { (void)unused; return __atomic_load_n(&message_ready, __ATOMIC_ACQUIRE); }

/* Objects of distinct buckets: create until one lands in a bucket not yet taken. */
static uint32_t make_event(const unsigned *taken, int n)
{
    for (int tries = 0; tries < 256; ++tries) {
        uint32_t create[4] = {0, 0, 0, 0};
        uint32_t h = api("CreateEventA", 4, create); assert(h);
        int clash = 0;
        for (int i = 0; i < n; ++i) clash |= bucket_of(h) == taken[i];
        if (!clash) return h;
    }
    assert(!"no free bucket");
    return 0;
}

int main(void)
{
    alarm(30); assert(void_guest_reserve()); void_threads_init(); void_dispatch_init(); void_machine_enter();
    pthread_once(&wait_bucket_once, wait_bucket_init);
    counted_cond = &wait_cond;
    unsigned b[8];
    uint32_t a = make_event(b, 0); b[0] = bucket_of(a);
    uint32_t c = make_event(b, 1); b[1] = bucket_of(c);
    uint32_t other = make_event(b, 2); b[2] = bucket_of(other);
    for (unsigned i = 0; i < WAIT_BUCKETS; ++i) assert(!wide(i));

    /* Any of two events: both buckets count the wait, an unrelated SetEvent does not wake wait_cond. */
    waiter_t w = { 2, 0, { a, c }, INFINITE_ };
    start(&w);
    until_wide(b[0], 1); assert(wide(b[1]) == 1 && !wide(b[2]));
    unsigned before = broadcasts();
    assert(void_event_op(other, 1));
    assert(broadcasts() == before);
    assert(void_event_op(c, 1));
    finish(&w);
    assert(w.result == WAIT_OBJECT_0_ + 1 && broadcasts() == before + 1);
    assert(!wide(b[0]) && !wide(b[1]));
    assert(void_event_op(other, 0));

    /* A wait for all is woken by each object and sleeps again, counted again, until all are set. */
    waiter_t all = { 2, 1, { a, c }, INFINITE_ };
    start(&all);
    until_wide(b[1], 1);
    assert(void_event_op(a, 1));
    until_wide(b[0], 1);
    assert(all.result == 0xDEAD);
    assert(void_event_op(c, 1));
    finish(&all);
    assert(all.result == WAIT_OBJECT_0_ && !wide(b[0]) && !wide(b[1]));

    /* ReleaseSemaphore and ReleaseMutex reach a wide waiter through their object's bucket. */
    uint32_t sem_args[4] = {0, 0, 1, 0}, mutex_args[3] = {0, 1, 0};
    uint32_t sem = api("CreateSemaphoreA", 4, sem_args), mutex = api("CreateMutexA", 3, mutex_args);
    assert(sem && mutex);
    waiter_t s = { 2, 0, { a, sem }, INFINITE_ };
    start(&s);
    until_wide(bucket_of(sem), 1);
    uint32_t release[3] = {sem, 1, 0};
    assert(api("ReleaseSemaphore", 3, release));
    finish(&s);
    assert(s.result == WAIT_OBJECT_0_ + 1 && !wide(bucket_of(sem)));
    waiter_t m = { 2, 0, { a, mutex }, INFINITE_ };
    start(&m);
    until_wide(bucket_of(mutex), 1);
    assert(api("ReleaseMutex", 1, &mutex));
    finish(&m);
    assert(m.result == WAIT_OBJECT_0_ + 1 && !wide(bucket_of(mutex)));

    /* A timeout leaves no count behind. */
    waiter_t t = { 2, 0, { a, c }, 30 };
    start(&t); finish(&t);
    assert(t.result == WAIT_TIMEOUT_ && !wide(b[0]) && !wide(b[1]));

    /* A message wait (an extra condition) is woken by the broadcast of a post, not by its objects. */
    waiter_t msg = { 1, 0, { a }, INFINITE_, 0, 0, message_check };
    start(&msg);
    until_wide(b[0], 1);
    __atomic_store_n(&message_ready, 1, __ATOMIC_RELEASE);
    void_wait_broadcast();
    finish(&msg);
    assert(msg.result == WAIT_OBJECT_0_ + 1 && !wide(b[0]));

    /* A single-object wait sleeps on its bucket: its SetEvent does not wake wait_cond. */
    waiter_t one = { 1, 0, { c }, INFINITE_ };
    start(&one);
    until_narrow(b[1], 1);
    assert(!wide(b[1]));
    before = broadcasts();
    assert(void_event_op(c, 1));
    finish(&one);
    assert(one.result == WAIT_OBJECT_0_ && broadcasts() == before && !narrow(b[1]));

    printf("wait buckets: ok\n");
    return 0;
}
