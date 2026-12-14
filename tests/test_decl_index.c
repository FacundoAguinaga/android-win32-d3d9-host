/* Vertex declaration index (d3d_decl_index, production d3d9_resource.c): find_element (production d3d9_gl.c) gives
 * through it the element the scan of every declaration gives, the first match of duplicates, POSITIONT for a
 * POSITION input wherever it stands, elements the draw cannot read skipped, and inputs outside the index scanned.
 * Needs no GL context: find_element only reads the declaration.
 * Build: android-port-build's tools/build_host_test.py tests/test_decl_index.c --objects build/<task>/obj
 * --define RECOMP_THREADED --define RECOMP_PLAIN_STACK */
#include "host.h"
#include <assert.h>
#include <stdlib.h>
#include <unistd.h>
#include "../host/d3d9_gl.c"
#include "../host/d3d9_resource.c"

void void_process_exit(uint32_t code, int detach) { (void)detach; _exit((int)code); }

/* The scan find_element ran before the index, kept here as the reference. */
static const d3d_vertex_element *scan_element(const d3d_decl *decl, int usage, int index)
{
    for (int i = 0; i < decl->count; ++i)
        if (decl->elements[i].usage == usage && decl->elements[i].usage_index == index &&
            decl->elements[i].type < 17 && decl->elements[i].stream < 16)
            return &decl->elements[i];
    if (usage == 0) for (int i = 0; i < decl->count; ++i)
        if (decl->elements[i].usage == 9 && decl->elements[i].usage_index == index &&
            decl->elements[i].type < 17 && decl->elements[i].stream < 16) return &decl->elements[i];
    return NULL;
}

static d3d_device device;

static void check_all(d3d_decl *decl)
{
    device.st.decl = decl;
    for (int usage = -1; usage <= 20; ++usage)
        for (int index = -1; index <= 20; ++index) {
            decl->indexed = 0;
            const d3d_vertex_element *scanned = find_element(&device, usage, index);
            assert(scanned == scan_element(decl, usage, index));
            d3d_decl_index(decl);
            assert(find_element(&device, usage, index) == scanned);
        }
}

int main(void)
{
    static d3d_decl decl;
    /* POSITIONT before POSITION: POSITION still reads the POSITION element. */
    memset(&decl, 0, sizeof decl);
    decl_add(&decl, 0, 0, 3, 9, 0);
    decl_add(&decl, 0, 16, 2, 0, 0);
    d3d_decl_index(&decl);
    device.st.decl = &decl;
    assert(find_element(&device, 0, 0) == &decl.elements[1]);
    assert(find_element(&device, 9, 0) == &decl.elements[0]);
    /* Without POSITION, POSITIONT feeds it; duplicates give the first. */
    memset(&decl, 0, sizeof decl);
    decl_add(&decl, 0, 0, 3, 9, 1);
    decl_add(&decl, 1, 0, 3, 9, 1);
    decl_add(&decl, 0, 16, 4, 10, 0);
    decl_add(&decl, 0, 20, 4, 10, 0);
    d3d_decl_index(&decl);
    assert(find_element(&device, 0, 1) == &decl.elements[0]);
    assert(find_element(&device, 10, 0) == &decl.elements[2]);
    assert(!find_element(&device, 0, 0) && !find_element(&device, 5, 0));
    /* Elements the draw cannot read (UNUSED type, stream 16 and above) are skipped, the next match wins. */
    memset(&decl, 0, sizeof decl);
    decl_add(&decl, 0, 0, 17, 5, 0);
    decl_add(&decl, 16, 0, 1, 5, 0);
    decl_add(&decl, 2, 8, 1, 5, 0);
    d3d_decl_index(&decl);
    assert(find_element(&device, 5, 0) == &decl.elements[2]);
    /* A declaration built without the index is scanned. */
    memset(&decl, 0, sizeof decl);
    decl_add(&decl, 0, 0, 2, 3, 0);
    assert(!decl.indexed && find_element(&device, 3, 0) == &decl.elements[0]);
    check_all(&decl);
    /* Random declarations, out-of-range usages and indices included, against the scan. */
    srand(1234);
    for (int round = 0; round < 2000; ++round) {
        memset(&decl, 0, sizeof decl);
        int count = rand() % 24;
        for (int i = 0; i < count; ++i)
            decl_add(&decl, (uint16_t)(rand() % 18), (uint16_t)(rand() % 64), (uint8_t)(rand() % 19),
                (uint8_t)(rand() % 4 == 0 ? 9 : rand() % 16), (uint8_t)(rand() % 18));
        check_all(&decl);
    }
    /* A full declaration: the last element is still found. */
    memset(&decl, 0, sizeof decl);
    for (int i = 0; i < 70; ++i) decl_add(&decl, 0, (uint16_t)i, 0, (uint8_t)(i % 14), (uint8_t)(i / 14));
    assert(decl.count == 64);
    d3d_decl_index(&decl);
    assert(find_element(&device, 7, 4) == &decl.elements[63]);
    check_all(&decl);
    printf("decl index: ok\n");
    return 0;
}
