/* void_pe64_rebase against tools/pe_rebase.py: moving a game's original x86-64 image to its private base must give
 * the bytes of the copy pe_rebase.py made, and moving it back the original.
 * Usage: test_host64_rebase <original image> <rebased image> <hex base>   (skips without args) */
#include "../host/host64.h"
#include "../host/host64_mem.c"
#include "../host/host64_pe.c"
#include <stdio.h>
#include <stdlib.h>
static int failures;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); failures++; } } while (0)

static uint8_t *load(const char *path, size_t *n) {
    FILE *f = fopen(path, "rb");
    if (!f) { printf("cannot open %s\n", path); exit(1); }
    fseek(f, 0, SEEK_END); *n = (size_t)ftell(f); fseek(f, 0, SEEK_SET);
    uint8_t *buf = (uint8_t *)malloc(*n);
    if (fread(buf, 1, *n, f) != *n) { printf("cannot read %s\n", path); exit(1); }
    fclose(f);
    return buf;
}

int main(int argc, char **argv) {
    const char *err = NULL;
    uint8_t junk[64] = { 'M', 'Z' };
    CHECK(void_pe64_rebase(junk, sizeof junk, 0x10000, &err) == -1 && err);
    if (argc < 4) { printf("%s (no image)\n", failures ? "FAILED" : "skipped"); return failures != 0; }
    size_t n, m;
    uint8_t *original = load(argv[1], &n), *rebased = load(argv[2], &m);
    uint64_t base = strtoull(argv[3], NULL, 16), old_base;
    memcpy(&old_base, original + r32(original + 0x3C) + 0x18 + 24, 8);
    uint8_t *copy = (uint8_t *)malloc(n);
    memcpy(copy, original, n);

    err = NULL;
    CHECK(void_pe64_rebase(copy, n, base + 0x1000, &err) == -1 && err);    /* not 64 KiB aligned */
    CHECK(!memcmp(copy, original, n));
    err = NULL;
    int rc = void_pe64_rebase(copy, n, base, &err);
    if (rc) printf("rebase: %s\n", err);
    CHECK(rc == 0);
    CHECK(n == m && !memcmp(copy, rebased, n));
    CHECK(void_pe64_rebase(copy, n, old_base, &err) == 0);
    CHECK(!memcmp(copy, original, n));
    CHECK(void_pe64_rebase(copy, n, old_base, &err) == 0 && !memcmp(copy, original, n));  /* already there */
    printf("%s %s at %llx\n", failures ? "FAILED" : "ok", argv[1], (unsigned long long)base);
    return failures != 0;
}
