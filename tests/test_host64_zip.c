/* The game played from a stored ZIP (PORT_MOUNT_GAME): host64_files.c reads the archive's stored files in place,
 * finds its directories, lists them with the folder's own entries, copies a file into the folder before it is
 * written, and void_files64_read (the loader's and D3DX's reader) falls back to the archive. The test writes its own
 * archive: zipmount.c only reads data at the offsets the index gives, so plain bytes and a "ZMI1" index stand in
 * for a ZIP and the launcher's index. Built like test_host64_folders.c, for a device or the Windows desktop
 * harness; it works in /data/local/tmp/host64_zip, or the folder given as its argument. */
#define RECOMP_TLS _Thread_local
#include "../host/host64.h"
#include "../host/host64_mem.c"
#include "../host/host64_dispatch.c"
#include "../host/host64_teb.c"
#include "../host/host64_heap.c"
#include "../host/host64_sched.c"
#include "../host/host64_files.c"
#include <fcntl.h>
#include <stdio.h>
#ifdef _WIN32
#include <io.h>
#define open_ro(p) _open((p), _O_RDONLY | _O_BINARY)
#else
#define open_ro(p) open((p), O_RDONLY | O_CLOEXEC)
#endif

static int failures;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); failures++; } } while (0)

static CPU *cpu;
static uint64_t text, text2;
static uint32_t attributes(const char *path) {
    strcpy((char *)void_guest64_mapped(text, 600), path);
    cpu->rcx = text;
    f_GetFileAttributesA(cpu);
    return (uint32_t)cpu->rax;
}
static int copy_file(const char *from, const char *to) {
    strcpy((char *)void_guest64_mapped(text, 600), from);
    strcpy((char *)void_guest64_mapped(text2, 600), to);
    cpu->rcx = text; cpu->rdx = text2; cpu->r8 = 0;
    f_CopyFileA(cpu);
    return (int)cpu->rax;
}
static uint32_t last_error(void) { return rd_gs32(TEB64_LAST_ERROR); }

static void put(FILE *f, uint64_t v, int bytes) { for (int i = 0; i < bytes; i++) fputc((int)(v >> (8 * i)) & 0xFF, f); }
static void write_file(const char *path, const char *text_) { FILE *f = fopen(path, "wb"); fputs(text_, f); fclose(f); }
static int read_back(const char *path, char *out, size_t cap) {
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    size_t n = fread(out, 1, cap - 1, f);
    out[n] = 0;
    fclose(f);
    return (int)n;
}
/* The whole content of a handle opened with create_file. */
static int handle_text(uint64_t h, char *out, size_t cap) {
    obj_t *o = obj_get(h);
    if (!o) return -1;
    o->pos = 0;
    size_t n = file_read(o, (uint8_t *)out, cap - 1);
    out[n] = 0;
    return (int)n;
}

typedef struct { const char *path, *data; uint32_t flags; } item_t;

