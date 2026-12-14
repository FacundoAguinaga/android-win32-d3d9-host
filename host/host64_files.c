/* Kernel objects and files for the 64-bit host: a handle table (files, events, mutexes), CreateFile/ReadFile/
 * WriteFile/SetFilePointerEx, the path mapping from the guest's Windows paths to the host's folders, and the
 * wait functions. The host runs one guest thread, so a wait that would have to block stops with a message instead.
 *
 * Paths: the guest sees the game at <guest root> (set by void_files64_set_roots); a path under it maps to the host
 * folder of the game, one under the guest profile maps to the host's data folder, anything else is refused as
 * not found. Matching ignores case and treats / and \ alike, as Windows does.
 *
 * The game may be played straight from a ZIP whose files are stored without compression (the launcher's
 * PORT_MOUNT_GAME, zipmount.c). The game's host folder is then the archive's sidecar: the few compressed files,
 * unpacked by the launcher, and whatever the game writes. A path the folder lacks is looked up in the archive: a
 * stored file is read in place, a directory exists while a file lies below it, and a file only the archive has is
 * copied into the folder before it is written. */
#include "host64.h"
#include "zipmount.c"
#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#ifdef _WIN32
#include <direct.h>
#include <io.h>
#define fseek64 _fseeki64
#define ftell64 _ftelli64
#define host_mkdir(p) _mkdir(p)
#else
#include <dirent.h>
#include <sys/types.h>
#include <unistd.h>
#define fseek64 fseeko
#define ftell64 ftello
#define host_mkdir(p) mkdir((p), 0775)
#endif

#undef A0
#undef A1
#undef A2
#undef A3
#define A0(c) ((c)->rcx)
#define A1(c) ((c)->rdx)
#define A2(c) ((c)->r8)
#define A3(c) ((c)->r9)
#define FSTK(c, i) f_stack((c), (i))

#define ERR_FILE_NOT_FOUND 2
#define ERR_ACCESS_DENIED 5
#define ERR_INVALID_HANDLE_ 6
#define ERR_FILE_EXISTS 80
#define ERR_INVALID_PARAM 87
#define ERR_ALREADY_EXISTS 183
#define INVALID_HANDLE ((uint64_t)-1)
#define WAIT_OBJECT_0 0u
#define WAIT_TIMEOUT_ 258u
#define WAIT_FAILED_ 0xFFFFFFFFu
#define INFINITE_ 0xFFFFFFFFu

static uint64_t f_stack(CPU *c, int i) {
    const uint64_t *p = (const uint64_t *)void_guest64_mapped(c->rsp + 8 + 8 * (uint64_t)i, 8);
    return p ? *p : 0;
}
static void f_error(uint32_t e) { wr_gs32(TEB64_LAST_ERROR, e); }

/* ---- paths ---- */
static char g_guest_root[260] = "c:/games/game";   /* lower case, forward slashes, no trailing slash */
static char g_guest_home[260] = "c:/users/player";
static char g_host_root[1024] = ".";
static char g_host_data[1024] = ".";
static char g_cwd[260] = "c:/games/game";           /* the guest's current directory, same form (case kept as set) */
static zm_mount *g_zip;                              /* the game played from a stored ZIP (PORT_MOUNT_GAME), or NULL */

static void norm_copy(char *out, size_t cap, const char *in, int lower) {
    size_t n = 0;
    for (; *in && n + 1 < cap; in++) {
        char ch = *in == '\\' ? '/' : *in;
        if (lower && ch >= 'A' && ch <= 'Z') ch = (char)(ch + 32);
        if (ch == '/' && n && out[n - 1] == '/') continue;
        out[n++] = ch;
    }
    while (n > 1 && out[n - 1] == '/') n--;
    out[n] = 0;
}
void void_files64_set_roots(const char *guest_root, const char *host_root, const char *guest_home, const char *host_data) {
    norm_copy(g_guest_root, sizeof g_guest_root, guest_root, 1);
    norm_copy(g_cwd, sizeof g_cwd, guest_root, 0);
    norm_copy(g_guest_home, sizeof g_guest_home, guest_home, 1);
    snprintf(g_host_root, sizeof g_host_root, "%s", host_root);
    snprintf(g_host_data, sizeof g_host_data, "%s", host_data);
    if (!g_zip) g_zip = zm_from_env("game");
    if (g_zip) {                                     /* the sidecar folder may not exist yet */
        char dir[1024];
        snprintf(dir, sizeof dir, "%s", g_host_root);
        for (char *p = dir + 1; ; p++) {
            if (*p && *p != '/') continue;
            char ch = *p; *p = 0;
            host_mkdir(dir);
            *p = ch;
            if (!ch) break;
        }
        fprintf(stderr, "[file] game archive: %zu files, the rest in %s\n", zm_count(g_zip), g_host_root);
    } else if (getenv("PORT_MOUNT_GAME") && *getenv("PORT_MOUNT_GAME")) {
        fprintf(stderr, "[file] game archive index %s unreadable or not this archive's\n", getenv("PORT_MOUNT_GAME"));
    }
}

/* Collapse "." and ".." components of a normalised absolute path ("c:/a/b/../c" -> "c:/a/c"); ".." stops at the drive. */
static void collapse(char *path) {
    char out[700]; size_t n = 0;
    const char *p = path;
    if (p[0] && p[1] == ':') { out[n++] = *p++; out[n++] = *p++; }
    while (*p) {
        while (*p == '/') p++;
        if (!*p) break;
        const char *e = p;
        while (*e && *e != '/') e++;
        size_t len = (size_t)(e - p);
        if (len == 1 && p[0] == '.') { /* skip */ }
        else if (len == 2 && p[0] == '.' && p[1] == '.') { while (n > 2 && out[n - 1] != '/') n--; if (n > 2) n--; }
        else if (n + len + 2 < sizeof out) { out[n++] = '/'; memcpy(out + n, p, len); n += len; }
        p = e;
    }
    if (n == 2) out[n++] = '/';
    out[n] = 0;
    strcpy(path, out);
}
static int under(const char *lpath, const char *root) {   /* lower-cased path under lower-cased root, on a boundary */
    size_t n = strlen(root);
    return !strncmp(lpath, root, n) && (lpath[n] == 0 || lpath[n] == '/');
}
/* Case-insensitive lookup of each component below `base` on a case-sensitive host. */
static void fold_into(char *host, size_t cap, const char *rest) {
    size_t n = strlen(host);
    while (*rest) {
        while (*rest == '/') rest++;
        if (!*rest) break;
        char comp[256]; size_t k = 0;
        while (*rest && *rest != '/' && k + 1 < sizeof comp) comp[k++] = *rest++;
        comp[k] = 0;
        char *cand = host + n;
        snprintf(cand, cap - n, "/%s", comp);
#ifndef _WIN32
        struct stat st;
        if (stat(host, &st)) {                               /* exact spelling missing: find a differently-cased one */
            host[n] = 0;
            DIR *d = opendir(host);
            host[n] = '/';
            if (d) {
                struct dirent *e;
                while ((e = readdir(d)) != NULL) {
                    if (strlen(e->d_name) != k) continue;
                    size_t i = 0;
                    for (; i < k; i++) {
                        char a = e->d_name[i], b = comp[i];
                        if (a >= 'A' && a <= 'Z') a = (char)(a + 32);
                        if (b >= 'A' && b <= 'Z') b = (char)(b + 32);
                        if (a != b) break;
                    }
                    if (i == k) { snprintf(cand, cap - n, "/%s", e->d_name); break; }
                }
                closedir(d);
            }
        }
#endif
        n += strlen(host + n);
    }
}
/* Guest path (any case, \ or /, absolute or relative to the guest cwd) to a host path; 0 when outside both roots. */
static int map_path(const char *guest, char *host, size_t cap) {
    char full[600];
    char tmp[600];
    norm_copy(tmp, sizeof tmp, guest, 0);
    if (tmp[0] && tmp[1] == ':') snprintf(full, sizeof full, "%s", tmp);
    else if (tmp[0] == '/') snprintf(full, sizeof full, "%c:%s", g_cwd[0], tmp);
    else snprintf(full, sizeof full, "%s/%s", g_cwd, tmp);
    collapse(full);
    char lower[600];
    norm_copy(lower, sizeof lower, full, 1);
    const char *rest;
    if (under(lower, g_guest_root)) { snprintf(host, cap, "%s", g_host_root); rest = full + strlen(g_guest_root); }
    else if (under(lower, g_guest_home)) { snprintf(host, cap, "%s", g_host_data); rest = full + strlen(g_guest_home); }
    else return 0;
    fold_into(host, cap, rest);
    return 1;
}
/* ---- the game archive ---- */
static int zip_any(const zm_entry *e, void *user) { (void)e; (void)user; return 1; }
/* A host path below the game's folder as the archive names it, or NULL. */
static const char *zip_relative(const char *host) {
    size_t n = strlen(g_host_root);
    if (!g_zip || strncmp(host, g_host_root, n) || (host[n] && host[n] != '/')) return NULL;
    return host + n;
}
/* 1: a stored file of the archive (*entry), 2: one of its directories (the game folder itself included), 0: neither.
 * Files the launcher unpacked into the folder (ZM_SIDECAR) are the folder's: absent if not there. */
