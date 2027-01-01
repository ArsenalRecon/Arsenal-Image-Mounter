#ifndef VHD_TEST_FIXED_FIXTURE_H
#define VHD_TEST_FIXED_FIXTURE_H

#include <stdlib.h>
#include <string.h>
#include "vhd/vhd.h"

/* Test-only construction from the independently authored frozen record.
 * No production encoder/checksum/layout/decoder computes expected bytes.
 */
static inline void test_be32(unsigned char *p, uint32_t value)
{
    for (size_t i = 0; i < 4; ++i) p[i] = (unsigned char)(value >> (24 - 8 * i));
}
static inline void test_be64(unsigned char *p, uint64_t value)
{
    for (size_t i = 0; i < 8; ++i) p[i] = (unsigned char)(value >> (56 - 8 * i));
}
static inline void test_seal_footer(unsigned char *p)
{
    uint32_t checksum = UINT32_MAX;
    for (size_t i = 0; i < 512; ++i) {
        if (i < 64 || i >= 68) checksum -= p[i];
    }
    test_be32(p + 64, checksum);
}
static inline void test_fixed_footer(unsigned char *p, uint64_t capacity)
{
    static const unsigned char frozen[] = {
#include "../fixtures/metadata/fixed_footer.inc"
    };
    memcpy(p, frozen, sizeof(frozen));
    test_be64(p + 48, capacity);
    test_seal_footer(p);
}
static inline unsigned char test_payload_byte(uint64_t offset)
{
    return (unsigned char)(offset ^ (offset >> 8) ^ (offset >> 32) ^ UINT64_C(0x5a));
}

typedef struct test_allocator {
    size_t allocations, frees, last_size;
    void *live;
    int fail, bad;
} test_allocator;

static inline void *test_allocate(void *context, size_t size)
{
    test_allocator *a = (test_allocator *)context;
    ++a->allocations;
    a->last_size = size;
    if (a->live != NULL || size == 0 || size > 1024) { a->bad = 1; return NULL; }
    if (a->fail) return NULL;
    a->live = malloc(size);
    if (a->live != NULL) memset(a->live, 0xa7, size);
    return a->live;
}
static inline void test_deallocate(void *context, void *memory)
{
    test_allocator *a = (test_allocator *)context;
    ++a->frees;
    if (memory != a->live || memory == NULL) { a->bad = 1; return; }
    free(memory);
    a->live = NULL;
}
static inline vhd_fixed_options test_fixed_options(test_allocator *a, uint64_t limit)
{
    vhd_fixed_options options;
    memset(a, 0, sizeof(*a));
    options.max_virtual_size = limit;
    options.allocator.context = a;
    options.allocator.allocate = test_allocate;
    options.allocator.deallocate = test_deallocate;
    return options;
}

#endif
