/* Content-keyed sidecar of GPU-native texture blocks (ASTC/ETC2).
 *
 * The game uploads DXT through CreateTexture + LockRect, which the host
 * otherwise decodes on the CPU (Mali has no S3TC). An offline bake
 * (tools/extract_dxt.py + tools/transcode_astc.py) transcodes every static
 * DXT level to a natively-supported block format and stores it in a sorted
 * pack; this file mmaps the pack and serves lookups by the 64-bit content
 * key the upload path computes over the exact bytes the engine hands it.
 * A miss falls back to the existing DXT decode: no behavior change.
 *
 * Pack layout (writer: tools/transcode_astc.py, same struct both sides):
 *   header (32 B): magic 'AKTX', version u32=1, family u32 (2=ASTC),
 *                  count u32, entries_off u64, payload_off u64
 *   entry (40 B):  key u64, payload_off u64, raw_bytes u32, data_bytes u32,
 *                  gl_fourcc u32, width u16, height u16, reserved u32 x2
 * Payloads are raw block bytes back to back, in entry order.
 */
#include "host.h"
#include "d3d9_internal.h"
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <pthread.h>
#if defined(__ARM_FEATURE_CRC32)
#include <arm_acle.h>
#endif

#define AKTX_MAGIC FOURCC('A', 'K', 'T', 'X')
#define AKTX_VERSION 1u
#define AKTX_ENTRY_SIZE 40u

typedef struct {
    uint64_t key, payload_off;
    uint32_t raw_bytes, data_bytes, gl_fourcc;
    uint16_t width, height;
} aktx_entry;

static const uint8_t *pack_base;
static size_t pack_size;
static uint32_t pack_count;
static uint64_t pack_entries_off;
static int pack_tried;
static pthread_once_t pack_once = PTHREAD_ONCE_INIT;

#if !defined(__ARM_FEATURE_CRC32)
/* --- CRC-32 (IEEE) + CRC-32C (Castagnoli), table-driven fallback. */
static uint32_t crc_table[2][256];
static int crc_ready;
static void crc_init(void)
{
    if (crc_ready) return;
    for (uint32_t i = 0; i < 256; ++i) {
        uint32_t c = i, d = i;
        for (int k = 0; k < 8; ++k) {
            c = (c & 1) ? (c >> 1) ^ 0xEDB88320u : c >> 1;
            d = (d & 1) ? (d >> 1) ^ 0x82F63B78u : d >> 1;
        }
        crc_table[0][i] = c;
        crc_table[1][i] = d;
    }
    crc_ready = 1;
}
#endif

uint64_t void_texture_key(uint32_t fourcc, uint32_t w, uint32_t h,
    const uint8_t *data, uint32_t bytes)
{
    uint32_t lo = 0xFFFFFFFFu, hi = 0xFFFFFFFFu;
#if defined(__ARM_FEATURE_CRC32)
    uint32_t i = 0;
    for (; i + 8 <= bytes; i += 8) {
        uint64_t v;
        memcpy(&v, data + i, 8);
        lo = __crc32d(lo, v);
        hi = __crc32cd(hi, v);
    }
    if (i + 4 <= bytes) {
        uint32_t v;
        memcpy(&v, data + i, 4);
        lo = __crc32w(lo, v);
        hi = __crc32cw(hi, v);
        i += 4;
    }
    for (; i < bytes; ++i) {
        lo = __crc32b(lo, data[i]);
        hi = __crc32cb(hi, data[i]);
    }
#else
    crc_init();
    for (uint32_t i = 0; i < bytes; ++i) {
        lo = crc_table[0][(lo ^ data[i]) & 0xFF] ^ (lo >> 8);
        hi = crc_table[1][(hi ^ data[i]) & 0xFF] ^ (hi >> 8);
    }
#endif
    lo ^= 0xFFFFFFFFu;
    hi ^= 0xFFFFFFFFu;
    uint64_t meta = ((uint64_t)fourcc << 32) ^ ((uint64_t)(w & 0xFFFF) << 16) ^ (h & 0xFFFF);
    return ((uint64_t)lo | ((uint64_t)hi << 32)) ^ (meta * 0x9E3779B185EBCA87ull);
}