static int zip_lookup(const char *host, const zm_entry **entry) {
    const char *rel = zip_relative(host);
    if (!rel) return 0;
    while (*rel == '/') rel++;
    if (!*rel) return 2;
    const zm_entry *e = zm_find(g_zip, rel);
    if (e) {
        if (e->flags & ZM_SIDECAR) return 0;
        if (entry) *entry = e;
        return 1;
    }
    return zm_list(g_zip, rel, zip_any, NULL) ? 2 : 0;
}
/* The folder's directories down to host_dir that only the archive has. */
static void zip_materialize(const char *host_dir) {
    char path[1500];
    size_t n = strlen(g_host_root);
    if (!zip_relative(host_dir) || snprintf(path, sizeof path, "%s", host_dir) >= (int)sizeof path) return;
    for (size_t i = n + 1; ; i++) {
        if (path[i] && path[i] != '/') continue;
        char ch = path[i]; path[i] = 0;
        host_mkdir(path);
        path[i] = ch;
        if (!ch) break;
    }
}
static void zip_materialize_parent(const char *host) {
    char dir[1500];
    snprintf(dir, sizeof dir, "%s", host);
    char *slash = strrchr(dir, '/');
    if (!slash) return;
    *slash = 0;
    struct stat st;
    if (stat(dir, &st) && zip_lookup(dir, NULL) == 2) zip_materialize(dir);
}
/* Up to n bytes of a stored entry from off, as many as there are. */
static size_t zip_read(const zm_entry *e, int64_t off, uint8_t *dst, size_t n) {
    size_t done = 0;
    while (done < n) {
        long long r = zm_pread(g_zip, e, dst + done, n - done, (uint64_t)off + done);
        if (r <= 0) break;
        done += (size_t)r;
    }
    return done;
}
/* A file only the archive has, about to be written: its bytes (unless it is truncated anyway) go to the folder
 * first. 0, or -1 when it could not be copied. */
static int zip_copy_up(const zm_entry *e, const char *host, int copy) {
    zip_materialize_parent(host);
    FILE *out = fopen(host, "wb");
    if (!out) return -1;
    uint8_t buf[65536];
    int bad = 0;
    for (uint64_t at = 0; copy && at < e->size && !bad;) {
        size_t want = e->size - at < sizeof buf ? (size_t)(e->size - at) : sizeof buf;
        size_t got = zip_read(e, (int64_t)at, buf, want);
        if (got != want || fwrite(buf, 1, got, out) != got) bad = 1;
        at += got;
    }
    if (fclose(out) || bad) { remove(host); return -1; }
    return 0;
}

/* A whole file by its guest path: the folder's (any case), else a stored one of the game archive. NULL if neither. */
uint8_t *void_files64_read(const char *guest, size_t *size) {
    char host[1500];
    *size = 0;
    if (!map_path(guest, host, sizeof host)) return NULL;
    uint8_t *data = NULL;
    FILE *f = fopen(host, "rb");
    if (f) {
        int64_t n = fseek64(f, 0, SEEK_END) == 0 ? (int64_t)ftell64(f) : -1;
        if (n >= 0 && fseek64(f, 0, SEEK_SET) == 0 && (data = (uint8_t *)malloc(n ? (size_t)n : 1)) &&
            fread(data, 1, (size_t)n, f) == (size_t)n) *size = (size_t)n;
        else { free(data); data = NULL; }
        fclose(f);
        return data;
    }
    const zm_entry *e = NULL;
    if (zip_lookup(host, &e) != 1) return NULL;
    if ((data = (uint8_t *)malloc(e->size ? (size_t)e->size : 1)) && zip_read(e, 0, data, (size_t)e->size) == e->size)
        *size = (size_t)e->size;
    else { free(data); data = NULL; }
    return data;
}

/* A folder above both roots ("C:", "C:\\Users"): it exists on Windows, though nothing below the roots is mapped here. */
static int above_roots(const char *guest) {
    char tmp[600], full[600], lower[600];
    norm_copy(tmp, sizeof tmp, guest, 0);
    if (tmp[0] && tmp[1] == ':') snprintf(full, sizeof full, "%s", tmp);
    else if (tmp[0] == '/') snprintf(full, sizeof full, "%c:%s", g_cwd[0], tmp);
    else snprintf(full, sizeof full, "%s/%s", g_cwd, tmp);
    collapse(full);
    norm_copy(lower, sizeof lower, full, 1);
    size_t n = strlen(lower);
    if (n && lower[n - 1] == '/') lower[--n] = 0;          /* "c:/" -> "c:" */
    const char *const roots[] = { g_guest_root, g_guest_home };
    for (int i = 0; i < 2; i++)
        if (!strncmp(roots[i], lower, n) && roots[i][n] == '/') return 1;
    return 0;
}
int void_files64_resolve(const char *guest, char *host, size_t cap) { return map_path(guest, host, cap); }
void void_files64_set_cwd(const char *guest_dir) { norm_copy(g_cwd, sizeof g_cwd, guest_dir, 0); }
static int path_ansi(uint64_t va, char *out, size_t cap) {
    for (size_t i = 0; i + 1 < cap; i++) {
        const char *p = (const char *)void_guest64_mapped(va + i, 1);
        if (!p) return 0;
        out[i] = *p;
        if (!*p) return 1;
    }
    return 0;
}
static int path_wide(uint64_t va, char *out, size_t cap) {  /* UTF-16 to UTF-8 (BMP and surrogate pairs) */
    size_t n = 0;
    for (size_t i = 0;; i++) {
        const uint16_t *p = (const uint16_t *)void_guest64_mapped(va + 2 * i, 2);
        if (!p) return 0;
        uint32_t u = *p;
        if (u >= 0xD800 && u < 0xDC00) {
            const uint16_t *q = (const uint16_t *)void_guest64_mapped(va + 2 * (i + 1), 2);
            if (q && *q >= 0xDC00 && *q < 0xE000) { u = 0x10000 + ((u - 0xD800) << 10) + (*q - 0xDC00); i++; }
        }
        if (!u) { out[n] = 0; return 1; }
        if (n + 5 >= cap) return 0;
        if (u < 0x80) out[n++] = (char)u;
        else if (u < 0x800) { out[n++] = (char)(0xC0 | (u >> 6)); out[n++] = (char)(0x80 | (u & 0x3F)); }
        else if (u < 0x10000) { out[n++] = (char)(0xE0 | (u >> 12)); out[n++] = (char)(0x80 | ((u >> 6) & 0x3F)); out[n++] = (char)(0x80 | (u & 0x3F)); }
        else { out[n++] = (char)(0xF0 | (u >> 18)); out[n++] = (char)(0x80 | ((u >> 12) & 0x3F)); out[n++] = (char)(0x80 | ((u >> 6) & 0x3F)); out[n++] = (char)(0x80 | (u & 0x3F)); }
    }
}

/* ---- handle table ---- */
enum { OBJ_NONE, OBJ_FILE, OBJ_EVENT, OBJ_MUTEX, OBJ_FIND, OBJ_MAP, OBJ_THREAD, OBJ_SEM };
typedef struct {
    int type;
    FILE *f;                    /* file: the stream writes go through (NULL for a file read from the game archive) */
    const zm_entry *zip;        /* file: a stored file of the game archive, read in place */
    int64_t pos;                /* file: the position, kept here so a seek costs no system call */
    uint8_t *rbuf;              /* file: read buffer holding bytes [rbuf_off, rbuf_off + rbuf_len) */
    int64_t rbuf_off;
    uint32_t rbuf_len;
    int dirty;                  /* file: the stream holds unflushed writes */
    int manual, signaled;       /* event */
    uint32_t owner_count;       /* mutex: recursion count of its owner */
    uint32_t owner_tid;         /* mutex: the owning thread, 0 when free */
    int32_t sem_count, sem_max; /* semaphore */
    struct void_hthread *thr;   /* thread */
    char **names;               /* find: matching entry names, in directory order */
    int nnames, next;
    uint64_t map_file;          /* mapping: the file handle it views (kept open by the guest) */
    uint64_t map_size;
    char dir[1024];             /* find: the host folder they are in */
} obj_t;
#define MAX_OBJ 1024
#define OBJ_BASE 0x100u
static obj_t g_obj[MAX_OBJ];

static uint64_t obj_new(int type, FILE *f) {
    for (int i = 0; i < MAX_OBJ; i++)
        if (g_obj[i].type == OBJ_NONE) {
            memset(&g_obj[i], 0, sizeof g_obj[i]);
            g_obj[i].type = type; g_obj[i].f = f;
            return OBJ_BASE + 4ull * (uint64_t)i;
        }
    f_error(4);                                              /* ERROR_TOO_MANY_OPEN_FILES */
    return 0;
}
static obj_t *obj_get(uint64_t h) {
    if (h < OBJ_BASE || (h - OBJ_BASE) % 4) return NULL;
    uint64_t i = (h - OBJ_BASE) / 4;
    return i < MAX_OBJ && g_obj[i].type ? &g_obj[i] : NULL;
}
static int is_stdh(uint64_t h) { return h == 0x10 || h == 0x14 || h == 0x18; }

/* File positions live in obj_t, not in the stream. Games read in small pieces between seeks; through stdio each
 * seek drops the stream's buffer, so a seek and a small read cost two or three system calls, a large share of the
 * loading time. Reads go through a buffer of our own filled with pread(), seeks only change `pos`, and a write
 * positions the stream explicitly and drops the read buffer. */
#define RBUF_SIZE (128u << 10)
static void file_sync(obj_t *o) { if (o->dirty) { fflush(o->f); o->dirty = 0; } }
static int64_t file_size(obj_t *o) {
    if (o->zip) return (int64_t)o->zip->size;
    file_sync(o);
#ifdef _WIN32
    struct _stati64 st;
    return _fstati64(_fileno(o->f), &st) ? -1 : (int64_t)st.st_size;
#else
    struct stat st;
    return fstat(fileno(o->f), &st) ? -1 : (int64_t)st.st_size;
#endif
}
static size_t file_pread(obj_t *o, int64_t off, uint8_t *dst, size_t n) {
    if (o->zip) return zip_read(o->zip, off, dst, n);
    file_sync(o);
#ifdef _WIN32
    if (fseek64(o->f, off, SEEK_SET)) return 0;
    return fread(dst, 1, n, o->f);
#else
    size_t done = 0;
    while (done < n) {
        ssize_t r = pread(fileno(o->f), dst + done, n - done, (off_t)(off + (int64_t)done));
        if (r <= 0) { if (r < 0 && errno == EINTR) continue; break; }
        done += (size_t)r;
    }
    return done;
#endif
}
/* A large read goes straight into guest memory without the host lock, so a thread streaming data does not hold up
 * every other thread's shims for the length of the read. The handle stays valid: closing a handle another thread is
 * reading from is a bug on Windows too. */
