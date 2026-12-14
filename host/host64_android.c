/* Android entry of the 64-bit host: the JNI contract of the game's GameActivity (surface, configuration, start,
 * status, pause, frame times) over the shared start-up (host64_boot.c), with Direct3D 9 served by the native DXVK
 * bridge (android-port-native-libs: dxvk/bridge64.cpp). One translation unit, like the desktop harness: the lifted
 * modules are compiled apart (-Drecomp_dispatch_table=<id>_dispatch_table and so on, see host64_boot.c).
 *
 * Where the files are: the game under PORT_PART_GAME (default PORT_GAME_STORAGE "/game"), whose own executable and DLLs
 * the loader reads and moves to their private bases (host64_boot.c); for development, PORT_PART_IMAGES may name a
 * folder of images already rebased instead; userdata from nativeStart. Input
 * reaches the guest through void_input64_key (nativeKey, Windows virtual-key codes) and void_input64_gamepad
 * (nativeGamepad, the state XInputGetState reports) and the pointer through void_input64_pointer (nativePointer, a
 * touch as the left mouse button, in fractions of the surface). */
#define RECOMP_TLS _Thread_local
#include <android/log.h>
#include <android/native_window.h>
#include <android/native_window_jni.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <jni.h>
#include <limits.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include "port_game.h"
#include "host64.h"

static FILE *g_log_file;
static void host64_log(const char *format, ...) {
    char line[1024];
    va_list args;
    va_start(args, format);
    vsnprintf(line, sizeof line, format, args);
    va_end(args);
    __android_log_write(ANDROID_LOG_INFO, PORT_LOG_TAG, line);
    if (g_log_file) { fputs(line, g_log_file); fflush(g_log_file); }
}
#define HOST64_LOG(...) host64_log(__VA_ARGS__)
/* One line for the log, without its newline (the Direct3D 9 on OpenGL ES files log this way). */
void void_host64_log_line(const char *line) { host64_log("%s\n", line); }
#define HOST64_BEFORE_EXIT() usleep(300000)       /* the stderr forwarder is a thread */

/* userdata/PORT_CRASH_FILE: why the game stopped, in one line, for a crash monitor in another process (the game's
 * Java side reads it after the process is gone). Emptied at each start; "Clean exit" after ExitProcess(0). Plain
 * open/write, so a signal handler can use it. */
static char g_crash_path[1200];
static void host64_record_stop(const char *text) {
    if (!g_crash_path[0]) return;
    int fd = open(g_crash_path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) return;
    ssize_t written = write(fd, text, strlen(text));
    if (written >= 0) written = write(fd, "\n", 1);
    (void)written;
    close(fd);
}
#define HOST64_RECORD_STOP(text) host64_record_stop(text)

#include "host64_mem.c"
#include "host64_pe.c"
#include "host64_dispatch.c"
#include "host64_teb.c"
#include "host64_heap.c"
#include "host64_sched.c"
#include "host64_kernel32.c"
#include "host64_modules.c"
#include "host64_cpuid.c"
#include "host64_io.c"
#include "host64_thirdparty.c"
#include "host64_crt.c"
#include "host64_user32.c"
#include "host64_ole.c"
#include "host64_files.c"
#include "host64_audio.c"
#include "host64_fmod.c"
#include "host64_d3d9.c"
#include "host64_d3dx.c"
#include "host64_fx.c"
#include "host64_boot.c"

/* ------------------------------------------------------------------ window and frame state shared with DXVK */
static pthread_mutex_t window_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t window_cond = PTHREAD_COND_INITIALIZER;
static ANativeWindow *window;
static uint32_t window_serial, window_acked;
static int display_width, display_height, selected_fps = 60;
static volatile uint32_t pause_state, frame_ready;
static volatile int game_result = INT_MIN, game_started;
static char game_dir[1024], data_dir[1024], images_dir[1100];

#define FRAME_TIMES 304u
static uint32_t frame_times_us[FRAME_TIMES];
static uint64_t frame_intervals;

static uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

