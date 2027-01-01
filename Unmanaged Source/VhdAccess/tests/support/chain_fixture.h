#ifndef VHD_TEST_CHAIN_FIXTURE_H
#define VHD_TEST_CHAIN_FIXTURE_H
#include "differencing_fixture.h"
#include "vhd/chain.h"

/* Test-only allocation inventory; host overhead is not charged to engine caps. */
typedef struct chain_allocator {
    void *p[1024];
    size_t sizes[1024], requests[2048], used, peak, calls, frees, fail_at;
    int bad;
} chain_allocator;
static inline void *chain_allocate(void *ctx, size_t n)
{
    chain_allocator *a = ctx;
    if (a->calls < 2048) a->requests[a->calls] = n;
    ++a->calls;
    if (a->calls == a->fail_at) return NULL;
    for (size_t i = 0; i < 1024; ++i) if (a->p[i] == NULL) {
        a->p[i] = malloc(n); if (a->p[i] == NULL) return NULL;
        a->sizes[i] = n; a->used += n;
        if (a->used > a->peak) a->peak = a->used;
        memset(a->p[i], 0xa7, n); return a->p[i];
    }
    a->bad = 1; return NULL;
}
static inline void chain_deallocate(void *ctx, void *p)
{
    chain_allocator *a = ctx;
    for (size_t i = 0; i < 1024; ++i) if (p != NULL && a->p[i] == p) {
        a->used -= a->sizes[i]; ++a->frees; free(p); a->p[i] = NULL; return;
    }
    a->bad = 1;
}
typedef struct test_chain test_chain;
typedef struct chain_image {
    diff_image f; /* First field: existing byte/fault callbacks can be reused. */
    test_chain *owner;
    size_t index;
    unsigned char *before;
} chain_image;
struct test_chain {
    chain_image *images;
    vhd_chain_overlay *overlays;
    size_t depth;
    uint64_t capacity;
    dynamic_allocator pa;
    chain_allocator ca;
    vhd_fixed_reader *fixed;
    vhd_dynamic_reader *dynamic;
    const vhd_parent_view *base;
    vhd_chain_binding binding;
    vhd_chain_options options;
    size_t edit_member, edit_target;
    int edit_kind;
};
static inline void chain_edit_binding(test_chain *t, int kind, size_t target)
{
    switch (kind) {
    case 1: t->binding.state = VHD_BINDING_REVOKED; break;
    case 2: ++t->binding.generation; break;
    case 3: t->binding.base_identity = t; break;
    case 4: t->binding.identity_domain = &t->ca; break;
    case 5: t->overlays[target - 1].object_identity = t; break;
    case 6: t->overlays[target - 1].storage = &t->images[0].f.storage; break;
    case 7: t->binding.base = NULL; break;
    case 8: t->binding.overlays = NULL; break;
    case 9: ++t->binding.parent_links; break;
    default: break;
    }
}
static inline vhd_io_result chain_test_read(void *ctx, uint64_t off, void *buffer, size_t n)
{
    chain_image *image = ctx;
    vhd_io_result io = diff_read(&image->f, off, buffer, n);
    test_chain *t = image->owner;
    if (t->edit_kind != 0 && t->edit_member == image->index) {
        chain_edit_binding(t, t->edit_kind, t->edit_target); t->edit_kind = 0;
    }
    return io;
}
static inline int chain_present(size_t member, size_t block, size_t sector)
{
    if (block % 3 == 1) return 0;
    if (member % 3 == 1) return sector == 0 || sector == 7 || sector == 8;
    if (member % 3 == 2) return sector == 7 || sector == 31 || sector == 32;
    return sector == 0 || sector == 8 || sector == 32;
}
static inline unsigned char chain_value(size_t member, size_t sector, uint64_t off)
{
    if (sector == (member % 2 != 0 ? 8u : 31u)) return 0;
    return (unsigned char)((off % 233 + member % 251 * 17) % 251 + 1);
}
static inline unsigned char chain_expected(const test_chain *t, uint64_t off)
{
    for (size_t i = t->depth; i != 0; --i) {
        uint32_t b = t->images[i].f.block;
        size_t sector = (size_t)(off % b / 512);
        if (chain_present(i, (size_t)(off / b), sector)) return chain_value(i, sector, off);
    }
    const diff_image *base = &t->images[0].f;
    if (base->type == 2 || diff_parent_present((size_t)(off / base->block),
                                              (size_t)(off % base->block / 512)))
        return diff_parent_byte(off);
    return 0;
}
static inline vhd_chain_options chain_options(chain_allocator *a)
{
    vhd_chain_options o = { 128, 64 * 1024 * 1024, UINT64_C(2040000000000),
        4194304, 1000000, 1000000, 1024 * 1024, 10000000, 10000000,
        16 * 1024 * 1024, { a, chain_allocate, chain_deallocate } };
    return o;
}
static inline int chain_init(test_chain *t, size_t depth, uint64_t capacity,
                              uint32_t base_type, uint32_t base_block,
                              uint32_t first_block, uint32_t second_block)
{
    memset(t, 0, sizeof(*t)); t->depth = depth; t->capacity = capacity;
    t->images = calloc(depth + 1, sizeof(*t->images));
    t->overlays = calloc(depth, sizeof(*t->overlays));
    if (t->images == NULL || t->overlays == NULL) return 0;
    for (size_t i = 0; i <= depth; ++i) {
        diff_image *f = &t->images[i].f;
        uint32_t block = i == 0 ? base_block : i % 2 != 0 ? first_block : second_block;
        if (!diff_init(f, i == 0 ? base_type : 4, capacity, block)) return 0;
        t->images[i].owner = t; t->images[i].index = i;
        f->storage.read_at = chain_test_read;
        if (i != 0) {
            diff_image *parent = &t->images[i - 1].f;
            memcpy(f->bytes + 552, parent->bytes + (parent->type == 2 ? parent->tail : 0) + 68, 16);
            test_be64(f->bytes + 68, i);
            for (size_t b = 0; b < f->count; ++b) {
                size_t start = diff_block_start(f, b);
                memset(f->bytes + start, 0, f->bitmap);
                for (size_t s = 0; s < block / 512; ++s) {
                    if (chain_present(i, b, s)) f->bytes[start + s / 8] |= (unsigned char)(128u >> (s % 8));
                    for (size_t j = 0; j < 512; ++j) {
                        uint64_t off = (uint64_t)b * block + s * 512 + j;
                        f->bytes[start + f->bitmap + s * 512 + j] = chain_value(i, s, off);
                    }
                }
            }
            diff_seal(f);
            t->overlays[i - 1] = (vhd_chain_overlay){ &f->storage, &t->images[i] };
        }
        t->images[i].before = malloc(f->size);
        if (t->images[i].before == NULL) return 0;
        memcpy(t->images[i].before, f->bytes, f->size);
    }
    if (base_type == 2) {
        vhd_fixed_options o = { capacity, { &t->pa, dynamic_allocate, dynamic_deallocate } };
        if (vhd_fixed_reader_open(&t->images[0].f.storage, &o, &t->fixed).status != VHD_OK) return 0;
        if (vhd_parent_view_from_fixed(t->fixed, &t->base) != VHD_OK) return 0;
    } else {
        vhd_dynamic_options o = dynamic_options(&t->pa);
        if (vhd_dynamic_reader_open(&t->images[0].f.storage, &o, &t->dynamic).status != VHD_OK) return 0;
        if (vhd_parent_view_from_dynamic(t->dynamic, &t->base) != VHD_OK) return 0;
    }
    t->binding = (vhd_chain_binding){ t->base, t->overlays, depth, t, &t->images[0], 19, VHD_BINDING_STABLE };
    t->options = chain_options(&t->ca); return 1;
}
static inline void chain_dispose(test_chain *t)
{
    (void)vhd_fixed_reader_close(&t->fixed); (void)vhd_dynamic_reader_close(&t->dynamic);
    for (size_t i = 0; i <= t->depth; ++i) { free(t->images[i].before); free(t->images[i].f.bytes); }
    free(t->images); free(t->overlays);
}
static inline void chain_capture(test_chain *t)
{
    for (size_t i = 0; i <= t->depth; ++i)
        memcpy(t->images[i].before, t->images[i].f.bytes, t->images[i].f.size);
}
static inline int chain_preserved(const test_chain *t)
{
    if (t->ca.used != 0 || t->ca.bad || t->pa.bad) return 0;
    for (size_t i = 0; i <= t->depth; ++i) {
        const diff_image *f = &t->images[i].f;
        if (f->mutations != 0 || f->unexpected || memcmp(t->images[i].before, f->bytes, f->size) != 0) return 0;
    }
    return 1;
}
static inline size_t chain_calls(const test_chain *t)
{
    size_t n = 0;
    for (size_t i = 0; i <= t->depth; ++i) n += t->images[i].f.reads + t->images[i].f.lengths;
    return n;
}
static inline vhd_chain_open_result chain_open(test_chain *t, vhd_chain_reader **r)
{ return vhd_chain_reader_open(t->base, t->overlays, t->depth, &t->binding, &t->options, r); }
#endif