static size_t file_pread_unlocked(obj_t *o, int64_t off, uint8_t *dst, size_t n) {
#ifndef _WIN32
    if (o->zip) {
        int depth = void_host64_unlock_all();
        size_t done = zip_read(o->zip, off, dst, n);
        void_host64_relock(depth);
        return done;
    }
#endif
#ifdef _WIN32
    return file_pread(o, off, dst, n);
#else
    file_sync(o);
    int fd = fileno(o->f), depth = void_host64_unlock_all();
    size_t done = 0;
    while (done < n) {
        ssize_t r = pread(fd, dst + done, n - done, (off_t)(off + (int64_t)done));
        if (r <= 0) { if (r < 0 && errno == EINTR) continue; break; }
        done += (size_t)r;
    }
    void_host64_relock(depth);
    return done;
#endif
}
static size_t file_read(obj_t *o, uint8_t *dst, size_t n) {
    size_t done = 0;
    while (done < n) {
        int64_t at = o->pos;
        if (o->rbuf && at >= o->rbuf_off && at < o->rbuf_off + (int64_t)o->rbuf_len) {
            size_t k = (size_t)(o->rbuf_off + (int64_t)o->rbuf_len - at);
            if (k > n - done) k = n - done;
            memcpy(dst + done, o->rbuf + (at - o->rbuf_off), k);
            o->pos += (int64_t)k; done += k;
            continue;
        }
        if (n - done >= RBUF_SIZE || (!o->rbuf && !(o->rbuf = (uint8_t *)malloc(RBUF_SIZE)))) {   /* large: straight in */
            size_t r = file_pread_unlocked(o, at, dst + done, n - done);
            o->pos += (int64_t)r; done += r;
            break;
        }
        o->rbuf_off = at;
        o->rbuf_len = (uint32_t)file_pread(o, at, o->rbuf, RBUF_SIZE);
        if (!o->rbuf_len) break;                                     /* end of file */
    }
    return done;
}
static size_t file_write(obj_t *o, const void *src, size_t n) {
    if (!o->f) return 0;                                   /* opened from the archive without write access */
    o->rbuf_len = 0;
    if (fseek64(o->f, o->pos, SEEK_SET)) return 0;
    size_t w = fwrite(src, 1, n, o->f);
    o->pos += (int64_t)w;
    o->dirty = 1;
    return w;
}
/* SetFilePointer: the new position from a distance and a method (0 begin, 1 current, 2 end), or -1. */
static int64_t file_seek(obj_t *o, int64_t dist, uint64_t method) {
    int64_t base = method == 0 ? 0 : method == 1 ? o->pos : file_size(o);
    if (base < 0 || base + dist < 0) return -1;
    o->pos = base + dist;
    return o->pos;
}

static void f_CloseHandle(CPU *c) {
    if (is_stdh(A0(c))) { c->rax = 1; return; }
    obj_t *o = obj_get(A0(c));
    if (!o) { f_error(ERR_INVALID_HANDLE_); c->rax = 0; return; }
    if (o->f) fclose(o->f);
    free(o->rbuf);
    for (int i = 0; i < o->nnames; i++) free(o->names[i]);
    free(o->names);
    o->type = OBJ_NONE;
    c->rax = 1;
}
static void f_GetFileType(CPU *c) {                          /* 1 disk, 3 pipe (the std handles), 0 unknown */
    if (is_stdh(A0(c))) { c->rax = 3; return; }
    obj_t *o = obj_get(A0(c));
    if (o && o->type == OBJ_FILE) { c->rax = 1; return; }
    f_error(ERR_INVALID_HANDLE_);
    c->rax = 0;
}
static void f_WriteFile(CPU *c) {
    uint64_t h = A0(c), buf = A1(c), n = (uint32_t)A2(c), written = A3(c);
    FILE *out = h == 0x14 ? stdout : h == 0x18 ? stderr : NULL;
    obj_t *o = out ? NULL : obj_get(h);
    if (!out && !(o && o->type == OBJ_FILE)) { f_error(ERR_INVALID_HANDLE_); c->rax = 0; return; }
    const void *p = n ? void_guest64_mapped(buf, n) : (const void *)"";
    if (!p) { f_error(ERR_INVALID_PARAM); c->rax = 0; return; }
    size_t w = out ? fwrite(p, 1, (size_t)n, out) : file_write(o, p, (size_t)n);
    uint32_t *wp = written ? (uint32_t *)void_guest64_mapped(written, 4) : NULL;
    if (wp) *wp = (uint32_t)w;
    c->rax = w == n;
    if (w != n) f_error(112);                                /* ERROR_DISK_FULL */
}
static void f_ReadFile(CPU *c) {
    uint64_t h = A0(c), buf = A1(c), n = (uint32_t)A2(c), got = A3(c);
    obj_t *o = obj_get(h);
    if (!o || o->type != OBJ_FILE) { f_error(ERR_INVALID_HANDLE_); c->rax = 0; return; }
    void *p = n ? void_guest64_mapped(buf, n) : (void *)"";
    if (!p) { f_error(ERR_INVALID_PARAM); c->rax = 0; return; }
    size_t r = n ? file_read(o, (uint8_t *)p, (size_t)n) : 0;
    uint32_t *gp = got ? (uint32_t *)void_guest64_mapped(got, 4) : NULL;
    if (gp) *gp = (uint32_t)r;
    c->rax = 1;                                              /* a short read at the end is success with fewer bytes */
}
static void f_FlushFileBuffers(CPU *c) {
    if (is_stdh(A0(c))) { fflush(NULL); c->rax = 1; return; }
    obj_t *o = obj_get(A0(c));
    if (!o || o->type != OBJ_FILE) { f_error(ERR_INVALID_HANDLE_); c->rax = 0; return; }
    file_sync(o);
    c->rax = 1;
}
static void f_SetFilePointerEx(CPU *c) {                     /* h, distance (signed 64), new position out, method */
    obj_t *o = obj_get(A0(c));
    if (!o || o->type != OBJ_FILE || A3(c) > 2) { f_error(o ? ERR_INVALID_PARAM : ERR_INVALID_HANDLE_); c->rax = 0; return; }
    int64_t pos = file_seek(o, (int64_t)A1(c), A3(c));
    if (pos < 0) { f_error(131); c->rax = 0; return; }                  /* ERROR_NEGATIVE_SEEK */
    int64_t *np = A2(c) ? (int64_t *)void_guest64_mapped(A2(c), 8) : NULL;
    if (np) *np = pos;
    c->rax = 1;
}
static void f_SetFilePointer(CPU *c) {                       /* h, low (signed 32), high pointer or NULL, method */
    obj_t *o = obj_get(A0(c));
    if (!o || o->type != OBJ_FILE || A3(c) > 2) { f_error(o ? ERR_INVALID_PARAM : ERR_INVALID_HANDLE_); c->rax = 0xFFFFFFFFu; return; }
    int32_t *hi = A2(c) ? (int32_t *)void_guest64_mapped(A2(c), 4) : NULL;
    int64_t dist = hi ? (int64_t)((uint64_t)(uint32_t)*hi << 32 | (uint32_t)A1(c)) : (int64_t)(int32_t)A1(c);
    int64_t pos = file_seek(o, dist, A3(c));
    if (pos < 0) { f_error(131); c->rax = 0xFFFFFFFFu; return; }
    if (hi) *hi = (int32_t)(pos >> 32);
    c->rax = (uint32_t)pos;
}
static void f_GetFileSizeEx(CPU *c) {
    obj_t *o = obj_get(A0(c));
    int64_t *sz = (int64_t *)void_guest64_mapped(A1(c), 8);
    if (!o || o->type != OBJ_FILE || !sz) { f_error(o ? ERR_INVALID_PARAM : ERR_INVALID_HANDLE_); c->rax = 0; return; }
    *sz = file_size(o);
    c->rax = *sz >= 0;
}
static void f_SetEndOfFile(CPU *c) {
    obj_t *o = obj_get(A0(c));
    if (!o || o->type != OBJ_FILE) { f_error(ERR_INVALID_HANDLE_); c->rax = 0; return; }
    if (!o->f) { f_error(ERR_ACCESS_DENIED); c->rax = 0; return; }
    file_sync(o);
    o->rbuf_len = 0;
#ifdef _WIN32
    extern int _chsize_s(int, long long);
    c->rax = _chsize_s(_fileno(o->f), o->pos) == 0;
#else
    c->rax = ftruncate(fileno(o->f), (off_t)o->pos) == 0;
#endif
}
static void f_GetFileTime(CPU *c) {                          /* creation, access, write: all report the same moment */
    obj_t *o = obj_get(A0(c));
    if (!o || o->type != OBJ_FILE) { f_error(ERR_INVALID_HANDLE_); c->rax = 0; return; }
    uint64_t ft = ((uint64_t)time(NULL) + 11644473600ull) * 10000000ull;
    for (int i = 1; i <= 3; i++) { uint64_t *p = A0(c) && (i == 1 ? A1(c) : i == 2 ? A2(c) : A3(c)) ? (uint64_t *)void_guest64_mapped(i == 1 ? A1(c) : i == 2 ? A2(c) : A3(c), 8) : NULL; if (p) *p = ft; }
    c->rax = 1;
}
static void f_SetFileTime(CPU *c) { c->rax = obj_get(A0(c)) != NULL; }

