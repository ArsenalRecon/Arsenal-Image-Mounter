#ifndef VHD_TEST_SPARSE_WRITER_H
#define VHD_TEST_SPARSE_WRITER_H
#include "chain_fixture.h"
#include "writer_test.h"
#include "vhd/sparse_writer.h"
#define SW(x) VHD_SPARSE_WRITER_##x

typedef struct sw_event { wt_op op; uint64_t offset; size_t length; vhd_io_result result; } sw_event;
typedef struct sw_trace sw_trace;
struct sw_trace {
    vhd_storage storage;
    const vhd_storage *inner;
    sw_event *events;
    size_t count, capacity, calls[WT_OPS], fail_global, fail_at, effect, reported, short_limit;
    wt_op selected;
    vhd_status failure;
    vhd_crash_storage *crash;
    int persist_failure, length_mismatch, hide_reads, collateral;
    void (*observe)(sw_trace *, const sw_event *);
    void *observer;
};
static inline int sw_log(sw_trace *t, sw_event event)
{
    if (t->count == t->capacity) return 0;
    t->events[t->count++] = event;
    if (t->observe != NULL) t->observe(t, &event);
    return 1;
}
static inline int sw_attempt(sw_trace *t, wt_op op)
{
    ++t->calls[op];
    return (t->fail_at != 0 && t->selected == op && t->calls[op] == t->fail_at) ||
           (t->fail_global != 0 && t->count + 1 == t->fail_global);
}
static inline vhd_io_result sw_transfer(sw_trace *t, wt_op op, uint64_t off, void *dst, const void *src, size_t n)
{
    int fault = sw_attempt(t, op);
    size_t amount = fault ? (t->effect < n ? t->effect : n) : n;
    vhd_io_result r = {VHD_OK, 0};
    if (!fault && t->short_limit != 0 && amount > t->short_limit) amount = t->short_limit;
    if (amount != 0) r = op == WT_WRITE ? vhd_storage_write_at(t->inner, off, src, amount) :
                                        vhd_storage_read_at(t->inner, off, dst, amount);
    if (fault) r = (vhd_io_result){ t->failure, t->reported == SIZE_MAX ? amount : t->reported };
    if (op == WT_READ && t->hide_reads && r.transferred <= n) memset(dst, 0xee, r.transferred);
    if (op == WT_WRITE && t->collateral && off != 0) {
        unsigned char x = 0x6b; WT_CHECK(vhd_storage_write_at(t->inner, off - 1, &x, 1).status == VHD_OK);
    }
    WT_CHECK(sw_log(t, (sw_event){op, off, n, r})); return r;
}
static inline vhd_io_result sw_read(void *ctx, uint64_t off, void *p, size_t n)
{ return sw_transfer(ctx, WT_READ, off, p, NULL, n); }
static inline vhd_io_result sw_write(void *ctx, uint64_t off, const void *p, size_t n)
{ return sw_transfer(ctx, WT_WRITE, off, NULL, p, n); }
static inline vhd_status sw_flush(void *ctx)
{
    sw_trace *t = ctx; int fault = sw_attempt(t, WT_FLUSH);
    if (fault && t->crash != NULL && t->persist_failure != 0) {
        size_t n = t->crash->working_length;
        if (t->persist_failure == 1) {
            size_t dirty = 0, persisted = 0;
            for (size_t i = 0; i < n; ++i)
                if (t->crash->working_bytes[i] != t->crash->durable_bytes[i]) ++dirty;
            for (size_t i = 0; i < n && persisted < dirty / 2; ++i)
                if (t->crash->working_bytes[i] != t->crash->durable_bytes[i]) {
                    WT_CHECK(vhd_crash_storage_persist_range(t->crash, i, 1) == VHD_OK); ++persisted;
                }
        } else {
            WT_CHECK(vhd_crash_storage_persist_range(t->crash, 0, n) == VHD_OK);
            WT_CHECK(vhd_crash_storage_persist_length(t->crash) == VHD_OK);
        }
    }
    vhd_status s = fault ? t->failure : vhd_storage_flush(t->inner);
    WT_CHECK(sw_log(t, (sw_event){ WT_FLUSH, 0, 0, {s, 0} })); return s;
}
static inline vhd_status sw_length(void *ctx, uint64_t *out)
{
    sw_trace *t = ctx; int fault = sw_attempt(t, WT_LENGTH_QUERY);
    vhd_status s = fault ? t->failure : vhd_storage_get_length(t->inner, out);
    if (s == VHD_OK && t->length_mismatch) ++*out;
    WT_CHECK(sw_log(t, (sw_event){WT_LENGTH_QUERY, 0, 0, {s, 0}})); return s;
}
static inline vhd_status sw_resize(void *ctx, uint64_t n)
{ sw_trace *t = ctx; ++t->calls[WT_RESIZE]; (void)n; WT_CHECK(0); return VHD_IO_ERROR; }
static inline void sw_reset(sw_trace *t)
{
    t->count = 0; memset(t->calls, 0, sizeof(t->calls)); t->fail_global = 0; t->fail_at = 0;
    t->effect = 0; t->reported = 0; t->short_limit = 0; t->failure = VHD_INJECTED_FAILURE;
    t->length_mismatch = 0; t->persist_failure = 0; t->hide_reads = 0; t->collateral = 0;
    t->observe = NULL; t->observer = NULL;
}
static inline void sw_wrap(sw_trace *t, const vhd_storage *inner, size_t transfer)
{
    memset(t, 0, sizeof(*t)); t->inner = inner; t->storage = *inner;
    t->storage.context = t; t->storage.max_transfer = transfer;
    t->storage.read_at = sw_read; t->storage.write_at = inner->write_at ? sw_write : NULL;
    t->storage.flush = inner->flush ? sw_flush : NULL; t->storage.get_length = sw_length;
    t->storage.set_length = inner->set_length ? sw_resize : NULL;
    t->capacity = 65536; t->events = malloc(t->capacity * sizeof(*t->events)); WT_CHECK(t->events != NULL); sw_reset(t);
}
static inline uint32_t sw_u32(const unsigned char *p)
{ return (uint32_t)p[0] * 16777216u + (uint32_t)p[1] * 65536u + (uint32_t)p[2] * 256u + p[3]; }
static inline vhd_sparse_writer_options sw_options(chain_allocator *a, uint32_t type, vhd_flush_scope scope)
{
    vhd_sparse_writer_options o = {0};
    o.disk_type = type; o.mutation_authorized = 1; o.relationships_safe = 1;
    o.storage_contract = SW(ORDERED_APPEND_V1); o.barrier_contract = SW(ORDERED_REPLACEMENT_BARRIERS_V1);
    o.accepted_flush_scope = scope; o.max_virtual_size = UINT64_C(2040000000000);
    o.max_block_size = 4194304; o.max_bat_entries = 100000; o.max_allocated_extents = 100000;
    o.max_locator_payload_bytes = 1024 * 1024; o.max_parent_links = 128;
    o.max_writer_bytes = 64 * 1024 * 1024; o.max_total_bytes = 128 * 1024 * 1024;
    o.max_request_bytes = 32 * 1024 * 1024; o.max_request_blocks = 1024;
    o.max_target_scan_bytes = UINT64_MAX; o.max_physical_length = INT64_MAX;
    o.max_request_append_bytes = UINT64_MAX; o.max_session_append_bytes = UINT64_MAX;
    o.ancestors = chain_options(a); o.allocator = o.ancestors.allocator; return o;
}
/* Convert the independent DR/DF recipe into a qualified target: only physically
 * zero clear sectors. Existing reader fixtures are unchanged and still poison
 * their clear payloads. mode 0 absent, 1 mixed sector 0 present, 2 fully present. */
