/* Desktop harness for the 64-bit host: maps every lifted module listed in the game's generated/modules64.inc from a
 * folder of images already rebased to their private bases, binds each module's import table to the shims (or to
 * another module's export), and runs the executable's entry point on a guest thread, stopping with a message at the
 * first import or instruction the host cannot answer yet. Not a unit test: the lifted modules are linked in, each
 * built with -Drecomp_dispatch_table=<id>_dispatch_table, -Drecomp_dispatch_count=<id>_dispatch_count and
 * -Drecomp_imports=<id>_imports.
 *
 *   host64_runner <folder of rebased images> ["command line"]     env HOST64_TRACE=1 prints every import called */
#define RECOMP_TLS _Thread_local
#include <windows.h>
#include "../host/host64.h"
#include "../host/host64_mem.c"
#include "../host/host64_pe.c"
#include "../host/host64_dispatch.c"
#include "../host/host64_teb.c"
#include "../host/host64_heap.c"
#include "../host/host64_sched.c"
#include "../host/host64_kernel32.c"
#include "../host/host64_modules.c"
#include "../host/host64_cpuid.c"
#include "../host/host64_io.c"
#include "../host/host64_thirdparty.c"
#include "../host/host64_crt.c"
#include "../host/host64_user32.c"
#include "../host/host64_ole.c"
#include "../host/host64_files.c"
#include "../host/host64_audio.c"
#include "../host/host64_fmod.c"
#include "../host/host64_d3d9.c"
#include "../host/host64_d3dx.c"
#include "../host/host64_fx.c"
#include "d3d9_null64.c"
#include <stdio.h>
#include "../host/host64_boot.c"

/* A fault in lifted code: say which guest address was touched and where the guest was, since the host address
 * alone means nothing. */
static LONG CALLBACK on_fault(EXCEPTION_POINTERS *ep) {
    DWORD code = ep->ExceptionRecord->ExceptionCode;
    if (code != EXCEPTION_ACCESS_VIOLATION && code != EXCEPTION_ILLEGAL_INSTRUCTION && code != EXCEPTION_STACK_OVERFLOW &&
        code != EXCEPTION_INT_DIVIDE_BY_ZERO) return EXCEPTION_CONTINUE_SEARCH;
    void_thread64_t *t = void_thread64_current();
    unsigned long long a = ep->ExceptionRecord->NumberParameters > 1 ? ep->ExceptionRecord->ExceptionInformation[1] : 0;
    fprintf(stderr, "[fault] code %08lx %s guest address %llx (host %llx); guest rip %llx rsp %llx after %llu imports\n",
            code, ep->ExceptionRecord->NumberParameters > 1 && ep->ExceptionRecord->ExceptionInformation[0] ? "writing" : "reading",
            a - (unsigned long long)(uintptr_t)recomp_guest_base, a, t ? (unsigned long long)t->cpu->rip : 0ull,
            t ? (unsigned long long)t->cpu->rsp : 0ull, n_imports);
    {
        uint64_t hist[24];
        int n = void_dispatch64_history(hist, 24);
        fprintf(stderr, "[fault] last calls:");
        for (int i = 0; i < n; i++) fprintf(stderr, " %llx", (unsigned long long)hist[i]);
        fprintf(stderr, "\n");
    }
    if (t) {                                                   /* the guest's top stack words: return addresses for a leaf */
        for (int i = 0; i < 6; i++) {
            const uint64_t *w = (const uint64_t *)void_guest64_mapped(t->cpu->rsp + 8ull * i, 8);
            if (w) fprintf(stderr, "[fault]   [rsp+%x] %llx\n", i * 8, (unsigned long long)*w);
        }
    }
    fflush(stderr);
    ExitProcess(3);
    return EXCEPTION_EXECUTE_HANDLER;
}

int main(int argc, char **argv) {
    AddVectoredExceptionHandler(1, on_fault);
    /* HOST64_GAME: the install; HOST64_GUEST_CWD: the working directory the game expects, under C:\Games\Game. */
    const char *game = getenv("HOST64_GAME"), *data = getenv("HOST64_DATA"), *cwd = getenv("HOST64_GUEST_CWD");
    if (argc < 2 || !game) {
        fprintf(stderr, "usage: HOST64_GAME=<install> host64_runner <folder of rebased images, or - for the install's own> [command line]\n");
        return 1;
    }
    host64_boot_t b = {
        .images = strcmp(argv[1], "-") ? argv[1] : NULL,
        .command_line = argc > 2 ? argv[2] : "game.exe",
        .game_host = game,
        .data_host = data ? data : "h64_data",                                              /* a scratch profile */
        .game_guest = "C:\\Games\\Game", .data_guest = "C:\\Users\\player",
        .cwd_guest = cwd ? cwd : "C:\\Games\\Game",
        .trace = getenv("HOST64_TRACE") != NULL };
    return void_host64_boot(&b) < 0 ? 1 : 0;
}