static int exists(const char *host) { struct stat st; return stat(host, &st) == 0 || zip_lookup(host, NULL) != 0; }
static int is_dir(const char *host) {
    struct stat st;
    return stat(host, &st) == 0 ? (st.st_mode & S_IFDIR) != 0 : zip_lookup(host, NULL) == 2;
}

static uint64_t create_file_impl(const char *guest, uint32_t access, uint32_t disp);
/* Debug switch: HOST64_NO_BINK=1 makes Bink movies "not found", so a game takes the path it has for a missing movie. */
static int is_bink_movie(const char *path) {
    size_t n = strlen(path);
    return n > 4 && (path[n - 4] == '.') && (path[n - 3] | 32) == 'b' && (path[n - 2] | 32) == 'i' && (path[n - 1] | 32) == 'k';
}
/* The launcher's "Skip the opening videos" (PORT_SKIP_INTRO "1"): the files the game names in port_game.h
 * (PORT_HOST64_INTRO_FILES, leaf names separated by '|', such as a startup movie or the list of them) are reported
 * missing when opened to read, so the game takes the path it has for a missing movie. Without the macro, or with
 * the switch off, nothing is hidden. */
#ifndef PORT_HOST64_INTRO_FILES
#define PORT_HOST64_INTRO_FILES ""
#endif
static int intro_file(const char *path) {
    const char *skip = getenv("PORT_SKIP_INTRO");
    if (!skip || strcmp(skip, "1") || !PORT_HOST64_INTRO_FILES[0]) return 0;
    const char *leaf = path;
    for (const char *p = path; *p; p++) if (*p == '\\' || *p == '/') leaf = p + 1;
    size_t n = strlen(leaf);
    for (const char *item = PORT_HOST64_INTRO_FILES; *item; ) {
        const char *end = strchr(item, '|');
        size_t len = end ? (size_t)(end - item) : strlen(item);
        if (len == n) {
            size_t i = 0;
            while (i < n && tolower((unsigned char)leaf[i]) == tolower((unsigned char)item[i])) i++;
            if (i == n) return 1;
        }
        if (!end) break;
        item = end + 1;
    }
    return 0;
}
static uint64_t create_file(const char *guest, uint32_t access, uint32_t disp) {
    if (disp == 3 && !(access & 0x40000000u) && intro_file(guest)) {     /* OPEN_EXISTING, no GENERIC_WRITE */
        f_error(ERR_FILE_NOT_FOUND);
        if (getenv("HOST64_TRACE_FILES")) fprintf(stderr, "[file] open %s -> hidden (PORT_SKIP_INTRO)\n", guest);
        return INVALID_HANDLE;
    }
    if (is_bink_movie(guest) && getenv("HOST64_NO_BINK")) {
        f_error(ERR_FILE_NOT_FOUND);
        if (getenv("HOST64_TRACE_FILES")) fprintf(stderr, "[file] open %s -> hidden (HOST64_NO_BINK)\n", guest);
        return INVALID_HANDLE;
    }
    uint64_t h = create_file_impl(guest, access, disp);
    if (getenv("HOST64_TRACE_FILES")) fprintf(stderr, "[file] open %s access %x disp %u -> %s\n", guest, access, disp, h == INVALID_HANDLE ? "FAILED" : "ok");
    return h;
}
static uint64_t create_file_impl(const char *guest, uint32_t access, uint32_t disp) {
    char host[1500];
    if (!map_path(guest, host, sizeof host)) { f_error(3); return INVALID_HANDLE; }   /* ERROR_PATH_NOT_FOUND */
    int writes = (access & 0x40000000u) != 0;
    int there = exists(host);
    if (there && is_dir(host)) { f_error(ERR_ACCESS_DENIED); return INVALID_HANDLE; }
    struct stat st;
    const zm_entry *archived = NULL;
    if (there && stat(host, &st) && zip_lookup(host, &archived) == 1) {      /* only the archive has it */
        if (!writes && (disp == 3 || disp == 4)) {                           /* read in place */
            uint64_t h = obj_new(OBJ_FILE, NULL);
            if (h) { obj_get(h)->zip = archived; if (disp == 4) f_error(ERR_ALREADY_EXISTS); }
            return h ? h : INVALID_HANDLE;
        }
        if (disp != 1 && zip_copy_up(archived, host, disp == 3 || disp == 4)) { f_error(ERR_ACCESS_DENIED); return INVALID_HANDLE; }
    }
    if (!there || disp == 2 || disp == 5) zip_materialize_parent(host);
    const char *mode;
    switch (disp) {
    case 1: if (there) { f_error(ERR_FILE_EXISTS); return INVALID_HANDLE; } mode = "w+b"; break;           /* CREATE_NEW */
    case 2: mode = "w+b"; if (there) f_error(ERR_ALREADY_EXISTS); break;                                   /* CREATE_ALWAYS */
    case 3: if (!there) { f_error(ERR_FILE_NOT_FOUND); return INVALID_HANDLE; } mode = writes ? "r+b" : "rb"; break;
    case 4: mode = there ? (writes ? "r+b" : "rb") : "w+b"; if (there) f_error(ERR_ALREADY_EXISTS); break; /* OPEN_ALWAYS */
    case 5: if (!there) { f_error(ERR_FILE_NOT_FOUND); return INVALID_HANDLE; } mode = "w+b"; break;       /* TRUNCATE_EXISTING */
    default: f_error(ERR_INVALID_PARAM); return INVALID_HANDLE;
    }
    FILE *f = fopen(host, mode);
    if (!f) { f_error(there ? ERR_ACCESS_DENIED : 3); return INVALID_HANDLE; }
    uint64_t h = obj_new(OBJ_FILE, f);
    if (!h) { fclose(f); return INVALID_HANDLE; }
    return h;
}
static void f_CreateFileW(CPU *c) {                          /* name, access, share, security, disposition(4), flags, template */
    char g[600];
    if (!path_wide(A0(c), g, sizeof g)) { f_error(ERR_INVALID_PARAM); c->rax = INVALID_HANDLE; return; }
    c->rax = create_file(g, (uint32_t)A1(c), (uint32_t)FSTK(c, 4));
}
static void f_CreateFileA(CPU *c) {
    char g[600];
    if (!path_ansi(A0(c), g, sizeof g)) { f_error(ERR_INVALID_PARAM); c->rax = INVALID_HANDLE; return; }
    c->rax = create_file(g, (uint32_t)A1(c), (uint32_t)FSTK(c, 4));
}

static void f_GetFileInformationByHandle(CPU *c) {           /* BY_HANDLE_FILE_INFORMATION, 52 bytes */
    obj_t *o = obj_get(A0(c));
    uint8_t *p = (uint8_t *)void_guest64_mapped(A1(c), 52);
    if (!o || o->type != OBJ_FILE || !p) { f_error(o ? ERR_INVALID_PARAM : ERR_INVALID_HANDLE_); c->rax = 0; return; }
    uint64_t size = (uint64_t)file_size(o);
    memset(p, 0, 52);
    uint32_t attr = 0x80, links = 1, hi = (uint32_t)(size >> 32), lo = (uint32_t)size;
    uint64_t ft = ((uint64_t)time(NULL) + 11644473600ull) * 10000000ull;
    memcpy(p, &attr, 4); memcpy(p + 4, &ft, 8); memcpy(p + 12, &ft, 8); memcpy(p + 20, &ft, 8);
    memcpy(p + 32, &hi, 4); memcpy(p + 36, &lo, 4); memcpy(p + 40, &links, 4);
    c->rax = 1;
}

/* A file mapping is a read-only copy: the view is guest memory filled from the file when it is mapped. */
static void f_CreateFileMappingA(CPU *c) {                   /* file, security, protect, size high, size low(stack 4), name */
    obj_t *f = obj_get(A0(c));
    if (!f || f->type != OBJ_FILE) { f_error(ERR_INVALID_HANDLE_); c->rax = 0; return; }
    uint64_t size = (uint64_t)file_size(f);
    uint64_t want = ((uint64_t)(uint32_t)A3(c) << 32) | (uint32_t)FSTK(c, 4);
    uint64_t h = obj_new(OBJ_MAP, NULL);
    if (!h) { c->rax = 0; return; }
    obj_t *m = obj_get(h);
    m->map_file = A0(c); m->map_size = want ? want : size;
    c->rax = h;
}
static void f_MapViewOfFile(CPU *c) {                        /* mapping, access, offset high, offset low, bytes (stack 4) */
    obj_t *m = obj_get(A0(c));
    if (!m || m->type != OBJ_MAP) { f_error(ERR_INVALID_HANDLE_); c->rax = 0; return; }
    obj_t *f = obj_get(m->map_file);
    uint64_t off = ((uint64_t)(uint32_t)A2(c) << 32) | (uint32_t)A3(c), bytes = FSTK(c, 4);
    if (!f || f->type != OBJ_FILE || off > m->map_size) { f_error(ERR_INVALID_PARAM); c->rax = 0; return; }
    if (!bytes || off + bytes > m->map_size) bytes = m->map_size - off;
    uint64_t va = void_vm64_alloc(bytes ? bytes : 1, 0x10000, VOID64_PROT_READ | VOID64_PROT_WRITE);
    uint8_t *dst = va ? (uint8_t *)void_guest64_mapped(va, bytes ? bytes : 1) : NULL;
    if (!dst) { f_error(8); c->rax = 0; return; }
    if (bytes) file_pread(f, (int64_t)off, dst, (size_t)bytes);
    c->rax = va;
}
static void f_UnmapViewOfFile(CPU *c) { c->rax = void_vm64_free(A0(c)) == 0; if (!c->rax) f_error(ERR_INVALID_PARAM); }

