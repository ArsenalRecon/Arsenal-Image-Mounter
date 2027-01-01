#ifndef VHD_TEST_DYNAMIC_FIXTURE_H
#define VHD_TEST_DYNAMIC_FIXTURE_H
#include "fixed_fixture.h"
#include "vhd/dynamic.h"

static inline void test_seal_header(unsigned char *p)
{
    uint32_t value = UINT32_MAX;
    for (size_t i = 0; i < 1024; ++i) if (i < 36 || i >= 40) value -= p[i];
    test_be32(p + 36, value);
}
/* Tracks several simultaneous allocations, including requested peak bytes. */
typedef struct dynamic_allocator {
    void *p[8];
    size_t sizes[8], used, peak, calls, frees, fail_at;
    int bad;
} dynamic_allocator;
static inline void *dynamic_allocate(void *context, size_t size)
{
    dynamic_allocator *a = context;
    ++a->calls;
    if (a->calls == a->fail_at) return NULL;
    for (size_t i = 0; i < 8; ++i) if (a->p[i] == NULL) {
        a->p[i] = malloc(size);
        if (a->p[i] == NULL) return NULL;
        a->sizes[i] = size; a->used += size;
        if (a->used > a->peak) a->peak = a->used;
        memset(a->p[i], 0xa7, size);
        return a->p[i];
    }
    a->bad = 1; return NULL;
}
static inline void dynamic_deallocate(void *context, void *p)
{
    dynamic_allocator *a = context;
    for (size_t i = 0; i < 8; ++i) if (a->p[i] == p && p != NULL) {
        a->used -= a->sizes[i]; ++a->frees;
        free(p); a->p[i] = NULL; return;
    }
    a->bad = 1;
}
static inline vhd_dynamic_options dynamic_options(dynamic_allocator *a)
{
    vhd_dynamic_options o = { UINT64_C(2040000000000), 4194304, 100000, 100000,
                              16 * 1024 * 1024, { a, dynamic_allocate, dynamic_deallocate } };
    return o;
}
#endif