int main(int argc, char **argv) {
    const char *dir = argc > 1 ? argv[1] : "/data/local/tmp/host64_zip";
    char game[600], home[600], archive[700], index[700], path[900], buf[4096];
    snprintf(game, sizeof game, "%s/game", dir);                  /* the sidecar: the launcher may not have made it */
    snprintf(home, sizeof home, "%s/home", dir);
    snprintf(archive, sizeof archive, "%s/game.zip", dir);
    snprintf(index, sizeof index, "%s/game.zmi", dir);
    host_mkdir(dir); host_mkdir(home);

    /* Sorted by lower-case path, as StoredArchive.java writes them. */
    static const item_t items[] = {
        { "bin/Game.dll", "dll bytes", 0 },
        { "bin/missing.txt", "", 1 },                              /* sidecar, never unpacked */
        { "bin/Risen.exe", "MZ executable", 0 },
        { "data/compiled/sounds.pak", "PAK0123456789", 0 },
        { "data/ini/Config.xml", "<config/>", 0 },
        { "data/ini/loc.ini", "", 1 },                             /* sidecar, unpacked below */
    };
    const size_t count = sizeof items / sizeof *items;
    uint64_t offsets[16];
    FILE *z = fopen(archive, "wb");
    fputs("PK fake local headers ", z);
    for (size_t i = 0; i < count; i++) {
        offsets[i] = (uint64_t)ftell(z);
        fputs(items[i].data, z);
        fputs("|", z);
    }
    long archive_size = ftell(z);
    fclose(z);
    FILE *x = fopen(index, "wb");
    fputs("ZMI1", x); put(x, count, 4); put(x, (uint64_t)archive_size, 8);
    for (int i = 0; i < 32; i++) fputc(0, x);                      /* SHA-256 of the central directory: unused */
    for (size_t i = 0; i < count; i++) {
        put(x, items[i].flags ? (uint64_t)-1 : offsets[i], 8); put(x, strlen(items[i].data), 8);
        put(x, 0, 4); put(x, items[i].flags, 4); put(x, 1700000000123ull, 8);
        put(x, strlen(items[i].path), 2); fputs(items[i].path, x);
    }
    fclose(x);
    int fd = open_ro(archive);
    CHECK(fd >= 0);
    char fd_text[16];
    snprintf(fd_text, sizeof fd_text, "%d", fd);
#ifdef _WIN32
    _putenv_s("PORT_MOUNT_GAME", index); _putenv_s("PORT_MOUNT_FD_GAME", fd_text); _putenv_s("PORT_PART_GAME", game);
#else
    setenv("PORT_MOUNT_GAME", index, 1); setenv("PORT_MOUNT_FD_GAME", fd_text, 1); setenv("PORT_PART_GAME", game, 1);
#endif
    void_files64_set_roots("C:\\Games\\Game", game, "C:\\Users\\player", home);
    CHECK(g_zip && zm_count(g_zip) == count);
    struct stat st;
    CHECK(stat(game, &st) == 0);                                   /* the sidecar folder now exists */
    snprintf(path, sizeof path, "%s/data", game); host_mkdir(path);
    snprintf(path, sizeof path, "%s/data/ini", game); host_mkdir(path);
    snprintf(path, sizeof path, "%s/data/ini/loc.ini", game); write_file(path, "[loc]");

    if (void_guest64_reserve(1ull << 32)) { printf("cannot reserve guest memory\n"); return 1; }
    void_vm64_set_arena(0x10000000, 0xF0000000);
    void_thread64_t *t = void_thread64_create(0x100000, 5);
    CHECK(t);
    void_thread64_enter(t);
    cpu = t->cpu;
    text = void_vm64_alloc(0x1000, 0x10000, VOID64_PROT_READ | VOID64_PROT_WRITE);
    text2 = void_vm64_alloc(0x1000, 0x10000, VOID64_PROT_READ | VOID64_PROT_WRITE);

    /* Attributes: the archive's files and directories, the folder's own, any case, sidecar files only if unpacked. */
    CHECK(attributes("C:\\Games\\Game\\bin\\Risen.exe") == 0x80u);
    CHECK(attributes("c:/games/game/BIN/risen.EXE") == 0x80u);
    CHECK(attributes("C:\\Games\\Game\\bin") == 0x10u);
    CHECK(attributes("C:\\Games\\Game\\data\\compiled") == 0x10u);
    CHECK(attributes("C:\\Games\\Game\\data\\ini\\loc.ini") == 0x80u);
    CHECK(attributes("C:\\Games\\Game\\bin\\missing.txt") == 0xFFFFFFFFu && last_error() == ERR_FILE_NOT_FOUND);
    CHECK(attributes("C:\\Games\\Game\\bin\\Risen") == 0xFFFFFFFFu);
    CHECK(attributes("C:\\Games\\Game\\bi") == 0xFFFFFFFFu);

    /* A stored file read in place: contents, size, seeking, no writes through the handle. */
    uint64_t h = create_file("C:\\Games\\Game\\data\\compiled\\SOUNDS.pak", 0x80000000u, 3);
    CHECK(h != INVALID_HANDLE);
    obj_t *o = obj_get(h);
    CHECK(o && o->zip && !o->f && file_size(o) == 13);
    CHECK(handle_text(h, buf, sizeof buf) == 13 && !strcmp(buf, "PAK0123456789"));
    CHECK(file_seek(o, -4, 2) == 9);
    CHECK(file_read(o, (uint8_t *)buf, 100) == 4 && !memcmp(buf, "6789", 4));
    CHECK(file_write(o, "x", 1) == 0);
    snprintf(path, sizeof path, "%s/data/compiled", game);
    CHECK(stat(path, &st) != 0);                                   /* reading copies nothing */
    cpu->rcx = h; f_CloseHandle(cpu); CHECK(cpu->rax == 1);
    CHECK(create_file("C:\\Games\\Game\\bin\\missing.txt", 0x80000000u, 3) == INVALID_HANDLE && last_error() == ERR_FILE_NOT_FOUND);
    CHECK(create_file("C:\\Games\\Game\\bin", 0x80000000u, 3) == INVALID_HANDLE && last_error() == ERR_ACCESS_DENIED);
    CHECK(create_file("C:\\Games\\Game\\bin\\Risen.exe", 0x80000000u, 1) == INVALID_HANDLE && last_error() == ERR_FILE_EXISTS);

    /* The loader's reader: the archive, the folder (which wins), nothing. */
    size_t n = 0;
    uint8_t *data = void_files64_read("C:\\Games\\Game\\bin\\risen.exe", &n);
    CHECK(data && n == 13 && !memcmp(data, "MZ executable", 13));
    free(data);
    data = void_files64_read("C:\\Games\\Game\\data\\ini\\loc.ini", &n);
    CHECK(data && n == 5 && !memcmp(data, "[loc]", 5));
    free(data);
    CHECK(!void_files64_read("C:\\Games\\Game\\bin\\missing.txt", &n) && n == 0);

    /* Opened to write: the archive's bytes are copied into the folder first, its directories made. */
    h = create_file("C:\\Games\\Game\\data\\ini\\Config.xml", 0xC0000000u, 3);
    CHECK(h != INVALID_HANDLE);
    o = obj_get(h);
    CHECK(o && o->f && !o->zip);
    CHECK(handle_text(h, buf, sizeof buf) == 9 && !strcmp(buf, "<config/>"));
    o->pos = 9;
    CHECK(file_write(o, "<more/>", 7) == 7);
    cpu->rcx = h; f_CloseHandle(cpu);
    snprintf(path, sizeof path, "%s/data/ini/Config.xml", game);
    CHECK(read_back(path, buf, sizeof buf) == 16 && !strcmp(buf, "<config/><more/>"));
    data = void_files64_read("C:\\Games\\Game\\data\\ini\\config.xml", &n);
    CHECK(data && n == 16);                                        /* the folder's copy now */
    free(data);
    h = create_file("C:\\Games\\Game\\bin\\Game.dll", 0x40000000u, 2);   /* CREATE_ALWAYS: emptied, not copied */
    CHECK(h != INVALID_HANDLE);
    o = obj_get(h);
    CHECK(o && o->f && file_size(o) == 0);
    cpu->rcx = h; f_CloseHandle(cpu);
    h = create_file("C:\\Games\\Game\\data\\compiled\\new.txt", 0x40000000u, 1);  /* a new file in an archive folder */
    CHECK(h != INVALID_HANDLE);
    cpu->rcx = h; f_CloseHandle(cpu);
    snprintf(path, sizeof path, "%s/data/compiled/new.txt", game);
    CHECK(stat(path, &st) == 0);

    /* Listings: the folder's names and the archive's, once each, any case; a folder only the archive has. */
    char **names = NULL; int count_ = 0;
    snprintf(path, sizeof path, "%s/bin", game);
    CHECK(list_dir(path, "*", &names, &count_));
    int risen = 0, game_dll = 0, missing = 0;
    for (int i = 0; i < count_; i++) {
        risen += !strcmp(names[i], "Risen.exe");
        game_dll += !strcmp(names[i], "Game.dll");
        missing += !strcmp(names[i], "missing.txt");
        free(names[i]);
    }
    free(names);
    CHECK(risen == 1 && game_dll == 1 && missing == 0);
    snprintf(path, sizeof path, "%s", game);
    names = NULL; count_ = 0;
    CHECK(list_dir(path, "*", &names, &count_));
    int bin = 0, dat = 0;
    for (int i = 0; i < count_; i++) { bin += !strcmp(names[i], "bin"); dat += !strcmp(names[i], "data"); free(names[i]); }
    free(names);
    CHECK(bin == 1 && dat == 1);
    snprintf(path, sizeof path, "%s/data/ini", game);
    names = NULL; count_ = 0;
    CHECK(list_dir(path, "*.ini", &names, &count_) && count_ == 1 && !strcmp(names[0], "loc.ini"));
    free(names[0]); free(names);

    /* CopyFile from the archive. */
    CHECK(copy_file("C:\\Games\\Game\\bin\\Risen.exe", "C:\\Users\\player\\copy.exe"));
    snprintf(path, sizeof path, "%s/copy.exe", home);
    CHECK(read_back(path, buf, sizeof buf) == 13 && !strcmp(buf, "MZ executable"));

    printf("%s\n", failures ? "FAILED" : "ok");
    return failures != 0;
}