/* ---- file system queries and changes ---- */
static void f_GetFileAttributesA(CPU *c) {
    char g[600], host[1500];
    if (!path_ansi(A0(c), g, sizeof g)) { f_error(ERR_FILE_NOT_FOUND); c->rax = 0xFFFFFFFFu; return; }
    if (above_roots(g)) { c->rax = 0x10u; return; }          /* FILE_ATTRIBUTE_DIRECTORY */
    if (!map_path(g, host, sizeof host) || !exists(host) || (intro_file(g) && !is_dir(host))) { f_error(ERR_FILE_NOT_FOUND); c->rax = 0xFFFFFFFFu; return; }
    c->rax = is_dir(host) ? 0x10u : 0x80u;
}
static void f_SetFileAttributesA(CPU *c) { c->rax = 1; }
static void f_CreateDirectory(CPU *c, int wide) {
    char g[600], host[1500];
    if (!(wide ? path_wide(A0(c), g, sizeof g) : path_ansi(A0(c), g, sizeof g))) { f_error(3); c->rax = 0; return; }
    if (above_roots(g)) { f_error(ERR_ALREADY_EXISTS); c->rax = 0; return; }
    if (!map_path(g, host, sizeof host)) { f_error(3); c->rax = 0; return; }
    if (exists(host)) { f_error(ERR_ALREADY_EXISTS); c->rax = 0; return; }
    zip_materialize_parent(host);
    if (host_mkdir(host)) { f_error(3); c->rax = 0; return; }
    c->rax = 1;
}
static void f_CreateDirectoryA(CPU *c) { f_CreateDirectory(c, 0); }
static void f_CreateDirectoryW(CPU *c) { f_CreateDirectory(c, 1); }
static void f_DeleteFileA(CPU *c) {
    char g[600], host[1500];
    if (!path_ansi(A0(c), g, sizeof g) || !map_path(g, host, sizeof host) || !exists(host) || is_dir(host)) { f_error(ERR_FILE_NOT_FOUND); c->rax = 0; return; }
    c->rax = remove(host) == 0;
    if (!c->rax) f_error(ERR_ACCESS_DENIED);
}
static void f_RemoveDirectoryA(CPU *c) {
    char g[600], host[1500];
    if (!path_ansi(A0(c), g, sizeof g) || !map_path(g, host, sizeof host) || !is_dir(host)) { f_error(ERR_FILE_NOT_FOUND); c->rax = 0; return; }
    c->rax = remove(host) == 0;
    if (!c->rax) f_error(145);                               /* ERROR_DIR_NOT_EMPTY */
}
static void f_MoveFileExA(CPU *c) {
    char a[600], b[600], ha[1500], hb[1500];
    if (!path_ansi(A0(c), a, sizeof a) || !path_ansi(A1(c), b, sizeof b) || !map_path(a, ha, sizeof ha) || !map_path(b, hb, sizeof hb) || !exists(ha)) { f_error(ERR_FILE_NOT_FOUND); c->rax = 0; return; }
    if (exists(hb)) { if (!(A2(c) & 1)) { f_error(ERR_ALREADY_EXISTS); c->rax = 0; return; } remove(hb); }   /* MOVEFILE_REPLACE_EXISTING */
    c->rax = rename(ha, hb) == 0;
    if (!c->rax) f_error(ERR_ACCESS_DENIED);
}
static void f_CopyFileA(CPU *c) {
    char a[600], b[600], ha[1500], hb[1500];
    if (!path_ansi(A0(c), a, sizeof a) || !path_ansi(A1(c), b, sizeof b) || !map_path(a, ha, sizeof ha) || !map_path(b, hb, sizeof hb) || !exists(ha)) { f_error(ERR_FILE_NOT_FOUND); c->rax = 0; return; }
    if ((uint32_t)A2(c) && exists(hb)) { f_error(ERR_FILE_EXISTS); c->rax = 0; return; }   /* bFailIfExists */
    const zm_entry *archived = NULL;
    struct stat st;
    if (stat(ha, &st) && zip_lookup(ha, &archived) == 1) {
        c->rax = zip_copy_up(archived, hb, 1) == 0;
        if (!c->rax) f_error(ERR_ACCESS_DENIED);
        return;
    }
    zip_materialize_parent(hb);
    FILE *in = fopen(ha, "rb"), *out = in ? fopen(hb, "wb") : NULL;
    if (!in || !out) { if (in) fclose(in); f_error(ERR_ACCESS_DENIED); c->rax = 0; return; }
    char buf[8192]; size_t n;
    while ((n = fread(buf, 1, sizeof buf, in)) > 0) fwrite(buf, 1, n, out);
    fclose(in); fclose(out);
    c->rax = 1;
}
static void to_guest_cwd(char *out, size_t cap) {            /* the cwd with backslashes, as Windows reports it */
    size_t i = 0;
    for (; g_cwd[i] && i + 1 < cap; i++) out[i] = g_cwd[i] == '/' ? '\\' : g_cwd[i];
    out[i] = 0;
}
static void f_GetCurrentDirectoryA(CPU *c) {
    char d[300]; to_guest_cwd(d, sizeof d);
    size_t n = strlen(d), cap = (uint32_t)A0(c);
    if (cap <= n) { c->rax = n + 1; return; }                /* too small: the size needed including the terminator */
    char *o = (char *)void_guest64_mapped(A1(c), n + 1);
    if (!o) { f_error(ERR_INVALID_PARAM); c->rax = 0; return; }
    memcpy(o, d, n + 1);
    c->rax = n;
}
static void f_GetCurrentDirectoryW(CPU *c) {
    char d[300]; to_guest_cwd(d, sizeof d);
    size_t n = strlen(d), cap = (uint32_t)A0(c);
    if (cap <= n) { c->rax = n + 1; return; }
    uint16_t *o = (uint16_t *)void_guest64_mapped(A1(c), 2 * (n + 1));
    if (!o) { f_error(ERR_INVALID_PARAM); c->rax = 0; return; }
    for (size_t i = 0; i <= n; i++) o[i] = (uint8_t)d[i];
    c->rax = n;
}
static void f_SetCurrentDirectoryA(CPU *c) {
    char g[600], host[1500];
    if (!path_ansi(A0(c), g, sizeof g) || !map_path(g, host, sizeof host) || !is_dir(host)) { f_error(3); c->rax = 0; return; }
    char tmp[600], full[600];
    norm_copy(tmp, sizeof tmp, g, 0);
    if (tmp[0] && tmp[1] == ':') snprintf(full, sizeof full, "%s", tmp);
    else snprintf(full, sizeof full, "%s/%s", g_cwd, tmp);
    norm_copy(g_cwd, sizeof g_cwd, full, 0);
    c->rax = 1;
}
static void f_GetFullPathNameW(CPU *c) {                     /* name, size, buffer, file part out */
    char g[600];
    if (!path_wide(A0(c), g, sizeof g)) { f_error(ERR_INVALID_PARAM); c->rax = 0; return; }
    char tmp[600], full[900];
    norm_copy(tmp, sizeof tmp, g, 0);
    if (tmp[0] && tmp[1] == ':') snprintf(full, sizeof full, "%s", tmp);
    else snprintf(full, sizeof full, "%s/%s", g_cwd, tmp);
    for (char *p = full; *p; p++) if (*p == '/') *p = '\\';
    size_t n = strlen(full), cap = (uint32_t)A1(c);
    if (cap <= n) { c->rax = n + 1; return; }
    uint16_t *o = (uint16_t *)void_guest64_mapped(A2(c), 2 * (n + 1));
    if (!o) { f_error(ERR_INVALID_PARAM); c->rax = 0; return; }
    size_t last = 0;
    for (size_t i = 0; i <= n; i++) { o[i] = (uint8_t)full[i]; if (full[i] == '\\') last = i + 1; }
    uint64_t *fp = A3(c) ? (uint64_t *)void_guest64_mapped(A3(c), 8) : NULL;
    if (fp) *fp = A2(c) + 2 * last;
    c->rax = n;
}
static void f_GetDriveTypeW(CPU *c) { c->rax = 3; }          /* DRIVE_FIXED */

