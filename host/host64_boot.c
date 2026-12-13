/* Start-up of the 64-bit host, shared by the desktop harness (tests/host64_runner.c) and the Android entry
 * (host64_android.c): reserves the guest window, registers the host modules, maps every lifted module listed in the
 * game's generated/modules64.inc, binds each module's imports to the shims (or to another module's export), runs the
 * DLL entry points and then the executable's.
 *
 * The images come from the game's own installation: MODULE64_FILE gives each one's path below the game folder and the
 * size and CRC-32 of the file that was lifted. The loader checks the player's file against them and moves it to its
 * private base in memory. A folder of images already rebased (host64_boot_t.images) is still read when given, for
 * development.
 *
 * Include it after the host64_*.c files and the Direct3D backend. The includer may define HOST64_LOG(...) first (the
 * default is stderr), and each lifted module must be built with -Drecomp_dispatch_table=<id>_dispatch_table,
 * -Drecomp_dispatch_count=<id>_dispatch_count and -Drecomp_imports=<id>_imports. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef HOST64_BEFORE_EXIT
#define HOST64_BEFORE_EXIT() ((void)0)     /* the includer may give pending output time to leave (a log forwarder thread) */
#endif
#ifndef HOST64_LOG
#define HOST64_LOG(...) (fprintf(stderr, __VA_ARGS__), fflush(stderr))
#endif

#define MODULE64_FILE(id, path, size, crc)
#define MODULE64(id, file, base, hle, nimports, exe) \
    extern const void_entry64_t id##_dispatch_table[]; extern const uint32_t id##_dispatch_count; \
    extern const void_import64_t id##_imports[];
#include "modules64.inc"
#undef MODULE64

static const struct { const char *file; uint64_t base, hle; uint32_t nimports; int exe;
                      const void_entry64_t *table; const uint32_t *tcount; const void_import64_t *imports; } mods[] = {
#define MODULE64(id, file, base, hle, nimports, exe) \
    { file, base, hle, nimports, exe, id##_dispatch_table, &id##_dispatch_count, id##_imports },
#include "modules64.inc"
#undef MODULE64
};
#define NMODS (sizeof mods / sizeof *mods)
#undef MODULE64_FILE

/* Where each image is in the installation and what the lifted file was. */
static const struct { const char *file, *path; uint32_t size, crc; } mod_files[] = {
#define MODULE64(id, file, base, hle, nimports, exe)
#define MODULE64_FILE(id, path, size, crc) { #id, path, size, crc },
#include "modules64.inc"
#undef MODULE64
#undef MODULE64_FILE
    { NULL, NULL, 0, 0 }
};
static const char *const mod_ids[] = {
#define MODULE64(id, file, base, hle, nimports, exe) #id,
#define MODULE64_FILE(id, path, size, crc)
#include "modules64.inc"
#undef MODULE64
#undef MODULE64_FILE
};


static int boot_strcmp_ci(const char *x, const char *y) {
    for (; *x && *y; x++, y++) {
        int p = *x >= 'A' && *x <= 'Z' ? *x + 32 : *x, q = *y >= 'A' && *y <= 'Z' ? *y + 32 : *y;
        if (p != q) return p - q;
    }
    return *x - *y;
}

static const void_pe64_t *g_pes;
/* Windows calls DllMain(DLL_THREAD_ATTACH / DLL_THREAD_DETACH) of every loaded DLL on the thread that starts or ends. */
static void boot_on_thread(void_thread64_t *t, int attach) {
    for (size_t i = 0; i < NMODS; i++) {
        if (mods[i].exe || !g_pes[i].entry) continue;
        uint64_t args[3] = { g_pes[i].base, attach ? 2u : 3u, 0 };
        void_call_guest64(t->cpu, g_pes[i].entry, args, 3, 0);
    }
}

static unsigned long long n_imports;
static int boot_trace;
static unsigned long long boot_window_from = ~0ull, boot_window_count;   /* HOST64_TRACE_FROM, HOST64_TRACE_COUNT: trace a window of imports */
static const char *boot_trace_dll;                                       /* HOST64_TRACE_DLL: trace every import of one DLL */
static void boot_on_trace(const char *dll, const char *name) {   /* only installed when a trace is asked for */
    unsigned long long n = __atomic_add_fetch(&n_imports, 1, __ATOMIC_RELAXED);
    if (boot_trace || (n >= boot_window_from && n - boot_window_from < boot_window_count) ||
        (boot_trace_dll && !boot_strcmp_ci(dll, boot_trace_dll)))
        HOST64_LOG("[import] %s!%s\n", dll, name);
}
/* HOST64_RECORD_STOP(text): the entry may record why the game stopped where a crash monitor finds it. */
#ifndef HOST64_RECORD_STOP
#define HOST64_RECORD_STOP(text) ((void)0)
#endif
static void boot_on_fatal(const char *msg) {
    HOST64_LOG("[stop] %s\n[stop] after %llu imports\n", msg, (unsigned long long)void_dispatch64_imports());
    HOST64_RECORD_STOP(msg);
    HOST64_BEFORE_EXIT();
    exit(2);
}
static void boot_on_exit_process(uint32_t code) {
    HOST64_LOG("[exit] ExitProcess(%u) after %llu imports\n", code, (unsigned long long)void_dispatch64_imports());
    if (code == 0) HOST64_RECORD_STOP("Clean exit");
    else {
        char text[48];
        snprintf(text, sizeof text, "ExitProcess(%u)", code);
        HOST64_RECORD_STOP(text);
    }
    HOST64_BEFORE_EXIT();
    exit((int)code);
}

typedef struct {
    const char *images;                  /* development: a folder of images already rebased; NULL or "" for the game's own */
    const char *command_line;
    const char *game_host, *data_host;   /* where the guest's game folder and user profile live on this machine */
    const char *game_guest, *data_guest; /* the same as the guest sees them */
    const char *cwd_guest;
    int trace;
} host64_boot_t;

static uint32_t boot_crc32(const uint8_t *p, size_t n) {
    static uint32_t table[256];
    if (!table[1]) for (uint32_t i = 0; i < 256; i++) {
        uint32_t c = i;
        for (int k = 0; k < 8; k++) c = c & 1 ? 0xEDB88320u ^ (c >> 1) : c >> 1;
        table[i] = c;
    }
    uint32_t c = 0xFFFFFFFFu;
    while (n--) c = table[(c ^ *p++) & 0xFF] ^ (c >> 8);
    return c ^ 0xFFFFFFFFu;
}

static uint8_t *boot_read(const char *path, size_t *size) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    uint8_t *buf = NULL;
    long n = fseek(f, 0, SEEK_END) == 0 ? ftell(f) : -1;
    if (n > 0 && fseek(f, 0, SEEK_SET) == 0 && (buf = (uint8_t *)malloc((size_t)n)) &&
        fread(buf, 1, (size_t)n, f) != (size_t)n) { free(buf); buf = NULL; }
    fclose(f);
    *size = buf ? (size_t)n : 0;
    return buf;
}