void void_android_frame_presented(void) {
    static uint64_t last_present;
    __atomic_store_n(&frame_ready, 1, __ATOMIC_RELEASE);
    uint64_t now = now_ns();
    if (last_present) {
        uint64_t us = (now - last_present) / 1000u, n = __atomic_load_n(&frame_intervals, __ATOMIC_RELAXED);
        __atomic_store_n(&frame_times_us[n % FRAME_TIMES], us > UINT32_MAX ? UINT32_MAX : (uint32_t)us, __ATOMIC_RELAXED);
        __atomic_store_n(&frame_intervals, n + 1, __ATOMIC_RELEASE);
    }
    last_present = now;
}
void void_perf_frame_end(uint32_t frame) { (void)frame; }
void void_input_set_screen_size(int w, int h) { void_window64_set_screen(w, h); }
uint64_t void_lock_wait_ns(void) { return 0; }
void void_native_worker_affinity_begin(void) {}
void void_native_worker_affinity_end(void) {}
int void_native_worker_affinity_apply(void) { return 0; }

int void_android_render_ready(void) {
    pthread_mutex_lock(&window_lock);
    int ready = window != NULL && !(pause_state & 1u);
    pthread_mutex_unlock(&window_lock);
    return ready;
}
/* What the OpenGL ES renderer asks the window system (host64_d3d9gl.c). */
void void_input_screen_size(int *w, int *h) { *w = g_screen_w; *h = g_screen_h; }
int void_android_display_size(int *w, int *h) {
    pthread_mutex_lock(&window_lock);
    *w = display_width; *h = display_height;
    pthread_mutex_unlock(&window_lock);
    return *w > 0 && *h > 0;
}
static char gpu_strings[512];
void void_android_gpu_strings(const char *renderer, const char *version) {
    snprintf(gpu_strings, sizeof gpu_strings, "%s\n%s", renderer ? renderer : "", version ? version : "");
}

void *void_android_window_current(uint32_t *serial, int wait) {
    pthread_mutex_lock(&window_lock);
    while (wait && !window) pthread_cond_wait(&window_cond, &window_lock);
    *serial = window_serial;
    ANativeWindow *result = window;
    pthread_mutex_unlock(&window_lock);
    return result;
}
void *void_dxvk_native_window(void) {
    pthread_mutex_lock(&window_lock);
    ANativeWindow *result = window;
    if (result) ANativeWindow_acquire(result);
    pthread_mutex_unlock(&window_lock);
    return result;
}
void void_android_window_ack(uint32_t serial) {
    pthread_mutex_lock(&window_lock);
    window_acked = serial;
    pthread_cond_broadcast(&window_cond);
    pthread_mutex_unlock(&window_lock);
}

JNIEXPORT void JNICALL PORT_JNI(GameActivity, nativeSurface)(JNIEnv *env, jclass type, jobject surface) {
    (void)type;
    ANativeWindow *next = surface ? ANativeWindow_fromSurface(env, surface) : NULL;
    pthread_mutex_lock(&window_lock);
    ANativeWindow *old = window;
    window = next;
    if (window) { display_width = ANativeWindow_getWidth(window); display_height = ANativeWindow_getHeight(window); }
    uint32_t serial = ++window_serial;
    pthread_cond_broadcast(&window_cond);
    /* The presenter releases the old surface through the acknowledgement: wait only while the game runs. */
    struct timespec limit;
    clock_gettime(CLOCK_REALTIME, &limit);
    limit.tv_sec += 2;
    while (game_started && old && window_acked != serial && pthread_cond_timedwait(&window_cond, &window_lock, &limit) == 0) {}
    pthread_mutex_unlock(&window_lock);
    if (old) ANativeWindow_release(old);
}

JNIEXPORT void JNICALL PORT_JNI(GameActivity, nativePause)(JNIEnv *env, jclass type, jboolean paused) {
    (void)env; (void)type;
    __atomic_store_n(&pause_state, paused ? 1u : 0u, __ATOMIC_RELEASE);
}

JNIEXPORT jint JNICALL PORT_JNI(GameActivity, nativeConfigure)(JNIEnv *env, jclass type, jint fps, jint query_wait_us, jint precache_wait_us, jboolean benchmark) {
    (void)env; (void)type; (void)query_wait_us; (void)precache_wait_us; (void)benchmark;
    if (game_started) return EBUSY;
    if (fps < 1 || fps > 1000) return EINVAL;
    selected_fps = fps;
    return 0;
}

static int part_folder(char *out, size_t size, const char *name, const char *fallback) {
    const char *value = getenv(name);
    if (!value || value[0] != '/') value = fallback;
    int count = snprintf(out, size, "%s", value);
    if (count < 0 || count >= (int)size) return ENAMETOOLONG;
    while (count > 1 && out[count - 1] == '/') out[--count] = 0;
    return 0;
}