/* ---- FindFirstFile / FindNextFile / FindClose: the matching names are listed when the search starts ---- */
static int wild(const char *pat, const char *name) {         /* * and ?, ignoring case */
    for (; *pat; pat++, name++) {
        if (*pat == '*') { while (pat[1] == '*') pat++; for (const char *n = name;; n++) { if (wild(pat + 1, n)) return 1; if (!*n) return 0; } }
        char a = *pat, b = *name;
        if (!b) return 0;
        if (a >= 'A' && a <= 'Z') a = (char)(a + 32);
        if (b >= 'A' && b <= 'Z') b = (char)(b + 32);
        if (a != '?' && a != b) return 0;
    }
    return !*name;
}
static char *dup_str(const char *x) { size_t n = strlen(x) + 1; char *r = (char *)malloc(n); if (r) memcpy(r, x, n); return r; }
typedef struct { const char *pat; char ***v; int *n, *cap; size_t skip; } zip_children_t;
static int has_name(char **v, int n, const char *name, size_t len) {
    for (int i = 0; i < n; i++) {
        if (strlen(v[i]) != len) continue;
        size_t k = 0;
        while (k < len && tolower((unsigned char)v[i][k]) == tolower((unsigned char)name[k])) k++;
        if (k == len) return 1;
    }
    return 0;
}
/* Each entry below the folder gives the name of its first component there: a file or a directory of the folder. */
static int zip_child(const zm_entry *e, void *user) {
    zip_children_t *z = (zip_children_t *)user;
    if ((e->flags & ZM_SIDECAR) || e->length <= z->skip) return 0;
    const char *name = e->path + z->skip;
    size_t len = 0, rest = e->length - z->skip;
    while (len < rest && name[len] != '/') len++;
    char buf[300];
    if (!len || len >= sizeof buf) return 0;
    memcpy(buf, name, len); buf[len] = 0;
    if (!wild(z->pat, buf) || has_name(*z->v, *z->n, buf, len)) return 0;
    if (*z->n == *z->cap) { *z->cap = *z->cap ? *z->cap * 2 : 64; *z->v = (char **)realloc(*z->v, (size_t)*z->cap * sizeof **z->v); }
    (*z->v)[(*z->n)++] = dup_str(buf);
    return 0;
}
/* The archive's names in a folder of the game, after the folder's own (which win). */
static void zip_list(const char *host, const char *pat, char ***v, int *n, int *cap) {
    const char *rel = zip_relative(host);
    if (!rel) return;
    while (*rel == '/') rel++;
    zip_children_t z = { pat, v, n, cap, *rel ? strlen(rel) + 1 : 0 };
    zm_list(g_zip, rel, zip_child, &z);
}
static int list_dir(const char *host, const char *pat, char ***out, int *count) {
    char **v = NULL; int n = 0, cap = 0;
    struct stat dst;
    if (zip_relative(host) && stat(host, &dst)) {         /* a directory only the archive has */
        if (wild(pat, ".")) { cap = 64; v = (char **)malloc((size_t)cap * sizeof *v); v[n++] = dup_str("."); v[n++] = dup_str(".."); }
        zip_list(host, pat, &v, &n, &cap);
        *out = v; *count = n;
        return 1;
    }
#ifdef _WIN32
    struct _finddata_t fd; char glob[1100];
    snprintf(glob, sizeof glob, "%s/*", host);
    intptr_t h = _findfirst(glob, &fd);
    if (h == -1) return 0;
    do {
        if (!wild(pat, fd.name)) continue;
        if (n == cap) { cap = cap ? cap * 2 : 64; v = (char **)realloc(v, (size_t)cap * sizeof *v); }
        v[n++] = dup_str(fd.name);
    } while (_findnext(h, &fd) == 0);
    _findclose(h);
#else
    DIR *d = opendir(host);
    if (!d) return 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (!wild(pat, e->d_name)) continue;
        if (n == cap) { cap = cap ? cap * 2 : 64; v = (char **)realloc(v, (size_t)cap * sizeof *v); }
        v[n++] = dup_str(e->d_name);
    }
    closedir(d);
#endif
    zip_list(host, pat, &v, &n, &cap);
    *out = v; *count = n;
    return 1;
}
static void fill_find(const obj_t *o, uint64_t dst, int wide) {
    const char *name = o->names[o->next - 1];
    uint8_t *p = (uint8_t *)void_guest64_mapped(dst, wide ? 592 : 320);
    if (!p) return;
    memset(p, 0, wide ? 592 : 320);
    char full[1500]; struct stat st;
    snprintf(full, sizeof full, "%s/%s", o->dir, name);
    uint32_t attr = 0x80; uint64_t size = 0, ft = ((uint64_t)time(NULL) + 11644473600ull) * 10000000ull;
    if (!strcmp(name, ".") || !strcmp(name, "..")) attr = 0x10;
    else if (!stat(full, &st)) {
        if (st.st_mode & S_IFDIR) attr = 0x10; else size = (uint64_t)st.st_size;
        ft = ((uint64_t)st.st_mtime + 11644473600ull) * 10000000ull;
    } else {
        const zm_entry *e = NULL;
        int z = zip_lookup(full, &e);
        if (z == 2) attr = 0x10;
        else if (z == 1) {
            size = e->size;
            if (e->time) ft = (e->time / 1000u + 11644473600ull) * 10000000ull + (e->time % 1000u) * 10000u;
        }
    }
    uint32_t hi = (uint32_t)(size >> 32), lo = (uint32_t)size;
    memcpy(p, &attr, 4); memcpy(p + 4, &ft, 8); memcpy(p + 12, &ft, 8); memcpy(p + 20, &ft, 8);
    memcpy(p + 28, &hi, 4); memcpy(p + 32, &lo, 4);
    size_t n = strlen(name); if (n > 259) n = 259;
    for (size_t i = 0; i < n; i++) { if (wide) p[44 + 2 * i] = (uint8_t)name[i]; else p[44 + i] = (uint8_t)name[i]; }   /* names are taken as Latin-1 */
}
static void find_first(CPU *c, int wide) {                   /* pattern, data (FindFirstFileEx: same slots) */
    char g[600], host[1500];
    if (!(wide ? path_wide(A0(c), g, sizeof g) : path_ansi(A0(c), g, sizeof g))) { f_error(ERR_INVALID_PARAM); c->rax = INVALID_HANDLE; return; }
    char tmp[600]; norm_copy(tmp, sizeof tmp, g, 0);
    char *slash = strrchr(tmp, '/');
    char dirpart[600], pat[300];
    if (slash) { *slash = 0; snprintf(pat, sizeof pat, "%s", slash + 1); snprintf(dirpart, sizeof dirpart, "%s", tmp[0] ? tmp : "/"); }
    else { snprintf(pat, sizeof pat, "%s", tmp); snprintf(dirpart, sizeof dirpart, "."); }
    if (!strcmp(dirpart, ".")) snprintf(dirpart, sizeof dirpart, "%s", g_cwd);
    if (!map_path(dirpart, host, sizeof host) || !is_dir(host)) { f_error(3); c->rax = INVALID_HANDLE; return; }
    char **names = NULL; int n = 0;
    if (!list_dir(host, pat, &names, &n) || n == 0) { free(names); f_error(ERR_FILE_NOT_FOUND); c->rax = INVALID_HANDLE; return; }
    uint64_t h = obj_new(OBJ_FIND, NULL);
    if (!h) { for (int i = 0; i < n; i++) free(names[i]); free(names); c->rax = INVALID_HANDLE; return; }
    obj_t *o = obj_get(h);
    o->names = names; o->nnames = n; o->next = 1;
    snprintf(o->dir, sizeof o->dir, "%s", host);
    fill_find(o, A1(c) , wide);
    c->rax = h;
}
static void f_FindFirstFileA(CPU *c) { find_first(c, 0); }
static void f_FindFirstFileExW(CPU *c) { CPU t = *c; t.rdx = A2(c); find_first(&t, 1); c->rax = t.rax; }
static void find_next(CPU *c, int wide) {
    obj_t *o = obj_get(A0(c));
    if (!o || o->type != OBJ_FIND) { f_error(ERR_INVALID_HANDLE_); c->rax = 0; return; }
    if (o->next >= o->nnames) { f_error(18); c->rax = 0; return; }      /* ERROR_NO_MORE_FILES */
    o->next++;
    fill_find(o, A1(c), wide);
    c->rax = 1;
}
static void f_FindNextFileA(CPU *c) { find_next(c, 0); }
static void f_FindNextFileW(CPU *c) { find_next(c, 1); }
static void f_FindClose(CPU *c) {
    obj_t *o = obj_get(A0(c));
    if (!o || o->type != OBJ_FIND) { f_error(ERR_INVALID_HANDLE_); c->rax = 0; return; }
    CPU t = *c; f_CloseHandle(&t);
    c->rax = 1;
}

/* ---- events, mutexes, semaphores, thread handles, waits ---- */
static uint32_t cur_tid(void) { void_thread64_t *t = void_thread64_current(); return t ? t->tid : 0; }
uint64_t void_handle64_new_thread(struct void_hthread *h) {
    uint64_t handle = obj_new(OBJ_THREAD, NULL);
    if (handle) obj_get(handle)->thr = h;
    return handle;
}
struct void_hthread *void_handle64_thread(uint64_t handle) {
    obj_t *o = obj_get(handle);
    return o && o->type == OBJ_THREAD ? o->thr : NULL;
}
static void make_event(CPU *c, uint32_t manual, uint32_t initial) {
    uint64_t h = obj_new(OBJ_EVENT, NULL);
    if (h) { obj_t *o = obj_get(h); o->manual = manual != 0; o->signaled = initial != 0; }
    c->rax = h;
}
static void f_CreateEvent(CPU *c) { make_event(c, (uint32_t)A1(c), (uint32_t)A2(c)); }   /* security, manual, initial, name */
static void f_SetEvent(CPU *c) {
    obj_t *o = obj_get(A0(c));
    if (!o || o->type != OBJ_EVENT) { f_error(ERR_INVALID_HANDLE_); c->rax = 0; return; }
    o->signaled = 1; c->rax = 1;
    void_sched64_notify_key((uint64_t)(uintptr_t)o);
}
/* SetEvent from a host thread (an audio device's callback). Waiters test events under the scheduler's mutex, which
 * void_sched64_notify_async takes after the store, so the signal is either seen by the test or wakes the waiter. */
