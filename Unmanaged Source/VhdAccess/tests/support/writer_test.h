#ifndef VHD_WRITER_TEST_H
#define VHD_WRITER_TEST_H
#include <stdio.h>
#include "fixed_fixture.h"
#include "memory_storage.h"
#include "fault_storage.h"
#include "crash_storage.h"
#include "vhd/fixed_writer.h"

#define WT_CHECK(expression) do { if (!(expression)) { \
    fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #expression); abort(); \
} } while (0)

#define WT_CAPACITY 4096u
#define WT_LENGTH (WT_CAPACITY + 512u)
typedef struct wt_allocator {
    size_t calls, frees, live, peak, size;
    int fail;
} wt_allocator;
static inline void *wt_allocate(void *ctx, size_t size)
{
    wt_allocator *a = (wt_allocator *)ctx;
    void *p;
    ++a->calls; a->size = size;
    WT_CHECK(a->live == 0 && size != 0);
    if (a->fail) return NULL;
    p = malloc(size); WT_CHECK(p != NULL);
    memset(p, 0xa7, size); a->live = size;
    if (a->peak < a->live) a->peak = a->live;
    return p;
}
static inline void wt_free(void *ctx, void *p)
{
    wt_allocator *a = (wt_allocator *)ctx;
    WT_CHECK(p != NULL && a->live != 0);
    ++a->frees; a->live = 0; free(p);
}
static inline vhd_fixed_writer_options wt_options(wt_allocator *a, vhd_flush_scope scope)
{
    vhd_fixed_writer_options o = { 0 };
    o.max_virtual_size = UINT64_MAX; o.max_writer_bytes = UINT64_MAX;
    o.max_request_bytes = UINT64_MAX; o.allocator.context = a;
    o.allocator.allocate = wt_allocate; o.allocator.deallocate = wt_free;
    o.accepted_flush_scope = scope;
    o.mutation_authorized = 1; o.relationships_safe = 1;
    o.storage_contract = VHD_FIXED_WRITER_IN_PLACE_V1;
    return o;
}
static inline void wt_image(unsigned char *bytes)
{
    for (size_t i = 0; i < WT_CAPACITY; ++i) bytes[i] = test_payload_byte(i);
    test_fixed_footer(bytes + WT_CAPACITY, WT_CAPACITY);
    bytes[WT_CAPACITY + 84] = 0;
    test_seal_footer(bytes + WT_CAPACITY);
}

typedef enum wt_op { WT_READ, WT_WRITE, WT_FLUSH, WT_LENGTH_QUERY, WT_RESIZE, WT_OPS } wt_op;
typedef enum wt_phase { WT_PREPARE, WT_ATTEMPT, WT_RESULT, WT_COMPLETE, WT_FAILURE } wt_phase;
typedef struct wt_event {
    wt_phase phase; wt_op op; uint64_t offset; size_t length; vhd_io_result result;
} wt_event;
/* This intentionally adversarial test wrapper is NOT an admitted backend.
 * It leaves the existing pre-callback fault wrapper and crash model unchanged. */