/* Module i's image at its private base, from the installation (checked and moved here) or the development folder of
 * rebased images. NULL after logging why. */
static uint8_t *boot_image(const host64_boot_t *b, size_t i, size_t *size) {
    char path[1100];
    if (b->images && *b->images) {
        snprintf(path, sizeof path, "%s/%s", b->images, mods[i].file);
        uint8_t *buf = boot_read(path, size);
        if (!buf) HOST64_LOG("cannot read %s\n", path);
        return buf;
    }
    const char *guest = NULL;
    uint32_t want_size = 0, want_crc = 0;
    for (size_t k = 0; mod_files[k].file; k++)
        if (!strcmp(mod_files[k].file, mod_ids[i])) { guest = mod_files[k].path; want_size = mod_files[k].size; want_crc = mod_files[k].crc; }
    if (!guest) { HOST64_LOG("modules64.inc gives no MODULE64_FILE for %s\n", mods[i].file); return NULL; }
    char full[600];
    snprintf(full, sizeof full, "%s\\%s", b->game_guest, guest);
    if (!void_files64_resolve(full, path, sizeof path)) { HOST64_LOG("%s is outside the game folder\n", guest); return NULL; }
    uint8_t *buf = boot_read(path, size);
    char text[700];
    if (!buf) {
        snprintf(text, sizeof text, "The game folder has no %s", guest);
    } else if (*size != want_size || boot_crc32(buf, *size) != want_crc) {
        snprintf(text, sizeof text, "%s is not the version this port was made for", guest);
    } else {
        const char *err = NULL;
        if (!void_pe64_rebase(buf, *size, mods[i].base, &err)) return buf;
        snprintf(text, sizeof text, "%s: %s", guest, err);
    }
    free(buf);
    HOST64_LOG("[load] %s (%s)\n", text, path);
    HOST64_RECORD_STOP(text);
    return NULL;
}