void void_files64_set_event_async(uint64_t h) {
    obj_t *o = obj_get(h);
    if (!o || o->type != OBJ_EVENT) return;
    __atomic_store_n(&o->signaled, 1, __ATOMIC_SEQ_CST);
    void_sched64_notify_async();
}
static void f_ResetEvent(CPU *c) { obj_t *o = obj_get(A0(c)); if (!o || o->type != OBJ_EVENT) { f_error(ERR_INVALID_HANDLE_); c->rax = 0; return; } o->signaled = 0; c->rax = 1; }
static void f_PulseEvent(CPU *c) {                           /* wake the waiters now, leave it unsignalled */
    obj_t *o = obj_get(A0(c));
    if (!o || o->type != OBJ_EVENT) { f_error(ERR_INVALID_HANDLE_); c->rax = 0; return; }
    o->signaled = 1; void_sched64_notify_key((uint64_t)(uintptr_t)o); void_sched64_yield(); o->signaled = 0; c->rax = 1;
}
static void f_CreateMutexA(CPU *c) {                         /* security, initial owner, name */
    uint64_t h = obj_new(OBJ_MUTEX, NULL);
    if (h && (uint32_t)A1(c)) { obj_get(h)->owner_count = 1; obj_get(h)->owner_tid = cur_tid(); }
    c->rax = h;
}
static void f_ReleaseMutex(CPU *c) {
    obj_t *o = obj_get(A0(c));
    if (!o || o->type != OBJ_MUTEX || o->owner_tid != cur_tid() || !o->owner_count) { f_error(288); c->rax = 0; return; }   /* ERROR_NOT_OWNER */
    if (!--o->owner_count) { o->owner_tid = 0; void_sched64_notify_key((uint64_t)(uintptr_t)o); }
    c->rax = 1;
}
static void f_CreateSemaphore(CPU *c) {                      /* security, initial, maximum, name */
    int32_t init = (int32_t)A1(c), max = (int32_t)A2(c);
    if (max <= 0 || init < 0 || init > max) { f_error(ERR_INVALID_PARAM); c->rax = 0; return; }
    uint64_t h = obj_new(OBJ_SEM, NULL);
    if (h) { obj_get(h)->sem_count = init; obj_get(h)->sem_max = max; }
    c->rax = h;
}
static void f_ReleaseSemaphore(CPU *c) {                     /* handle, count, previous out */
    obj_t *o = obj_get(A0(c));
    int32_t n = (int32_t)A1(c);
    if (!o || o->type != OBJ_SEM) { f_error(ERR_INVALID_HANDLE_); c->rax = 0; return; }
    if (n <= 0 || o->sem_count > o->sem_max - n) { f_error(298); c->rax = 0; return; }   /* ERROR_TOO_MANY_POSTS */
    int32_t *prev = (int32_t *)void_guest64_mapped(A2(c), 4);
    if (prev) *prev = o->sem_count;
    o->sem_count += n;
    void_sched64_notify_key((uint64_t)(uintptr_t)o);
    c->rax = 1;
}

/* A wait on up to 64 handles. ready() both tests and, once it succeeds, takes what it waited for (clears an
 * auto-reset event, owns the mutex, takes a semaphore count), so it runs under the guest lock as one step. */
typedef struct { uint64_t hs[64]; uint32_t n; int all; uint32_t result; uint32_t tid; } wait_t;
static int obj_ready(obj_t *o, uint32_t tid) {
    switch (o->type) {
    case OBJ_EVENT: return o->signaled;
    case OBJ_MUTEX: return !o->owner_count || o->owner_tid == tid;
    case OBJ_SEM: return o->sem_count > 0;
    case OBJ_THREAD: return o->thr && void_hthread_exited(o->thr);
    default: return 0;
    }
}
static void obj_take(obj_t *o, uint32_t tid) {
    switch (o->type) {
    case OBJ_EVENT: if (!o->manual) o->signaled = 0; break;
    case OBJ_MUTEX: o->owner_count++; o->owner_tid = tid; break;
    case OBJ_SEM: o->sem_count--; break;
    default: break;
    }
}
static int wait_ready(void *a) {
    wait_t *w = (wait_t *)a;
    if (w->all) {
        for (uint32_t i = 0; i < w->n; i++) { obj_t *o = obj_get(w->hs[i]); if (!o || !obj_ready(o, w->tid)) return 0; }
        for (uint32_t i = 0; i < w->n; i++) obj_take(obj_get(w->hs[i]), w->tid);
        w->result = WAIT_OBJECT_0;
        return 1;
    }
    for (uint32_t i = 0; i < w->n; i++) {
        obj_t *o = obj_get(w->hs[i]);
        if (o && obj_ready(o, w->tid)) { obj_take(o, w->tid); w->result = WAIT_OBJECT_0 + i; return 1; }
    }
    return 0;
}
static uint32_t wait_handles(const uint64_t *hs, uint32_t n, int all, uint32_t ms) {
    wait_t w;
    memset(&w, 0, sizeof w);
    w.n = n; w.all = all; w.tid = cur_tid();
    for (uint32_t i = 0; i < n; i++) {
        obj_t *o = obj_get(hs[i]);
        if (!o || o->type == OBJ_FILE || o->type == OBJ_FIND || o->type == OBJ_MAP) { f_error(ERR_INVALID_HANDLE_); return WAIT_FAILED_; }
        w.hs[i] = hs[i];
    }
    uint64_t keys[64];
    for (uint32_t i = 0; i < n; i++) {
        obj_t *o = obj_get(hs[i]);
        keys[i] = o && o->type == OBJ_THREAD ? 0 : (uint64_t)(uintptr_t)o;     /* a thread's end wakes every waiter */
    }
    return void_sched64_wait_keys(wait_ready, &w, ms == INFINITE_ ? UINT64_MAX : ms, keys, (int)n) ? w.result : WAIT_TIMEOUT_;
}
static void f_WaitForSingleObject(CPU *c) { uint64_t h = A0(c); c->rax = wait_handles(&h, 1, 0, (uint32_t)A1(c)); }
static void f_WaitForMultipleObjects(CPU *c) {               /* count, handles, wait all, ms */
    uint32_t n = (uint32_t)A0(c);
    const uint64_t *hs = n && n <= 64 ? (const uint64_t *)void_guest64_mapped(A1(c), 8ull * n) : NULL;
    if (!hs) { f_error(ERR_INVALID_PARAM); c->rax = WAIT_FAILED_; return; }
    c->rax = wait_handles(hs, n, (uint32_t)A2(c) != 0, (uint32_t)A3(c));
}

