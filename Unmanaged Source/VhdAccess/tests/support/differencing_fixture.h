#ifndef VHD_TEST_DIFFERENCING_FIXTURE_H
#define VHD_TEST_DIFFERENCING_FIXTURE_H
#include "dynamic_fixture.h"
#include "vhd/differencing.h"

/* Independent raw fixture recipe. No common codec/layout/reader is an oracle. */
typedef struct diff_image {
    vhd_storage storage;
    unsigned char *bytes;
    size_t size, tail, table, blocks, stride, bitmap, count;
    uint32_t type, block;
    uint64_t capacity, shift;
    size_t reads, lengths, mutations, payload_reads, fail_at, fail_prefix, short_limit;
    vhd_status failure;
    int data_phase, unexpected, fail_length, bad_count;
    vhd_parent_binding *revoke;
} diff_image;

static inline unsigned char diff_parent_byte(uint64_t off)
{ return (unsigned char)((off % 251 + (off / 512) % 251 * 13) % 251 + 1); }
static inline unsigned char diff_child_byte(uint64_t off)
{ return (unsigned char)((off % 239 + 83) % 239 + 1); }
static inline int diff_child_present(size_t block, size_t sector)
{ return block % 3 != 1 && (sector == 0 || sector == 7 || sector == 8 || sector == 31 || sector == 32); }
static inline int diff_parent_present(size_t block, size_t sector)
{ return block % 3 != 1 && sector % 5 != 2; }