/* The host's own messages (fprintf(stderr, ...), the guest's debug output) go to the log: Android discards stderr. */
static void *forward_stderr(void *fd_ptr) {
    int fd = (int)(intptr_t)fd_ptr;
    char line[1024];
    size_t n = 0;
    char c;
    while (read(fd, &c, 1) == 1) {
        if (c == '\n' || n == sizeof line - 2) {
            line[n] = 0;
            if (n) host64_log("%s", line);
            n = 0;
        } else if (c != '\r') line[n++] = c;
    }
    return NULL;
}

static void redirect_stderr(void) {
    int fds[2];
    if (pipe(fds) || dup2(fds[1], 2) < 0) return;
    close(fds[1]);
    pthread_t thread;
    if (pthread_create(&thread, NULL, forward_stderr, (void *)(intptr_t)fds[0]) == 0) pthread_detach(thread);
}

/* A host fault inside lifted code: say where the guest was (the tombstone only has host addresses), then let the
 * default handler produce the tombstone. */
#include <signal.h>
static void on_fault(int sig, siginfo_t *info, void *ctx) {
    (void)ctx;
    void_thread64_t *t = void_thread64_current();
    uint64_t fa = (uint64_t)(uintptr_t)info->si_addr;
    char line[400];
    if (t && t->cpu)
        snprintf(line, sizeof line, "[fault] signal %d code %d guest rip %llx rsp %llx fault guest address %llx stack %llx..%llx tid %u",
                 sig, info->si_code, (unsigned long long)t->cpu->rip, (unsigned long long)t->cpu->rsp,
                 (unsigned long long)(fa - (uint64_t)(uintptr_t)recomp_guest_base), (unsigned long long)t->stack_alloc,
                 (unsigned long long)(t->stack_alloc + t->stack_size), t->tid);
    else
        snprintf(line, sizeof line, "[fault] signal %d code %d on a thread without a guest CPU, address %llx", sig, info->si_code, (unsigned long long)fa);
    host64_log("%s", line);
    host64_record_stop(line);
    if (t && t->cpu) {                                          /* what the guest was doing: its registers and the words on top of its stack */
        const uint64_t *sp = (const uint64_t *)(uintptr_t)((uint64_t)(uintptr_t)recomp_guest_base + t->cpu->rsp);
        host64_log("[fault] rcx %llx rdx %llx r8 %llx rdi %llx rbx %llx", (unsigned long long)t->cpu->rcx, (unsigned long long)t->cpu->rdx,
                   (unsigned long long)t->cpu->r8, (unsigned long long)t->cpu->rdi, (unsigned long long)t->cpu->rbx);
        for (int i = 0; i < 16; i++) host64_log("[fault] stack+%d = %llx", i * 8, (unsigned long long)sp[i]);
    }
    signal(sig, SIG_DFL);
}
static void install_fault_handler(void) {
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = on_fault;
    sa.sa_flags = SA_SIGINFO | SA_RESETHAND;
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGBUS, &sa, NULL);
}

static void heartbeat_line(const char *line) { host64_log("%s", line); }
/* Progress while the game loads: the import count says whether the guest is working or waiting. */
static void *heartbeat(void *unused) {
    (void)unused;
    unsigned long long last = 0, last_calls = 0;
    for (;;) {
        sleep(10);
        unsigned long long now = void_dispatch64_imports(), calls = void_dispatch64_main_calls();
        host64_log("[host] %llu imports (+%llu in 10 s), main thread dispatcher calls +%llu/s", now, now - last,
                   (calls - last_calls) / 10);
        last = now; last_calls = calls;
        if (void_host64_gates) void_dispatch64_gates_report(heartbeat_line);
        if (getenv("HOST64_HIST")) {                       /* the newest guest call targets: where the guest is spending its time */
            uint64_t h[64];
            int n = void_dispatch64_history(h, 64);
            char line[64 * 12 + 32];
            int len = snprintf(line, sizeof line, "[hist]");
            for (int i = 0; i < n && len < (int)sizeof line - 14; i++) len += snprintf(line + len, sizeof line - (size_t)len, " %llx", (unsigned long long)h[i]);
            host64_log("%s", line);
        }
    }
    return NULL;
}