static const uint8_t *map_file(const char *path, size_t *size)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0) return NULL;
    struct stat st;
    if (fstat(fd, &st) != 0 || st.st_size < 32) { close(fd); return NULL; }
    const uint8_t *base = (const uint8_t *)mmap(NULL, (size_t)st.st_size,
        PROT_READ, MAP_SHARED, fd, 0);
    close(fd);
    if (base == MAP_FAILED) return NULL;
    *size = (size_t)st.st_size;
    return base;
}

static void cache_try_init_body(void)
{
    if (pack_tried) return;
    pack_tried = 1;
    char path[1100];
    const char *env = getenv("VOID_TEXTURE_PACK");
    if (env && *env) {
        snprintf(path, sizeof path, "%s", env);
    } else {
        snprintf(path, sizeof path, "%s/PortTextures/textures.aktx", void_root_dir());
    }
    size_t size = 0;
    const uint8_t *base = map_file(path, &size);
    if (!base) return;
    uint32_t magic, version, family, count;
    uint64_t entries_off, payload_off;
    memcpy(&magic, base, 4);
    memcpy(&version, base + 4, 4);
    memcpy(&family, base + 8, 4);
    memcpy(&count, base + 12, 4);
    memcpy(&entries_off, base + 16, 8);
    memcpy(&payload_off, base + 24, 8);
    if (magic != AKTX_MAGIC || version != AKTX_VERSION || family != 2 ||
        entries_off + (uint64_t)count * AKTX_ENTRY_SIZE > size ||
        payload_off > size) {
        munmap((void *)base, size);
        return;
    }
    /* Sortedness is the binary search contract; verify cheaply. */
    uint64_t prev = 0;
    const uint8_t *e = base + entries_off;
    for (uint32_t i = 0; i < count; ++i, e += AKTX_ENTRY_SIZE) {
        uint64_t key;
        memcpy(&key, e, 8);
        if (i && key <= prev) { munmap((void *)base, size); return; }
        prev = key;
    }
    pack_base = base;
    pack_size = size;
    pack_count = count;
    pack_entries_off = entries_off;
}

static void cache_try_init(void)
{
    pthread_once(&pack_once, cache_try_init_body);
}

/* One-time pack init for callers that will use the pack from several threads. */
void void_texture_cache_warmup(void)
{
    cache_try_init();
}

/* A pack hit: native format, level dims and payload of one DXT level
 * (texture_cache_hit is declared in d3d9_internal.h). */

static int texture_cache_find_impl(uint64_t key, texture_cache_hit *hit, int require_gl)
{
    cache_try_init();
    if (!pack_base) return 0;
    uint32_t lo = 0, hi = pack_count;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        const uint8_t *e = pack_base + pack_entries_off + (uint64_t)mid * AKTX_ENTRY_SIZE;
        uint64_t k;
        memcpy(&k, e, 8);
        if (k < key) lo = mid + 1;
        else hi = mid;
    }
    if (lo >= pack_count) return 0;
    const uint8_t *e = pack_base + pack_entries_off + (uint64_t)lo * AKTX_ENTRY_SIZE;
    uint64_t k;
    memcpy(&k, e, 8);
    if (k != key) return 0;
    uint64_t payload_off;
    uint32_t raw_bytes, data_bytes, gl_fourcc;
    uint16_t width, height;
    memcpy(&payload_off, e + 8, 8);
    memcpy(&raw_bytes, e + 16, 4);
    memcpy(&data_bytes, e + 20, 4);
    memcpy(&gl_fourcc, e + 24, 4);
    memcpy(&width, e + 28, 2);
    memcpy(&height, e + 30, 2);
    (void)raw_bytes;
    const d3d_native_format *native = d3d_native_find(gl_fourcc);
    if (!native || (require_gl && !d3d_native_supported(native))) return 0;
    if (payload_off + data_bytes > pack_size ||
        data_bytes != d3d_native_size(native, width, height)) return 0;
    hit->native = native;
    hit->data = pack_base + payload_off;
    hit->size = data_bytes;
    hit->width = width;
    hit->height = height;
    return 1;
}

int void_texture_cache_find(uint64_t key, texture_cache_hit *hit)
{
    return texture_cache_find_impl(key, hit, 1);
}

/* Same lookup without the GLES capability gate, for the Vulkan backend:
 * the caller validates the returned block format against its device. */
int void_texture_cache_find_any(uint64_t key, texture_cache_hit *hit)
{
    return texture_cache_find_impl(key, hit, 0);
}