static inline void sw_pattern(diff_image *f, int mode)
{
    f->bytes[84] = 0;
    for (size_t b = 0; b < f->count; ++b) {
        size_t start = diff_block_start(f, b);
        test_be32(f->bytes + f->table + b * 4, mode == 0 ? UINT32_MAX : (uint32_t)(start / 512));
        memset(f->bytes + start, 0, f->stride);
        for (size_t s = 0; s < f->block / 512; ++s) if (mode == 2 || (mode == 1 && s == 0)) {
            f->bytes[start + s / 8] |= (unsigned char)(128u >> (s % 8));
            for (size_t j = 0; j < 512; ++j) f->bytes[start + f->bitmap + s * 512 + j] = diff_child_byte(b * (uint64_t)f->block + s * 512 + j);
        }
    }
    diff_seal(f);
}
typedef struct sw_fixture {
    diff_image image;
    vhd_crash_storage crash;
    sw_trace trace;
    chain_allocator allocator;
    vhd_sparse_writer_options options;
    vhd_sparse_writer_binding binding;
    vhd_sparse_writer *writer;
} sw_fixture;
static inline sw_fixture *sw_new(uint32_t type, uint64_t capacity, uint32_t block, int mode)
{
    sw_fixture *f = calloc(1, sizeof(*f)); WT_CHECK(f != NULL);
    WT_CHECK(diff_init(&f->image, type, capacity, block)); sw_pattern(&f->image, mode);
    WT_CHECK(vhd_crash_storage_init(&f->crash, f->image.size + (f->image.stride + 512) * 6 + 1024 * 1024, f->image.bytes, f->image.size) == VHD_OK);
    sw_wrap(&f->trace, &f->crash.storage, 4096); f->trace.crash = &f->crash;
    f->options = sw_options(&f->allocator, type, VHD_FLUSH_VOLATILE);
    f->binding = (vhd_sparse_writer_binding){ &f->trace.storage, f, f, NULL, 11, VHD_BINDING_STABLE };
    return f;
}
static inline vhd_sparse_writer_record sw_open_result(sw_fixture *f)
{ return vhd_sparse_writer_open(&f->trace.storage, &f->binding, &f->options, &f->writer); }
static inline void sw_open(sw_fixture *f)
{
    vhd_sparse_writer_record r = sw_open_result(f);
    if (r.status != VHD_OK) fprintf(stderr,"open: status %d check %d phase %d field %d DR %d DF %d\n",r.status,r.check,r.phase,r.field,r.dynamic_check,r.differencing_check);
    WT_CHECK(r.status == VHD_OK && f->writer != NULL);
    WT_CHECK(f->trace.calls[WT_WRITE] == 0 && f->trace.calls[WT_FLUSH] == 0 && f->trace.calls[WT_RESIZE] == 0);
    sw_reset(&f->trace);
}
static inline vhd_sparse_writer_diagnostics sw_diag(sw_fixture *f)
{
    vhd_sparse_writer_diagnostics d; WT_CHECK(vhd_sparse_writer_get_diagnostics(f->writer, &d) == VHD_OK); return d;
}
static inline void sw_close(sw_fixture *f)
{
    size_t calls = f->trace.count; WT_CHECK(vhd_sparse_writer_close(&f->writer) == VHD_OK);
    WT_CHECK(f->trace.count == calls && f->allocator.used == 0 && !f->allocator.bad);
}
static inline void sw_destroy(sw_fixture *f)
{
    sw_close(f); free(f->trace.events); vhd_crash_storage_destroy(&f->crash); free(f->image.bytes); free(f);
}
/* Independent structural + logical oracle. No production BAT/bitmap helper. */
static inline void sw_verify(sw_fixture *f, const unsigned char *logical)
{
    const unsigned char *p = f->crash.working_bytes;
    size_t length = f->crash.working_length;
    WT_CHECK(length % 512 == 0 && memcmp(p, p + length - 512, 512) == 0);
    WT_CHECK(memcmp(p, f->image.bytes, f->image.table) == 0);
    for (size_t b = 0; b < f->image.count; ++b) {
        uint32_t e = sw_u32(p + f->image.table + b * 4);
        if (e == UINT32_MAX) continue;
        uint64_t start = (uint64_t)e * 512;
        WT_CHECK(start >= 512 && start + f->image.stride <= length - 512);
        for (size_t s = 0; s < f->image.block / 512; ++s) {
            int bit = (p[start + s / 8] & (128u >> (s % 8))) != 0;
            for (size_t j = 0; j < 512; ++j) {
                uint64_t off = b * (uint64_t)f->image.block + s * 512 + j;
                unsigned char actual = p[start + f->image.bitmap + s * 512 + j];
                if (!bit) WT_CHECK(actual == 0);
                else if (off < f->image.capacity && logical != NULL) WT_CHECK(actual == logical[off]);
            }
        }
    }
    if (logical != NULL && f->writer != NULL) {
        unsigned char *got = malloc((size_t)f->image.capacity); WT_CHECK(got != NULL);
        vhd_io_result r = vhd_sparse_writer_read_at(f->writer, 0, got, (size_t)f->image.capacity);
        WT_CHECK(r.status == VHD_OK && r.transferred == f->image.capacity);
        WT_CHECK(memcmp(got, logical, (size_t)f->image.capacity) == 0); free(got);
    }
}
#endif