static void *run_game(void *unused) {
    (void)unused;
    redirect_stderr();
    install_fault_handler();
    pthread_t beat;
    if (pthread_create(&beat, NULL, heartbeat, NULL) == 0) pthread_detach(beat);
    char command_line[512];
    snprintf(command_line, sizeof command_line, "\"" PORT_GAME_EXE_PATH "\" " PORT_GAME_ARGS "%s", getenv("VOID_EXTRA_ARGS") ? getenv("VOID_EXTRA_ARGS") : "");
    host64_boot_t b = {
        .images = images_dir, .command_line = command_line,
        .game_host = game_dir, .data_host = data_dir,
        .game_guest = PORT_GAME_ROOT, .data_guest = "C:\\Users\\player", .cwd_guest = PORT_GAME_ROOT "\\" PORT_GAME_BIN,
        .trace = getenv("HOST64_TRACE") != NULL };
    int64_t result = void_host64_boot(&b);
    __atomic_store_n(&game_result, result < 0 ? (int)result : 0, __ATOMIC_RELEASE);
    host64_log("[host] guest returned %lld", (long long)result);
    return NULL;
}

JNIEXPORT jint JNICALL PORT_JNI(GameActivity, nativeStart)(JNIEnv *env, jclass type, jstring data, jstring renderer, jboolean fixed_seed, jint render_width, jint render_height, jint execution_mode) {
    (void)type; (void)fixed_seed; (void)execution_mode;
    if (!renderer || !data || render_width < 8 || render_width > 8192 || render_height < 8 || render_height > 8192) return EINVAL;
    if (game_started) return 0;
    const char *mode = (*env)->GetStringUTFChars(env, renderer, NULL);
    if (!mode) return ENOMEM;
    int turnip = !strcmp(mode, "dxvk-turnip"), gles = !strcmp(mode, "gles");
    int valid = !strcmp(mode, "dxvk") || turnip || gles;
    (*env)->ReleaseStringUTFChars(env, renderer, mode);
    if (!valid) return EINVAL;
    setenv("VOID_RENDERER", gles ? "gles" : "dxvk", 1);    /* Direct3DCreate9 (host64_d3d9.c) picks the renderer by it */
    char text[16];
    snprintf(text, sizeof text, "%d", render_width);  setenv("VOID_RENDER_WIDTH", text, 1);
    snprintf(text, sizeof text, "%d", render_height); setenv("VOID_RENDER_HEIGHT", text, 1);
    snprintf(text, sizeof text, "%d", selected_fps);  setenv("VOID_FPS_LIMIT", text, 1);
    setenv("VOID_DXVK_TURNIP", turnip ? "1" : "0", 1);
    const char *user = (*env)->GetStringUTFChars(env, data, NULL);
    if (!user) return -1;
    int size = snprintf(data_dir, sizeof data_dir, "%s", user);
    (*env)->ReleaseStringUTFChars(env, data, user);
    if (size < 0 || size >= (int)sizeof data_dir) return -1;
    setenv("DXVK_LOG_PATH", data_dir, 1);
    if (turnip) {
        char debug_file[1200];
        snprintf(debug_file, sizeof debug_file, "%s/tu-debug.txt", data_dir);
        setenv("TU_DEBUG_FILE", debug_file, 1);
    }
    setenv("DXVK_STATE_CACHE_PATH", data_dir, 1);
    char log_path[1200];
    snprintf(log_path, sizeof log_path, "%s/%s", data_dir, PORT_LOG_FILE);
    g_log_file = fopen(log_path, "w");
#ifdef PORT_CRASH_FILE
    snprintf(g_crash_path, sizeof g_crash_path, "%s/%s", data_dir, PORT_CRASH_FILE);
    close(open(g_crash_path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644));
#endif
    {   /* Diagnosis: userdata/env.txt, one KEY=VALUE per line ('#' comments), e.g. HOST64_TRACE_D3D=1 */
        char env_path[1200], line[1200];
        snprintf(env_path, sizeof env_path, "%s/env.txt", data_dir);
        FILE *f = fopen(env_path, "r");
        while (f && fgets(line, sizeof line, f)) {
            line[strcspn(line, "\r\n")] = 0;
            char *eq = strchr(line, '=');
            if (line[0] == '#' || !eq || eq == line) continue;
            *eq = 0;
            if (setenv(line, eq + 1, 1) == 0) host64_log("[env] %s=%s", line, eq + 1);
        }
        if (f) fclose(f);
    }
    {   /* The game's boot defaults (optional port_game_boot, weak): it runs after env.txt, so a value it sets with
         * setenv(name, value, 0) yields to any env.txt line. */
        extern void port_game_boot(void) __attribute__((weak));
        if (port_game_boot) port_game_boot();
    }
    int error = part_folder(game_dir, sizeof game_dir, "PORT_PART_GAME", PORT_GAME_STORAGE "/game");
    if (!error && getenv("PORT_PART_IMAGES")) error = part_folder(images_dir, sizeof images_dir, "PORT_PART_IMAGES", "");
    if (error) return error;
    if (gles) {
        uint64_t lowest = UINT64_MAX;
        for (size_t i = 0; i < NMODS; i++) if (mods[i].base < lowest) lowest = mods[i].base;
        void_d3d9gl64_setup(data_dir, lowest == UINT64_MAX ? 0 : lowest);
    }
    void_input64_attach();                                  /* GetMessage waits for the keys nativeKey posts */
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, PORT_HOST_STACK_SIZE);
    pthread_t thread;
    error = pthread_create(&thread, &attr, run_game, NULL);
    pthread_attr_destroy(&attr);
    if (error) return error;
    pthread_detach(thread);
    game_started = 1;
    return 0;
}