typedef struct wt_storage {
    vhd_storage storage;
    const vhd_storage *inner;
    size_t calls[WT_OPS], trace_count, trace_limit;
    wt_event trace[1024];
    vhd_fixed_writer_record operations[32];
    size_t operation_count;
    wt_op selected;
    size_t fail_at, effect, reported, short_limit;
    vhd_status injected_status;
    int corrupt_outside, corrupt_length, hide_reads;
} wt_storage;
static inline int wt_push(wt_storage *s, wt_phase phase, wt_op op,
                           uint64_t offset, size_t length, vhd_io_result result)
{
    wt_event *e;
    if (s->trace_count >= s->trace_limit) return 0;
    e = &s->trace[s->trace_count++];
    e->phase = phase; e->op = op; e->offset = offset; e->length = length; e->result = result;
    return 1;
}
static inline int wt_attempt(wt_storage *s, wt_op op, uint64_t offset, size_t length)
{
    const vhd_io_result empty = { VHD_OK, 0 };
    WT_CHECK(wt_push(s, WT_ATTEMPT, op, offset, length, empty));
    ++s->calls[op];
    return s->fail_at != 0 && s->selected == op && s->calls[op] == s->fail_at;
}
static inline vhd_io_result wt_io(wt_storage *s, wt_op op, uint64_t offset,
                                  void *read_buffer, const void *write_buffer, size_t length)
{
    int inject = wt_attempt(s, op, offset, length);
    size_t n = inject ? s->effect : length;
    vhd_io_result r = { VHD_OK, 0 };
    WT_CHECK(n <= length);
    if (!inject && s->short_limit != 0 && n > s->short_limit) n = s->short_limit;
    if (n != 0) {
        if (op == WT_WRITE) r = vhd_storage_write_at(s->inner, offset, write_buffer, n);
        else r = vhd_storage_read_at(s->inner, offset, read_buffer, n);
        WT_CHECK(r.status == VHD_OK && r.transferred == n);
    }
    if (op == WT_READ && s->hide_reads && n != 0) memset(read_buffer, 0xee, n);
    if (op == WT_WRITE && s->corrupt_outside) {
        unsigned char bad = 0;
        WT_CHECK(offset != 0);
        WT_CHECK(vhd_storage_write_at(s->inner, offset - 1, &bad, 1).status == VHD_OK);
    }
    if (op == WT_WRITE && s->corrupt_length)
        WT_CHECK(vhd_storage_set_length(s->inner, WT_LENGTH - 1) == VHD_OK);
    if (inject) { r.status = s->injected_status; r.transferred = s->reported; }
    WT_CHECK(wt_push(s, WT_RESULT, op, offset, length, r));
    return r;
}
static inline vhd_io_result wt_read(void *ctx, uint64_t off, void *buf, size_t n)
{ return wt_io((wt_storage *)ctx, WT_READ, off, buf, NULL, n); }
static inline vhd_io_result wt_write(void *ctx, uint64_t off, const void *buf, size_t n)
{ return wt_io((wt_storage *)ctx, WT_WRITE, off, NULL, buf, n); }
static inline vhd_status wt_flush(void *ctx)
{
    wt_storage *s = (wt_storage *)ctx;
    vhd_io_result r = { VHD_OK, 0 };
    r.status = wt_attempt(s, WT_FLUSH, 0, 0) ? s->injected_status : vhd_storage_flush(s->inner);
    WT_CHECK(wt_push(s, WT_RESULT, WT_FLUSH, 0, 0, r)); return r.status;
}
static inline vhd_status wt_length(void *ctx, uint64_t *length)
{
    wt_storage *s = (wt_storage *)ctx;
    vhd_io_result r = { VHD_OK, 0 };
    r.status = wt_attempt(s, WT_LENGTH_QUERY, 0, 0) ? s->injected_status :
        vhd_storage_get_length(s->inner, length);
    WT_CHECK(wt_push(s, WT_RESULT, WT_LENGTH_QUERY, 0, 0, r)); return r.status;
}
static inline vhd_status wt_resize(void *ctx, uint64_t length)
{
    wt_storage *s = (wt_storage *)ctx;
    (void)wt_attempt(s, WT_RESIZE, length, 0);
    fputs("writer must never resize\n", stderr); abort();
}
static inline void wt_reset(wt_storage *s)
{
    memset(s->calls, 0, sizeof(s->calls)); s->trace_count = 0; s->trace_limit = 1024;
    s->operation_count = 0; s->fail_at = 0; s->effect = 0; s->reported = 0; s->short_limit = 0;
    s->corrupt_outside = 0; s->corrupt_length = 0; s->hide_reads = 0;
}
static inline void wt_wrap(wt_storage *s, const vhd_storage *inner, size_t max_transfer)
{
    memset(s, 0, sizeof(*s)); s->inner = inner; s->storage = *inner;
    s->storage.context = s; s->storage.max_transfer = max_transfer;
    s->storage.read_at = wt_read; s->storage.get_length = wt_length;
    s->storage.write_at = inner->write_at ? wt_write : NULL;
    s->storage.flush = inner->flush ? wt_flush : NULL;
    s->storage.set_length = inner->set_length ? wt_resize : NULL;
    wt_reset(s);
}
static inline void wt_fault(wt_storage *s, wt_op op, size_t ordinal,
                            vhd_status status, size_t effect, size_t reported)
{
    wt_reset(s); s->selected = op; s->fail_at = ordinal;
    s->injected_status = status; s->effect = effect; s->reported = reported;
}
static inline void wt_prepare(wt_storage *s, wt_op op, uint64_t off, size_t n)
{
    const vhd_io_result empty = { VHD_OK, 0 };
    WT_CHECK(wt_push(s, WT_PREPARE, op, off, n, empty));
}
static inline void wt_complete(wt_storage *s, wt_op op, uint64_t off, size_t n,
                               vhd_io_result result, const vhd_fixed_writer *writer)
{
    vhd_fixed_writer_diagnostics d;
    WT_CHECK(s->operation_count < 32);
    WT_CHECK(vhd_fixed_writer_get_diagnostics(writer, &d) == VHD_OK);
    s->operations[s->operation_count++] = d.last_operation;
    WT_CHECK(wt_push(s, result.status == VHD_OK ? WT_COMPLETE : WT_FAILURE, op, off, n, result));
}
static inline vhd_fixed_writer_diagnostics wt_diag(vhd_fixed_writer *w)
{
    vhd_fixed_writer_diagnostics d;
    WT_CHECK(vhd_fixed_writer_get_diagnostics(w, &d) == VHD_OK); return d;
}
static inline int wt_equal(const vhd_storage *s, const unsigned char *expected)
{
    unsigned char actual[WT_LENGTH]; uint64_t length = 0;
    vhd_io_result r;
    if (vhd_storage_get_length(s, &length) != VHD_OK || length != WT_LENGTH) return 0;
    r = vhd_storage_read_exact(s, 0, actual, sizeof(actual));
    return r.status == VHD_OK && r.transferred == sizeof(actual) &&
        memcmp(actual, expected, sizeof(actual)) == 0;
}
typedef struct wt_fixture {
    unsigned char initial[WT_LENGTH];
    vhd_memory_storage memory;
    wt_storage io;
    wt_allocator allocator;
    vhd_fixed_writer_options options;
    vhd_fixed_writer *writer;
} wt_fixture;
static inline void wt_init(wt_fixture *f, size_t transfer)
{
    memset(f, 0, sizeof(*f)); wt_image(f->initial);
    WT_CHECK(vhd_memory_storage_init(&f->memory, WT_LENGTH) == VHD_OK);
    WT_CHECK(vhd_storage_write_exact(&f->memory.storage, 0, f->initial, WT_LENGTH).status == VHD_OK);
    wt_wrap(&f->io, &f->memory.storage, transfer);
    f->options = wt_options(&f->allocator, VHD_FLUSH_VOLATILE);
}
static inline void wt_open(wt_fixture *f)
{
    vhd_fixed_writer_record r = vhd_fixed_writer_open(&f->io.storage, &f->options, &f->writer);
    WT_CHECK(r.status == VHD_OK && r.check == VHD_FIXED_WRITER_CHECK_NONE);
    WT_CHECK(r.state_after == VHD_FIXED_WRITER_READY && r.callback_issued == 0);
    WT_CHECK(f->io.calls[WT_WRITE] == 0 && f->io.calls[WT_FLUSH] == 0 && f->io.calls[WT_RESIZE] == 0);
    wt_reset(&f->io);
}
static inline void wt_destroy(wt_fixture *f)
{
    size_t calls[WT_OPS];
    memcpy(calls, f->io.calls, sizeof(calls));
    WT_CHECK(vhd_fixed_writer_close(&f->writer) == VHD_OK && f->writer == NULL);
    WT_CHECK(memcmp(calls, f->io.calls, sizeof(calls)) == 0 && f->allocator.live == 0);
    vhd_memory_storage_destroy(&f->memory);
}
#endif