/* Returns the entry point's result, or a negative value when start-up failed (already logged). */
static int64_t void_host64_boot(const host64_boot_t *b) {
    boot_trace = b->trace;
    if (getenv("HOST64_TRACE_FROM")) boot_window_from = strtoull(getenv("HOST64_TRACE_FROM"), NULL, 10);
    if (getenv("HOST64_TRACE_COUNT")) boot_window_count = strtoull(getenv("HOST64_TRACE_COUNT"), NULL, 10);
    boot_trace_dll = getenv("HOST64_TRACE_DLL");
    void_host64_set_fatal(boot_on_fatal);
    if (boot_trace || boot_window_count || boot_trace_dll) void_host64_set_trace(boot_on_trace);
    void_host64_gates = getenv("HOST64_GATES") != NULL;
    void_process64_set_exit(boot_on_exit_process);

    uint64_t top = 0;
    for (size_t i = 0; i < NMODS; i++) if (mods[i].base > top) top = mods[i].base;
    uint64_t arena = (top + (512ull << 20) + 0xFFFFFFFull) & ~0xFFFFFFFull;
    if (void_guest64_reserve(arena + (2ull << 30))) { HOST64_LOG("cannot reserve the guest window\n"); return -1; }
    void_vm64_set_arena(arena, arena + (1ull << 30));

    void_sched64_register();
    void_kernel32_64_register();
    void_modules64_register();
    void_io64_register();
    void_thirdparty64_register();
    void_crt64_register();
    void_user32_64_register();
    void_ole64_register();
    void_files64_register();
    /* The FMOD stand-in only when the game's fmod.dll is not lifted: a lifted one mixes for itself and plays through
     * the WASAPI device of host64_audio.c, and shims would take its exports' place. */
    {
        int lifted = 0;
        for (size_t i = 0; i < NMODS; i++) if (!boot_strcmp_ci(mods[i].file, "fmod.dll")) lifted = 1;
        if (!lifted) void_fmod64_register();
    }
    void_audio64_register();
    void_d3d9_64_register();
    void_d3dx64_register();
    void_fx64_register();
    void_hle64_set_resolver(void_modules64_resolve);
    void_files64_set_roots(b->game_guest, b->game_host, b->data_guest, b->data_host);
    void_files64_set_cwd(b->cwd_guest);

    void_pe64_t pe[NMODS];
    g_pes = pe;
    void_sched64_thread_hook = boot_on_thread;
    uint64_t exe_entry = 0;
    for (size_t i = 0; i < NMODS; i++) {                       /* map everything first: exports must exist to bind */
        size_t n;
        uint8_t *buf = boot_image(b, i, &n);
        if (!buf) return -1;
        const char *err = NULL;
        if (void_pe64_map(buf, n, mods[i].base, mods[i].imports, mods[i].nimports, mods[i].hle, 8, &pe[i], &err)) {
            HOST64_LOG("load of %s failed: %s\n", mods[i].file, err); return -1;
        }
        free(buf);
        { char gp[300]; snprintf(gp, sizeof gp, "%s\\%s", b->cwd_guest, mods[i].file); void_modules64_add(mods[i].file, gp, &pe[i], mods[i].exe); }
        if (pe[i].tls_rva && void_tls64_add_image(&pe[i])) { HOST64_LOG("unusable TLS directory in %s\n", mods[i].file); return -1; }
        void_dispatch64_add(mods[i].table, *mods[i].tcount);
        if (mods[i].exe) exe_entry = pe[i].entry;
    }
    for (size_t i = 0; i < NMODS; i++) {
        int missing = void_hle64_bind(mods[i].imports, mods[i].nimports, mods[i].hle, 8);
        HOST64_LOG("[load] %-16s base=%llx imports=%u (%d unresolved)\n", mods[i].file,
                   (unsigned long long)pe[i].base, pe[i].imports_bound, missing);
    }
    if (!exe_entry) { HOST64_LOG("no executable among the modules\n"); return -1; }

    void_process64_set_command_line(b->command_line);
    void_thread64_t *t = void_thread64_create(8u << 20, 0x100);
    if (!t) { HOST64_LOG("cannot create the main thread\n"); return -1; }
    void_thread64_enter(t);

    void_tls64_callbacks(t, 1);                                /* TLS callbacks, process attach */

    /* DLL entry points, dependencies first (a DLL's C runtime is initialised by its DllMain, DLL_PROCESS_ATTACH = 1). */
    int state[NMODS];
    memset(state, 0, sizeof state);
    for (size_t round = 0; round < NMODS; round++)
        for (size_t i = 0; i < NMODS; i++) {
            if (state[i]) continue;
            if (mods[i].exe || !pe[i].entry) { state[i] = 2; continue; }
            int ready = 1;
            for (uint32_t k = 0; k < mods[i].nimports && ready; k++)
                for (size_t j = 0; j < NMODS; j++)
                    if (j != i && !state[j] && !mods[j].exe && pe[j].entry && !boot_strcmp_ci(mods[j].file, mods[i].imports[k].dll)) {
                        ready = 0;
                        break;
                    }
            if (!ready) continue;
            state[i] = 1;
            uint64_t args[3] = { pe[i].base, 1, 0 };
            HOST64_LOG("[init] DllMain(%s)\n", mods[i].file);
            uint64_t ok = void_call_guest64(t->cpu, pe[i].entry, args, 3, 0);
            if (!(uint32_t)ok) { HOST64_LOG("[stop] DllMain of %s failed\n", mods[i].file); return -2; }
        }
    uint64_t r = void_call_guest64(t->cpu, exe_entry, NULL, 0, 0);
    HOST64_LOG("[done] entry returned %llu after %llu imports\n", (unsigned long long)r, (unsigned long long)void_dispatch64_imports());
    return (int64_t)r;
}