JNIEXPORT jint JNICALL PORT_JNI(GameActivity, nativeStatus)(JNIEnv *env, jclass type) {
    (void)env; (void)type;
    int result = __atomic_load_n(&game_result, __ATOMIC_ACQUIRE);
    if (result != INT_MIN) return result;
    return __atomic_load_n(&frame_ready, __ATOMIC_ACQUIRE) ? INT_MAX : INT_MIN;
}

JNIEXPORT void JNICALL PORT_JNI(GameActivity, nativeKey)(JNIEnv *env, jclass type, jint vk, jboolean down) {
    (void)env; (void)type;
    if (game_started && vk > 0 && vk < 256) void_input64_key((uint32_t)vk, down != JNI_FALSE);
}

/* A touch as the mouse: x and y are fractions of the surface, buttons as void_input64_mouse takes them. */
JNIEXPORT void JNICALL PORT_JNI(GameActivity, nativePointer)(JNIEnv *env, jclass type, jfloat x, jfloat y, jint buttons) {
    (void)env; (void)type;
    if (game_started) void_input64_pointer(x, y, (uint32_t)buttons & 7u);
}

JNIEXPORT jboolean JNICALL PORT_JNI(GameActivity, nativeGamepad)(JNIEnv *env, jclass type, jboolean present, jint buttons, jint lt, jint rt, jint lx, jint ly, jint rx, jint ry) {
    (void)env; (void)type;
    if (!game_started) return JNI_FALSE;
    void_input64_gamepad(present != JNI_FALSE, (uint32_t)buttons, (uint32_t)lt, (uint32_t)rt, lx, ly, rx, ry);
    return present != JNI_FALSE;                            /* the game sees the pad: the activity may hide its touch controls */
}

JNIEXPORT jstring JNICALL PORT_JNI(GameActivity, nativeGpuStrings)(JNIEnv *env, jclass type) {
    (void)type;
    return (*env)->NewStringUTF(env, gpu_strings[0] ? gpu_strings : "\n");
}

JNIEXPORT jlong JNICALL PORT_JNI(GameActivity, nativeFrameTimes)(JNIEnv *env, jclass type, jintArray out) {
    (void)type;
    uint64_t n = __atomic_load_n(&frame_intervals, __ATOMIC_ACQUIRE);
    jsize length = out ? (*env)->GetArrayLength(env, out) : 0;
    if (length > (jsize)FRAME_TIMES) length = (jsize)FRAME_TIMES;
    jint values[FRAME_TIMES];
    for (jsize i = 0; i < length; ++i) {
        uint64_t back = (uint64_t)(length - i);
        uint32_t us = back <= n ? __atomic_load_n(&frame_times_us[(n - back) % FRAME_TIMES], __ATOMIC_RELAXED) : 0;
        values[i] = us > INT32_MAX ? INT32_MAX : (jint)us;
    }
    if (length) (*env)->SetIntArrayRegion(env, out, 0, length, values);
    return (jlong)n;
}
