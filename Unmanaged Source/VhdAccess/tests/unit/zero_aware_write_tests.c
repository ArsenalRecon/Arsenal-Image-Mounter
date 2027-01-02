#include "sparse_writer_test.h"

static vhd_io_result write_aware(sw_fixture *f, uint64_t off, const void *src, size_t n)
{
    size_t allocations = f->allocator.calls;
    vhd_io_result r = vhd_sparse_writer_write_zero_aware_at(f->writer, off, src, n);
    WT_CHECK(f->allocator.calls == allocations && !f->trace.calls[WT_RESIZE]);
    vhd_sparse_writer_diagnostics d = sw_diag(f);
    WT_CHECK(d.last_operation.operation == SW(WRITE_ZERO_AWARE));
    WT_CHECK(!d.last_operation.reclamation_attempted && !d.last_operation.reclaimed_bytes);
    return r;
}
static unsigned char *logical(sw_fixture *f)
{
    unsigned char *p = malloc((size_t)f->image.capacity); WT_CHECK(p != NULL);
    vhd_io_result r = vhd_sparse_writer_read_at(f->writer, 0, p, (size_t)f->image.capacity);
    WT_CHECK(r.status == VHD_OK && r.transferred == f->image.capacity);
    sw_reset(&f->trace); return p;
}
static void fresh(sw_fixture *f, const unsigned char *expected)
{
    WT_CHECK(vhd_sparse_writer_flush(f->writer) == VHD_OK);
    sw_close(f); WT_CHECK(vhd_crash_storage_crash(&f->crash) == VHD_OK);
    sw_reset(&f->trace); sw_open(f); sw_verify(f, expected);
}
static void absent(void)
{
    sw_fixture *f = sw_new(3, 8192, 4096, 0);
    f->options.max_allocated_extents = 0;
    f->options.max_request_append_bytes = f->options.max_session_append_bytes = 0;
    f->options.max_physical_length = f->image.size;
    sw_open(f); unsigned char zeros[8192] = {0};
    for (int i = 0; i < 3; ++i) {
        vhd_io_result r = write_aware(f, 1, zeros, sizeof(zeros) - 2);
        WT_CHECK(r.status == VHD_OK && r.transferred == sizeof(zeros) - 2 && !f->trace.count);
        WT_CHECK(sw_diag(f).state == SW(READY) && !sw_diag(f).accounting.session_append &&
                 !sw_diag(f).accounting.live_mappings);
        WT_CHECK(sw_diag(f).last_operation.mapping == SW(NO_NEW_CHANGE) &&
                 sw_diag(f).last_operation.persistence == SW(NO_NEW_CLAIM));
        WT_CHECK(f->crash.working_length == f->image.size &&
                 memcmp(f->crash.working_bytes, f->image.bytes, f->image.size) == 0);
    }
    unsigned char nonzero = 1;
    WT_CHECK(write_aware(f, 7, &nonzero, 1).status == VHD_OUT_OF_RANGE);
    WT_CHECK(!f->trace.count); sw_destroy(f);

    /* Allocated all-clear sectors also stay no-ops, even with no append budget. */
    f = sw_new(3, 4096, 4096, 0);
    test_be32(f->crash.working_bytes + f->image.table, (uint32_t)(diff_block_start(&f->image, 0) / 512));
    f->options.max_request_append_bytes = f->options.max_session_append_bytes = 0;
    f->options.max_physical_length = f->image.size; sw_open(f);
    for (int i = 0; i < 3; ++i) {
        WT_CHECK(write_aware(f, 511, zeros, 513).status == VHD_OK);
        WT_CHECK(!f->trace.calls[WT_WRITE] && !f->trace.calls[WT_FLUSH] &&
                 sw_diag(f).state == SW(READY) && sw_diag(f).accounting.live_mappings == 1);
    }
    fresh(f, zeros); sw_destroy(f);
}
static void mixed(void)
{
    for (int dirty = 0; dirty < 2; ++dirty) {
        sw_fixture *f = sw_new(3, 4096, 4096, 1);
        f->options.max_request_append_bytes = f->options.max_session_append_bytes = 0;
        f->options.max_physical_length = f->image.size; sw_open(f);
        unsigned char *expected = logical(f), input[514] = {0};
        size_t start = diff_block_start(&f->image, 0);
        if (dirty) {
            unsigned char x = 0x59;
            WT_CHECK(vhd_sparse_writer_write_at(f->writer, 0, &x, 1).status == VHD_OK);
            expected[0] = x; sw_reset(&f->trace);
        }
        /* A clear-only no-op preserves both Ready and an earlier Dirty state. */
        WT_CHECK(write_aware(f, 513, input, 1).status == VHD_OK);
        WT_CHECK(sw_diag(f).state == (dirty ? SW(DIRTY) : SW(READY)) && !f->trace.calls[WT_WRITE]);
        input[0] = 0xa7; /* Nonzero in present byte 511; remaining clear portions are zero. */
        sw_reset(&f->trace);
        vhd_io_result r = write_aware(f, 511, input, sizeof(input));
        WT_CHECK(r.status == VHD_OK && r.transferred == sizeof(input));
        memcpy(expected + 511, input, sizeof(input));
        WT_CHECK(f->trace.calls[WT_WRITE] == 1 && !f->trace.calls[WT_FLUSH] &&
                 f->crash.working_length == f->image.size && sw_diag(f).state == SW(DIRTY));
        WT_CHECK(memcmp(f->crash.working_bytes + start, f->image.bytes + start, f->image.bitmap) == 0);
        WT_CHECK(sw_diag(f).accounting.live_mappings == 1 && !sw_diag(f).accounting.session_append);
        sw_verify(f, expected); fresh(f, expected); free(expected); sw_destroy(f);
    }
    /* One nonzero byte at the far end of a clear portion still requires replacement. */
    sw_fixture *f = sw_new(3, 4096, 4096, 1); sw_open(f);
    unsigned char *expected = logical(f), input[514] = {0}; input[513] = 0x6d;
    vhd_io_result r = write_aware(f, 511, input, sizeof(input));
    WT_CHECK(r.status == VHD_OK && r.transferred == sizeof(input));
    memcpy(expected + 511, input, sizeof(input));
    WT_CHECK(f->crash.working_length == f->image.size + f->image.stride + 512 &&
             f->trace.calls[WT_FLUSH] == 3 && sw_diag(f).state == SW(READY));
    WT_CHECK(memcmp(f->crash.working_bytes + f->image.blocks, f->image.bytes + f->image.blocks,
                    f->image.size - f->image.blocks) == 0);
    sw_verify(f, expected); fresh(f, expected); free(expected); sw_destroy(f);
}
static void repopulate(void)
{
    sw_fixture *f = sw_new(3, 4096, 4096, 2);
    size_t start = diff_block_start(&f->image, 0);
    memset(f->crash.working_bytes + start + f->image.bitmap, 0, 4096); sw_open(f);
    WT_CHECK(vhd_sparse_writer_retire_zero_block(f->writer, 0).retired);
    size_t length = f->crash.working_length;
    unsigned char zeros[4096] = {0}, expected[4096] = {0};
    sw_reset(&f->trace);
    for (int i = 0; i < 3; ++i) {
        vhd_io_result r = write_aware(f, 0, zeros, sizeof(zeros));
        WT_CHECK(r.status == VHD_OK && r.transferred == sizeof(zeros) && !f->trace.count);
        WT_CHECK(sw_u32(f->crash.working_bytes + f->image.table) == UINT32_MAX &&
                 f->crash.working_length == length && !sw_diag(f).accounting.live_mappings);
    }
    unsigned char x = 0x5b;
    WT_CHECK(write_aware(f, 511, &x, 1).status == VHD_OK); expected[511] = x;
    WT_CHECK(sw_u32(f->crash.working_bytes + f->image.table) == length / 512 &&
             f->crash.working_length == length + f->image.stride + 512 &&
             f->trace.calls[WT_FLUSH] == 3 && sw_diag(f).accounting.live_mappings == 1);
    WT_CHECK(f->trace.events[f->trace.count - 2].offset == f->image.table &&
             f->trace.events[f->trace.count - 2].length == 4 &&
             f->trace.events[f->trace.count - 1].op == WT_FLUSH);
    sw_verify(f, expected);
    /* Clearing the final presence bit also retires the BAT mapping. Repeated
     * zeros remain allocation-free, and explicit retirement sees absence. */
    uint32_t entry = sw_u32(f->crash.working_bytes + f->image.table);
    for (int i = 0; i < 3; ++i) {
        sw_reset(&f->trace);
        WT_CHECK(write_aware(f, 0, zeros, sizeof(zeros)).status == VHD_OK);
        WT_CHECK(f->trace.calls[WT_FLUSH] == (i == 0 ? 4u : 0u) &&
                 f->crash.working_length == length + f->image.stride + 512);
        WT_CHECK(sw_u32(f->crash.working_bytes + f->image.table) == UINT32_MAX &&
                 f->crash.working_bytes[(size_t)entry * 512] == 0);
    }
    memset(expected, 0, sizeof(expected));
    WT_CHECK(!vhd_sparse_writer_retire_zero_block(f->writer, 0).retired);
    WT_CHECK(sw_diag(f).accounting.retired_units == 2 && !sw_diag(f).accounting.live_mappings);
    fresh(f, expected); sw_destroy(f);
}
static void preflight(void)
{
    unsigned char input[8192] = {0};
    for (int which = 0; which < 4; ++which) {
        sw_fixture *f = sw_new(3, 8192, 4096, 0);
        if (which == 0) f->options.max_request_bytes = 4096;
        if (which == 1) f->options.max_request_blocks = 1;
        sw_open(f);
        uint64_t off = which == 2 ? 8191 : which == 3 ? UINT64_MAX : 0;
        size_t n = which >= 2 ? 2 : sizeof(input);
        vhd_io_result r = write_aware(f, off, input, n);
        WT_CHECK(r.status == VHD_OUT_OF_RANGE && !r.transferred && !f->trace.count);
        sw_destroy(f);
    }
    /* A later required allocation must reject the entire request before an
     * earlier eligible in-place write, including each append/mapping cap. */
    input[0] = 0x23; input[4096] = 0x45;
    for (int which = 0; which < 4; ++which) {
        sw_fixture *f = sw_new(3, 8192, 4096, 1);
        test_be32(f->crash.working_bytes + f->image.table + 4, UINT32_MAX);
        if (which == 0) f->options.max_request_append_bytes = 0;
        if (which == 1) f->options.max_session_append_bytes = 0;
        if (which == 2) f->options.max_physical_length = f->image.size;
        if (which == 3) f->options.max_allocated_extents = 1;
        sw_open(f);
        vhd_io_result r = write_aware(f, 0, input, 4097);
        WT_CHECK(r.status == VHD_OUT_OF_RANGE && !r.transferred &&
                 !f->trace.calls[WT_WRITE] && !f->trace.calls[WT_FLUSH] && sw_diag(f).state == SW(READY));
        WT_CHECK(f->crash.working_length == f->image.size &&
                 memcmp(f->crash.working_bytes + f->image.blocks, f->image.bytes + f->image.blocks,
                        f->image.size - f->image.blocks) == 0);
        sw_destroy(f);
    }
    sw_fixture *f = sw_new(3, 8192, 4096, 1); sw_open(f);
    f->trace.selected = WT_READ; f->trace.fail_at = 2; f->trace.failure = VHD_IO_ERROR;
    WT_CHECK(write_aware(f, 0, input, sizeof(input)).status == VHD_IO_ERROR);
    WT_CHECK(!sw_diag(f).last_operation.logical_transferred && !f->trace.calls[WT_WRITE] &&
             !f->trace.calls[WT_FLUSH] && sw_diag(f).state == SW(READY)); sw_destroy(f);
}
static void failures(void)
{
    unsigned char x = 0x7b;
    sw_fixture *good = sw_new(3, 4096, 4096, 1); sw_open(good);
    WT_CHECK(write_aware(good, 513, &x, 1).status == VHD_OK);
    size_t calls = good->trace.count; sw_destroy(good);
    for (int dirty = 0; dirty < 2; ++dirty) for (size_t cut = 1; cut <= calls; ++cut) {
        sw_fixture *f = sw_new(3, 4096, 4096, 1); sw_open(f);
        if (dirty) {
            WT_CHECK(vhd_sparse_writer_write_at(f->writer, 0, &x, 1).status == VHD_OK);
            sw_reset(&f->trace);
        }
        f->trace.fail_global = cut; f->trace.failure = VHD_IO_ERROR;
        vhd_io_result r = write_aware(f, 513, &x, 1);
        WT_CHECK(r.status == VHD_IO_ERROR && !r.transferred && f->trace.count == cut);
        int effect = f->trace.calls[WT_WRITE] != 0 || f->trace.calls[WT_FLUSH] != 0;
        vhd_sparse_writer_diagnostics d = sw_diag(f);
        WT_CHECK(d.state == (effect ? SW(FAILED) : dirty ? SW(DIRTY) : SW(READY)));
        WT_CHECK(d.accounting.live_mappings == 1 && !d.accounting.retired_units);
        if (effect) {
            WT_CHECK(write_aware(f, UINT64_MAX, NULL, 0).status == VHD_INVALID_ARGUMENT);
            WT_CHECK(f->trace.count == cut);
            vhd_sparse_writer_diagnostics after = sw_diag(f);
            WT_CHECK(memcmp(&after.terminal_cause, &d.terminal_cause, sizeof(d.terminal_cause)) == 0);
        }
        sw_destroy(f);
    }
    /* Ordinary in-place errors retain confirmed caller prefixes, including zero
     * bytes in clear sectors; no metadata/barrier callback follows the error. */
    unsigned char mixed_input[2] = {0x41, 0};
    for (size_t prefix = 0; prefix <= 2; ++prefix) {
        sw_fixture *f = sw_new(3, 4096, 4096, 1); sw_open(f);
        f->trace.selected = WT_WRITE; f->trace.fail_at = 1;
        f->trace.effect = f->trace.reported = prefix; f->trace.failure = VHD_IO_ERROR;
        vhd_io_result r = write_aware(f, 511, mixed_input, sizeof(mixed_input));
        WT_CHECK(r.status == VHD_IO_ERROR && r.transferred == prefix && sw_diag(f).state == SW(FAILED));
        WT_CHECK(f->trace.calls[WT_WRITE] == 1 && !f->trace.calls[WT_FLUSH]); sw_destroy(f);
    }
    sw_fixture *f = sw_new(3, 4096, 4096, 1); sw_open(f); f->trace.short_limit = 7;
    WT_CHECK(write_aware(f, 513, &x, 1).status == VHD_OK); sw_destroy(f);
}
static void compound(void)
{
    for (int earlier_effect = 0; earlier_effect < 2; ++earlier_effect) for (int dirty = 0; dirty < 2; ++dirty) {
        sw_fixture *f = sw_new(3, 8192, 4096, 1);
        if (!earlier_effect) test_be32(f->crash.working_bytes + f->image.table, UINT32_MAX);
        size_t second = diff_block_start(&f->image, 1);
        f->crash.working_bytes[second] |= 1; /* Untouched present sector 7 needs assembly. */
        memset(f->crash.working_bytes + second + f->image.bitmap + 7 * 512, 0x69, 512);
        sw_open(f); unsigned char input[8192] = {0}, x = 0x25;
        if (dirty) {
            WT_CHECK(vhd_sparse_writer_write_at(f->writer, 4096, &x, 1).status == VHD_OK);
            sw_reset(&f->trace);
        }
        if (earlier_effect) input[0] = x;
        input[4096 + 513] = 0x57;
        /* Complete plan: 1 or 2 bitmap reads; then replacement bitmap and its
         * preserved present sector. Fail only that final source read. */
        f->trace.selected = WT_READ; f->trace.fail_at = earlier_effect ? 4 : 3;
        f->trace.effect = f->trace.reported = 7; f->trace.failure = VHD_IO_ERROR;
        vhd_io_result r = write_aware(f, 0, input, 4096 + 514);
        WT_CHECK(r.status == VHD_IO_ERROR && r.transferred == 4096);
        WT_CHECK(sw_diag(f).state == (earlier_effect ? SW(FAILED) : dirty ? SW(DIRTY) : SW(READY)));
        WT_CHECK(f->trace.calls[WT_WRITE] == (earlier_effect ? 1u : 0u) && !f->trace.calls[WT_FLUSH]);
        sw_destroy(f);
    }
}
static void revoke(sw_trace *trace, const sw_event *event)
{
    if (event->op == WT_READ) ((vhd_sparse_writer_binding *)trace->observer)->state = VHD_BINDING_REVOKED;
}
static void exclusions(void)
{
    unsigned char zero = 0;
    WT_CHECK(vhd_sparse_writer_write_zero_aware_at(NULL, 0, &zero, 1).status == VHD_INVALID_ARGUMENT);
    sw_fixture *f = sw_new(3, 4608, 4096, 2); sw_open(f);
    WT_CHECK(write_aware(f, 4096, &zero, 1).status == VHD_NOT_SUPPORTED && !f->trace.count);
    unsigned char zeros[2] = {0};
    WT_CHECK(write_aware(f, 4095, zeros, sizeof(zeros)).status == VHD_NOT_SUPPORTED && !f->trace.count);
    WT_CHECK(write_aware(f, 4608, NULL, 0).status == VHD_OK && !f->trace.count);
    WT_CHECK(write_aware(f, 0, NULL, 1).status == VHD_INVALID_ARGUMENT && !f->trace.count);
    WT_CHECK(write_aware(f, 0, &zero, 1).status == VHD_OK);
    size_t tail = diff_block_start(&f->image, 1);
    WT_CHECK(f->crash.working_length == f->image.size &&
             memcmp(f->crash.working_bytes + tail, f->image.bytes + tail, f->image.stride) == 0);
    sw_destroy(f);
    for (int which = 0; which < 3; ++which) {
        f = sw_new(3, 4096, 4096, which == 2 ? 1 : 0); sw_open(f);
        if (which == 0) f->binding.state = VHD_BINDING_REVOKED;
        if (which == 1) ++f->trace.storage.max_transfer;
        if (which == 2) { f->trace.observe = revoke; f->trace.observer = &f->binding; }
        WT_CHECK(write_aware(f, 513, &zero, 1).status == (which == 1 ? VHD_INVALID_BACKEND : VHD_INVALID_BINDING));
        WT_CHECK(sw_diag(f).state == SW(FAILED) && !f->trace.calls[WT_WRITE] && !f->trace.calls[WT_FLUSH]);
        if (which != 2) WT_CHECK(!f->trace.count);
        sw_destroy(f);
    }
    test_chain *t = calloc(1, sizeof(*t));
    WT_CHECK(t != NULL && chain_init(t, 0, 4096, 2, 4096, 4096, 4096));
    f = sw_new(4, 4096, 4096, 2);
    f->binding.identity_domain = t; f->binding.ancestors = &t->binding;
    memcpy(f->crash.working_bytes + 552, t->images[0].f.bytes + t->images[0].f.tail + 68, 16);
    test_seal_header(f->crash.working_bytes + 512); sw_open(f);
    size_t parent_calls = chain_calls(t);
    WT_CHECK(write_aware(f, 0, &zero, 1).status == VHD_NOT_SUPPORTED && !f->trace.count);
    WT_CHECK(parent_calls == chain_calls(t) && chain_preserved(t));
    sw_destroy(f); chain_dispose(t); free(t);
}
int main(int argc, char **argv)
{
    const char *names[] = {"absent", "mixed", "repopulate", "preflight", "failures", "compound", "exclusions"};
    void (*const cases[])(void) = {absent, mixed, repopulate, preflight, failures, compound, exclusions};
    if (argc != 2) return 2;
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); ++i) if (strcmp(argv[1], names[i]) == 0) {
        cases[i](); printf("zero_aware_write.%s passed\n", names[i]); return 0;
    }
    return 2;
}