static inline vhd_io_result diff_read(void *ctx, uint64_t off, void *buffer, size_t n)
{
    diff_image *f = ctx;
    vhd_io_result io = { VHD_OK, 0 };
    ++f->reads;
    if (f->bad_count) { io.transferred = n + 1; return io; }
    if (off >= f->blocks + f->shift) off -= f->shift;
    if (off > f->size || n > f->size - (size_t)off) { io.status = VHD_END_OF_FILE; return io; }
    int payload = f->type == 2 ? off < f->tail :
        off >= f->blocks && off < f->tail && (off - f->blocks) % f->stride >= f->bitmap;
    if (payload) { ++f->payload_reads; if (!f->data_phase) f->unexpected = 1; }
    io.transferred = n < f->short_limit ? n : f->short_limit;
    if (f->reads == f->fail_at) {
        io.status = f->failure;
        if (io.transferred > f->fail_prefix) io.transferred = f->fail_prefix;
    }
    memcpy(buffer, f->bytes + (size_t)off, io.transferred);
    if (f->revoke != NULL) f->revoke->state = VHD_BINDING_REVOKED;
    return io;
}
static inline vhd_status diff_length(void *ctx, uint64_t *out)
{
    diff_image *f = ctx; ++f->lengths; *out = f->size + f->shift;
    return f->fail_length ? VHD_IO_ERROR : VHD_OK;
}
static inline vhd_status diff_mutate(void *ctx)
{ ++((diff_image *)ctx)->mutations; return VHD_IO_ERROR; }
static inline vhd_status diff_resize(void *ctx, uint64_t n)
{ (void)n; return diff_mutate(ctx); }
static inline vhd_io_result diff_write(void *ctx, uint64_t off, const void *p, size_t n)
{ (void)off; (void)p; (void)n; vhd_io_result io = { diff_mutate(ctx), 0 }; return io; }
static inline void diff_storage(diff_image *f)
{
    f->short_limit = SIZE_MAX; f->failure = VHD_IO_ERROR;
    f->storage = (vhd_storage){ 0 };
    f->storage.struct_size = sizeof(f->storage); f->storage.abi_version = VHD_STORAGE_ABI_VERSION;
    f->storage.flags = VHD_STORAGE_WRITABLE | VHD_STORAGE_FLUSHABLE | VHD_STORAGE_RESIZABLE;
    f->storage.flush_scope = VHD_FLUSH_VOLATILE; f->storage.max_transfer = 997;
    f->storage.context = f; f->storage.read_at = diff_read; f->storage.get_length = diff_length;
    f->storage.write_at = diff_write; f->storage.flush = diff_mutate; f->storage.set_length = diff_resize;
}
static inline void diff_seal(diff_image *f)
{
    if (f->type == 2) { test_seal_footer(f->bytes + f->tail); return; }
    test_seal_header(f->bytes + 512); test_seal_footer(f->bytes);
    memcpy(f->bytes + f->tail, f->bytes, 512);
}
static inline unsigned char *diff_locator(diff_image *f, size_t slot)
{ return f->bytes + 512 + 576 + slot * 24; }
static inline void diff_set_locator(diff_image *f, size_t slot, const char *code,
                                    uint64_t offset, uint32_t space, uint32_t length)
{
    unsigned char *p = diff_locator(f, slot); memset(p, 0, 24);
    memcpy(p, code, 4); test_be32(p + 4, space); test_be32(p + 8, length);
    test_be64(p + 16, offset);
}
static inline size_t diff_block_start(const diff_image *f, size_t logical)
{ return f->blocks + (f->count - logical - 1) * f->stride; }
static inline int diff_init(diff_image *f, uint32_t type, uint64_t capacity, uint32_t block)
{
    memset(f, 0, sizeof(*f)); f->type = type; f->capacity = capacity; f->block = block;
    if (type == 2) {
        f->tail = (size_t)capacity; f->size = f->tail + 512; f->blocks = f->tail;
        f->bytes = malloc(f->size); if (f->bytes == NULL) return 0;
        for (size_t i = 0; i < f->tail; ++i) f->bytes[i] = diff_parent_byte(i);
        test_fixed_footer(f->bytes + f->tail, capacity);
    } else {
        f->count = (size_t)((capacity + block - 1) / block); f->table = 4096;
        f->bitmap = ((block / 512 + 7) / 8 + 511) / 512 * 512;
        f->stride = f->bitmap + block; f->blocks = 16384;
        /* A large standalone BAT can extend beyond the usual 16 KiB data start. */
        if (type == 3 && f->count > (f->blocks - f->table) / 4)
            f->blocks = f->table + ((f->count + 127) / 128) * 512;
        f->tail = f->blocks + f->stride * f->count + 512; f->size = f->tail + 512;
        f->bytes = calloc(1, f->size); if (f->bytes == NULL) return 0;
        test_fixed_footer(f->bytes, capacity); test_be32(f->bytes + 60, type);
        test_be64(f->bytes + 16, 512);
        memcpy(f->bytes + 512, "cxsparse", 8); test_be64(f->bytes + 520, UINT64_MAX);
        test_be64(f->bytes + 528, f->table); test_be32(f->bytes + 536, 0x10000);
        test_be32(f->bytes + 540, (uint32_t)f->count); test_be32(f->bytes + 544, block);
        if (type == 4) {
            /* Same opaque UUID as the frozen parent; distinct child UUID. */
            memcpy(f->bytes + 552, f->bytes + 68, 16); f->bytes[68] ^= 0x80;
            memset(f->bytes + 576, 0xdf, 512); /* Deliberately opaque name. */
            diff_set_locator(f, 0, "W2ku", 1536, 1024, 12);
            diff_set_locator(f, 1, "W2ru", 8192, 4096, 2);
            memset(f->bytes + 1536, 0xd8, 1024); memset(f->bytes + 8192, 0xff, 4096);
        }
        for (size_t i = 0; i < f->count; ++i) {
            size_t start = diff_block_start(f, i);
            test_be32(f->bytes + f->table + 4 * i,
                i % 3 == 1 ? UINT32_MAX : (uint32_t)(start / 512));
            for (size_t sector = 0; sector < block / 512; ++sector) {
                int present = type == 4 ? diff_child_present(i, sector) : diff_parent_present(i, sector);
                if (present) f->bytes[start + sector / 8] |= (unsigned char)(128u >> (sector % 8));
                for (size_t j = 0; j < 512; ++j) {
                    size_t within = sector * 512 + j; uint64_t off = i * (uint64_t)block + within;
                    unsigned char value = type == 4 ? diff_child_byte(off) : diff_parent_byte(off);
                    if (type == 4 && sector == 31) value = 0;
                    f->bytes[start + f->bitmap + within] = value;
                }
            }
            /* Bitmap padding is never a logical bit. */
            size_t raw = (block / 512 + 7) / 8;
            memset(f->bytes + start + raw, 0xee, f->bitmap - raw);
        }
        diff_seal(f);
    }
    diff_storage(f); return 1;
}
static inline unsigned char diff_expected(uint64_t off, uint32_t parent_type,
                                          uint32_t parent_block, uint32_t child_block)
{
    size_t cb = (size_t)(off / child_block), cs = (size_t)(off % child_block / 512);
    if (diff_child_present(cb, cs)) return cs == 31 ? 0 : diff_child_byte(off);
    if (parent_type == 2 || diff_parent_present((size_t)(off / parent_block),
                                               (size_t)(off % parent_block / 512)))
        return diff_parent_byte(off);
    return 0;
}
static inline vhd_differencing_options diff_options(dynamic_allocator *a)
{
    vhd_differencing_options o = { UINT64_C(2040000000000), 4194304, 100000,
        100000, 1024 * 1024, 16 * 1024 * 1024, { a, dynamic_allocate, dynamic_deallocate } };
    return o;
}
typedef struct diff_pair {
    diff_image parent, child;
    dynamic_allocator pa, ca;
    vhd_fixed_reader *fixed;
    vhd_dynamic_reader *dynamic;
    const vhd_parent_view *view;
    vhd_parent_binding binding;
    vhd_differencing_options options;
} diff_pair;
static inline int diff_pair_init(diff_pair *p, uint32_t type, uint64_t capacity,
                                 uint32_t parent_block, uint32_t child_block)
{
    memset(p, 0, sizeof(*p));
    if (!diff_init(&p->parent, type, capacity, parent_block) ||
        !diff_init(&p->child, 4, capacity, child_block)) return 0;
    if (type == 2) {
        vhd_fixed_options o = { capacity, { &p->pa, dynamic_allocate, dynamic_deallocate } };
        if (vhd_fixed_reader_open(&p->parent.storage, &o, &p->fixed).status != VHD_OK) return 0;
        if (vhd_parent_view_from_fixed(p->fixed, &p->view) != VHD_OK) return 0;
    } else {
        vhd_dynamic_options o = dynamic_options(&p->pa);
        if (vhd_dynamic_reader_open(&p->parent.storage, &o, &p->dynamic).status != VHD_OK) return 0;
        if (vhd_parent_view_from_dynamic(p->dynamic, &p->view) != VHD_OK) return 0;
    }
    p->binding = (vhd_parent_binding){ &p->child.storage, p->view, p,
        &p->child, &p->parent, 1, VHD_BINDING_STABLE };
    p->options = diff_options(&p->ca); return 1;
}
static inline void diff_pair_dispose(diff_pair *p)
{
    (void)vhd_fixed_reader_close(&p->fixed); (void)vhd_dynamic_reader_close(&p->dynamic);
    free(p->child.bytes); free(p->parent.bytes);
}
#endif