/* ---- time and small queries ---- */
static void f_GetSystemTime(CPU *c) {                        /* SYSTEMTIME: 8 words */
    uint16_t *p = (uint16_t *)void_guest64_mapped(A0(c), 16);
    if (!p) return;
    time_t t = time(NULL);
    struct tm *g = gmtime(&t);
    if (!g) return;
    p[0] = (uint16_t)(g->tm_year + 1900); p[1] = (uint16_t)(g->tm_mon + 1); p[2] = (uint16_t)g->tm_wday; p[3] = (uint16_t)g->tm_mday;
    p[4] = (uint16_t)g->tm_hour; p[5] = (uint16_t)g->tm_min; p[6] = (uint16_t)g->tm_sec; p[7] = 0;
}
/* ---- FILETIME (100 ns since 1601-01-01 UTC) and SYSTEMTIME; the guest's local time is UTC ---- */
static int64_t days_from_civil(int64_t y, unsigned m, unsigned d) {
    y -= m <= 2;
    int64_t era = (y >= 0 ? y : y - 399) / 400;
    unsigned yoe = (unsigned)(y - era * 400), doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + (int64_t)doe - 719468;
}
static void civil_from_days(int64_t z, int *y, unsigned *m, unsigned *d) {
    z += 719468;
    int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    unsigned doe = (unsigned)(z - era * 146097), yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    int64_t yy = (int64_t)yoe + era * 400;
    unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100), mp = (5 * doy + 2) / 153;
    *d = doy - (153 * mp + 2) / 5 + 1;
    *m = mp < 10 ? mp + 3 : mp - 9;
    *y = (int)(yy + (*m <= 2));
}
static void f_SystemTimeToFileTime(CPU *c) {
    const uint16_t *st = (const uint16_t *)void_guest64_mapped(A0(c), 16);
    uint64_t *ft = (uint64_t *)void_guest64_mapped(A1(c), 8);
    if (!st || !ft || st[1] < 1 || st[1] > 12 || st[3] < 1 || st[3] > 31 || st[4] > 23 || st[5] > 59 || st[6] > 59) { f_error(ERR_INVALID_PARAM); c->rax = 0; return; }
    int64_t days = days_from_civil(st[0], st[1], st[3]) + 134774;          /* 1601-01-01 is 134774 days before 1970 */
    *ft = ((uint64_t)days * 86400ull + st[4] * 3600ull + st[5] * 60ull + st[6]) * 10000000ull + st[7] * 10000ull;
    c->rax = 1;
}
static void f_FileTimeToSystemTime(CPU *c) {
    const uint64_t *ft = (const uint64_t *)void_guest64_mapped(A0(c), 8);
    uint16_t *st = (uint16_t *)void_guest64_mapped(A1(c), 16);
    if (!ft || !st || *ft >> 63) { f_error(ERR_INVALID_PARAM); c->rax = 0; return; }
    uint64_t ms = *ft / 10000, secs = ms / 1000, days = secs / 86400;
    int y; unsigned m, d;
    civil_from_days((int64_t)days - 134774, &y, &m, &d);
    st[0] = (uint16_t)y; st[1] = (uint16_t)m; st[2] = (uint16_t)((days + 1) % 7); st[3] = (uint16_t)d;   /* 1601-01-01 was a Monday */
    st[4] = (uint16_t)(secs % 86400 / 3600); st[5] = (uint16_t)(secs % 3600 / 60); st[6] = (uint16_t)(secs % 60); st[7] = (uint16_t)(ms % 1000);
    c->rax = 1;
}
static void f_FileTimeToLocalFileTime(CPU *c) {
    const uint64_t *in = (const uint64_t *)void_guest64_mapped(A0(c), 8);
    uint64_t *out = (uint64_t *)void_guest64_mapped(A1(c), 8);
    if (!in || !out) { f_error(ERR_INVALID_PARAM); c->rax = 0; return; }
    *out = *in;
    c->rax = 1;
}
static void f_CompareFileTime(CPU *c) {
    const uint64_t *a = (const uint64_t *)void_guest64_mapped(A0(c), 8), *b = (const uint64_t *)void_guest64_mapped(A1(c), 8);
    c->rax = (a && b) ? (uint64_t)(int64_t)(*a < *b ? -1 : *a > *b) : 0;
}
static void f_GetTimeZoneInformation(CPU *c) {               /* TIME_ZONE_INFORMATION is 172 bytes; UTC, no daylight time */
    uint8_t *p = (uint8_t *)void_guest64_mapped(A0(c), 172);
    if (!p) { f_error(ERR_INVALID_PARAM); c->rax = 0xFFFFFFFFu; return; }
    memset(p, 0, 172);
    static const char utc[] = "UTC";
    for (int i = 0; i < 4; i++) { p[4 + 2 * i] = (uint8_t)utc[i]; p[88 + 2 * i] = (uint8_t)utc[i]; }
    c->rax = 0;                                              /* TIME_ZONE_ID_UNKNOWN */
}
/* GetDateFormat / GetTimeFormat: one fixed numeric layout whatever the format string asks for. */
static void put_text(CPU *c, uint64_t buf, uint32_t cap, const char *text, int wide) {
    size_t n = strlen(text);
    if (!cap) { c->rax = n + 1; return; }
    if (cap <= n) { f_error(122); c->rax = 0; return; }
    void *d = void_guest64_mapped(buf, (wide ? 2 : 1) * (n + 1));
    if (!d) { f_error(ERR_INVALID_PARAM); c->rax = 0; return; }
    for (size_t i = 0; i <= n; i++) { if (wide) ((uint16_t *)d)[i] = (uint8_t)text[i]; else ((char *)d)[i] = text[i]; }
    c->rax = n + 1;
}
static void format_time(CPU *c, int date, int wide) {        /* locale, flags, SYSTEMTIME* (null: now), format, buffer, size */
    const uint16_t *st = A2(c) ? (const uint16_t *)void_guest64_mapped(A2(c), 16) : NULL;
    uint16_t now[8];
    if (!st) {
        time_t t = time(NULL); struct tm *g = gmtime(&t);
        memset(now, 0, sizeof now);
        if (g) { now[0] = (uint16_t)(g->tm_year + 1900); now[1] = (uint16_t)(g->tm_mon + 1); now[3] = (uint16_t)g->tm_mday; now[4] = (uint16_t)g->tm_hour; now[5] = (uint16_t)g->tm_min; now[6] = (uint16_t)g->tm_sec; }
        st = now;
    }
    char text[40];
    if (date) snprintf(text, sizeof text, "%02u/%02u/%04u", st[1], st[3], st[0]);
    else snprintf(text, sizeof text, "%02u:%02u:%02u", st[4], st[5], st[6]);
    put_text(c, FSTK(c, 4), (uint32_t)FSTK(c, 5), text, wide);
}
static void f_GetDateFormatA(CPU *c) { format_time(c, 1, 0); }
static void f_GetDateFormatW(CPU *c) { format_time(c, 1, 1); }
static void f_GetTimeFormatA(CPU *c) { format_time(c, 0, 0); }
static void f_GetVersionExA(CPU *c) {                        /* OSVERSIONINFOA: Windows 10 */
    uint8_t *p = (uint8_t *)void_guest64_mapped(A0(c), 148);
    if (!p) { f_error(ERR_INVALID_PARAM); c->rax = 0; return; }
    memset(p + 4, 0, 144);
    uint32_t v[4] = { 10, 0, 19045, 2 };
    memcpy(p + 4, v, 16);
    c->rax = 1;
}
static void f_GlobalMemoryStatus(CPU *c) {                   /* MEMORYSTATUS on x64: two dwords then six SIZE_T */
    uint8_t *p = (uint8_t *)void_guest64_mapped(A0(c), 56);
    if (!p) return;
    memset(p, 0, 56);
    uint32_t len = 56, load = 40; memcpy(p, &len, 4); memcpy(p + 4, &load, 4);
    uint64_t v[6] = { 8ull << 30, 5ull << 30, 16ull << 30, 10ull << 30, 8ull << 30, 6ull << 30 };
    memcpy(p + 8, v, 48);
}
static void f_GetComputerNameA(CPU *c) {
    uint32_t *len = (uint32_t *)void_guest64_mapped(A1(c), 4);
    char *d = len ? (char *)void_guest64_mapped(A0(c), *len) : NULL;
    if (!d || *len < 7) { if (len) *len = 7; f_error(111); c->rax = 0; return; }   /* ERROR_BUFFER_OVERFLOW */
    memcpy(d, "PLAYER", 7);
    *len = 6;
    c->rax = 1;
}
static void f_MulDiv(CPU *c) {
    int32_t d = (int32_t)A2(c);
    if (!d) { c->rax = (uint32_t)-1; return; }
    int64_t v = (int64_t)(int32_t)A0(c) * (int32_t)A1(c);
    int64_t r = (v + (v < 0 ? -(int64_t)(d < 0 ? -d : d) / 2 : (int64_t)(d < 0 ? -d : d) / 2)) / d;
    c->rax = (uint32_t)(int32_t)r;
}
static void f_lstrlenW(CPU *c) {
    size_t n = 0;
    for (;; n++) { const uint16_t *p = (const uint16_t *)void_guest64_mapped(A0(c) + 2 * n, 2); if (!p || !*p) break; }
    c->rax = n;
}
static void f_LocalFree(CPU *c) { c->rax = A0(c) && void_heap64_free(A0(c)) != 0 ? A0(c) : 0; }   /* NULL on success */
static void f_Zero(CPU *c) { c->rax = 0; }
static void f_One(CPU *c) { c->rax = 1; }
static void f_UserLang(CPU *c) { c->rax = 0x0409; }
static void f_OutputDebugStringW(CPU *c) { (void)c; }

void void_files64_register(void) {
    static const struct { const char *name; void_shim64_fn fn; } t[] = {
        {"CloseHandle", f_CloseHandle}, {"GetFileType", f_GetFileType}, {"WriteFile", f_WriteFile}, {"ReadFile", f_ReadFile},
        {"FlushFileBuffers", f_FlushFileBuffers}, {"SetFilePointerEx", f_SetFilePointerEx}, {"SetFilePointer", f_SetFilePointer}, {"GetFileSizeEx", f_GetFileSizeEx},
        {"SetEndOfFile", f_SetEndOfFile}, {"GetFileTime", f_GetFileTime}, {"GetFileInformationByHandle", f_GetFileInformationByHandle},
        {"CreateFileMappingA", f_CreateFileMappingA}, {"MapViewOfFile", f_MapViewOfFile}, {"UnmapViewOfFile", f_UnmapViewOfFile}, {"SetFileTime", f_SetFileTime},
        {"CreateFileW", f_CreateFileW}, {"CreateFileA", f_CreateFileA},
        {"GetFileAttributesA", f_GetFileAttributesA}, {"SetFileAttributesA", f_SetFileAttributesA},
        {"CreateDirectoryA", f_CreateDirectoryA}, {"CreateDirectoryW", f_CreateDirectoryW}, {"DeleteFileA", f_DeleteFileA},
        {"RemoveDirectoryA", f_RemoveDirectoryA}, {"MoveFileExA", f_MoveFileExA}, {"CopyFileA", f_CopyFileA},
        {"GetCurrentDirectoryA", f_GetCurrentDirectoryA}, {"GetCurrentDirectoryW", f_GetCurrentDirectoryW},
        {"SetCurrentDirectoryA", f_SetCurrentDirectoryA}, {"GetFullPathNameW", f_GetFullPathNameW}, {"GetDriveTypeW", f_GetDriveTypeW},
        {"FindFirstFileA", f_FindFirstFileA}, {"FindFirstFileExW", f_FindFirstFileExW}, {"FindNextFileA", f_FindNextFileA},
        {"FindNextFileW", f_FindNextFileW}, {"FindClose", f_FindClose},
        {"CreateEventA", f_CreateEvent}, {"CreateEventW", f_CreateEvent}, {"SetEvent", f_SetEvent}, {"ResetEvent", f_ResetEvent},
        {"CreateMutexA", f_CreateMutexA}, {"WaitForSingleObject", f_WaitForSingleObject}, {"WaitForSingleObjectEx", f_WaitForSingleObject},
        {"WaitForMultipleObjects", f_WaitForMultipleObjects}, {"WaitForMultipleObjectsEx", f_WaitForMultipleObjects},
        {"PulseEvent", f_PulseEvent}, {"ReleaseMutex", f_ReleaseMutex}, {"CreateSemaphoreA", f_CreateSemaphore},
        {"CreateSemaphoreW", f_CreateSemaphore}, {"ReleaseSemaphore", f_ReleaseSemaphore},
        {"GetSystemTime", f_GetSystemTime}, {"SystemTimeToFileTime", f_SystemTimeToFileTime},
        {"FileTimeToSystemTime", f_FileTimeToSystemTime}, {"FileTimeToLocalFileTime", f_FileTimeToLocalFileTime},
        {"CompareFileTime", f_CompareFileTime}, {"GetTimeZoneInformation", f_GetTimeZoneInformation},
        {"GetDateFormatA", f_GetDateFormatA}, {"GetDateFormatW", f_GetDateFormatW}, {"GetTimeFormatA", f_GetTimeFormatA}, {"GetVersionExA", f_GetVersionExA}, {"GlobalMemoryStatus", f_GlobalMemoryStatus},
        {"GetComputerNameA", f_GetComputerNameA}, {"MulDiv", f_MulDiv}, {"lstrlenW", f_lstrlenW}, {"LocalFree", f_LocalFree},
        {"GetUserDefaultLangID", f_UserLang}, {"OutputDebugStringW", f_OutputDebugStringW},
        {"HeapValidate", f_One}, {"SetEnvironmentVariableW", f_One}, {"DebugBreak", f_Zero},

    };
    for (size_t i = 0; i < sizeof t / sizeof *t; i++) void_shim64_register("kernel32.dll", t[i].name, t[i].fn);
}
