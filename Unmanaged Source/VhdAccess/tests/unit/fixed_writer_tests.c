#include "writer_test.h"

static void expect_rejected(wt_fixture *f, vhd_status status, vhd_fixed_writer_check check)
{
    vhd_fixed_writer *out = NULL;
    unsigned char before[WT_LENGTH];
    vhd_fixed_writer_record r;
    memcpy(before, f->memory.data, sizeof(before));
    r = vhd_fixed_writer_open(&f->io.storage, &f->options, &out);
    WT_CHECK(r.status == status && r.check == check);
    WT_CHECK(out == NULL && f->allocator.live == 0);
    WT_CHECK(f->io.calls[WT_WRITE] == 0 && f->io.calls[WT_FLUSH] == 0 && f->io.calls[WT_RESIZE] == 0);
    WT_CHECK(wt_equal(&f->memory.storage, before));
}

static void owning_output(void)
{
    wt_fixture f;
    vhd_fixed_writer *sentinel = (vhd_fixed_writer *)(uintptr_t)1;
    wt_init(&f, 128);
    for (int live = 0; live < 2; ++live) {
        vhd_fixed_writer **slot = live ? &f.writer : &sentinel;
        vhd_fixed_writer *before;
        size_t calls[WT_OPS], allocations, frees, retained;
        vhd_fixed_writer_record r;
        if (live) {
            /* A normal NULL slot still publishes a usable owner. */
            WT_CHECK(f.writer == NULL && f.allocator.calls == 0);
            wt_open(&f);
            WT_CHECK(f.writer != NULL && f.allocator.calls == 1);
        }
        before = *slot;
        memcpy(calls, f.io.calls, sizeof(calls));
        allocations = f.allocator.calls; frees = f.allocator.frees;
        retained = f.allocator.live;
        r = vhd_fixed_writer_open(&f.io.storage, &f.options, slot);
        WT_CHECK(r.status == VHD_INVALID_ARGUMENT &&
            r.check == VHD_FIXED_WRITER_CHECK_ARGUMENT &&
            r.field == VHD_FIXED_WRITER_FIELD_OUTPUT &&
            r.stage == VHD_FIXED_WRITER_STAGE_ARGUMENT);
        WT_CHECK(*slot == before && r.transferred == 0 && r.callback_issued == 0);
        WT_CHECK(f.allocator.calls == allocations && f.allocator.frees == frees &&
            f.allocator.live == retained);
        WT_CHECK(memcmp(calls, f.io.calls, sizeof(calls)) == 0);
        WT_CHECK(wt_equal(&f.memory.storage, f.initial));
        if (live) {
            vhd_fixed_info info;
            WT_CHECK(vhd_fixed_writer_get_info(f.writer, &info) == VHD_OK &&
                info.virtual_size == WT_CAPACITY);
        }
    }
    wt_destroy(&f);
}

static void admission(void)
{
    wt_fixture f;
    owning_output();
    wt_init(&f, 128);
    WT_CHECK(vhd_fixed_writer_open(NULL, &f.options, &f.writer).field == VHD_FIXED_WRITER_FIELD_STORAGE);
    WT_CHECK(vhd_fixed_writer_open(&f.io.storage, NULL, &f.writer).field == VHD_FIXED_WRITER_FIELD_OPTIONS);
    WT_CHECK(vhd_fixed_writer_open(&f.io.storage, &f.options, NULL).field == VHD_FIXED_WRITER_FIELD_OUTPUT);
    f.options.allocator.allocate = NULL;
    expect_rejected(&f, VHD_INVALID_ARGUMENT, VHD_FIXED_WRITER_CHECK_ARGUMENT);
    f.options = wt_options(&f.allocator, VHD_FLUSH_VOLATILE);
    for (int owner = 0; owner < 2; ++owner) {
        if (owner == 0) f.options.mutation_authorized = 0;
        else f.options.relationships_safe = 0;
        expect_rejected(&f, VHD_INVALID_ARGUMENT, VHD_FIXED_WRITER_CHECK_OWNER_AUTHORIZATION);
        f.options.mutation_authorized = 1; f.options.relationships_safe = 1;
    }
    f.io.storage.max_transfer = 0;
    expect_rejected(&f, VHD_INVALID_BACKEND, VHD_FIXED_WRITER_CHECK_STORAGE);
    f.io.storage.max_transfer = 128;
    f.io.storage.flags = 0; f.io.storage.write_at = NULL;
    f.io.storage.set_length = NULL; f.io.storage.flush = NULL; f.io.storage.flush_scope = VHD_FLUSH_NONE;
    expect_rejected(&f, VHD_READ_ONLY, VHD_FIXED_WRITER_CHECK_STORAGE);
    wt_wrap(&f.io, &f.memory.storage, 128);
    f.options.storage_contract = 0;
    expect_rejected(&f, VHD_NOT_SUPPORTED, VHD_FIXED_WRITER_CHECK_STORAGE_CONTRACT);
    f.options.storage_contract = VHD_FIXED_WRITER_IN_PLACE_V1;
    /* Compare every structural stage with the unchanged public FR admission. */
    for (int c = 0; c < 16; ++c) {
        wt_allocator a = { 0 };
        vhd_fixed_options o;
        vhd_fixed_reader *reader = NULL;
        vhd_fixed_open_result fr;
        vhd_fixed_writer_record wr;
        unsigned char before[WT_LENGTH];
        unsigned char *footer = f.memory.data + WT_CAPACITY;
        f.memory.length = WT_LENGTH;
        memcpy(f.memory.data, f.initial, WT_LENGTH);
        switch (c) {
        case 0: footer[0] ^= 1; break;
        case 1: footer[64] ^= 1; break;
        case 2: test_be32(footer + 12, 0); test_seal_footer(footer); break;
        case 3: test_be32(footer + 60, 3); test_seal_footer(footer); break;
        case 4: test_be64(footer + 16, 0xffffffffu); test_seal_footer(footer); break;
        case 5: test_be32(footer + 8, 0); test_seal_footer(footer); break;
        case 6: footer[84] = 1; test_seal_footer(footer); break;
        case 7: footer[84] = 2; test_seal_footer(footer); break;
        case 8: footer[85] = 1; test_seal_footer(footer); break;
        case 9: test_be64(footer + 48, 0); test_seal_footer(footer); break;
        case 10: test_be64(footer + 48, 1); test_seal_footer(footer); break;
        case 11: test_be64(footer + 48, WT_CAPACITY + 512); test_seal_footer(footer); break;
        case 13: f.memory.length = 511; break;
        case 14: f.memory.length = WT_LENGTH - 1; break;
        case 15: test_be64(footer + 48, UINT64_MAX - 511); test_seal_footer(footer); break;
        default: break;
        }
        memcpy(before, f.memory.data, WT_LENGTH);
        size_t before_length = f.memory.length;
        o.max_virtual_size = UINT64_MAX; o.allocator = wt_options(&a, VHD_FLUSH_VOLATILE).allocator;
        fr = vhd_fixed_reader_open(&f.io.storage, &o, &reader);
        wr = vhd_fixed_writer_open(&f.io.storage, &f.options, &f.writer);
        if (c == 6) WT_CHECK(fr.status == VHD_OK && wr.status == VHD_NOT_SUPPORTED &&
                          wr.check == VHD_FIXED_WRITER_CHECK_SAVED_STATE && wr.observed_saved_state == 1);
        else {
            WT_CHECK(wr.status == fr.status);
            if (fr.status != VHD_OK) WT_CHECK(wr.fixed_check == fr.check &&
                wr.check == VHD_FIXED_WRITER_CHECK_FIXED_ADMISSION);
        }
        WT_CHECK(vhd_fixed_reader_close(&reader) == VHD_OK && a.live == 0);
        WT_CHECK(vhd_fixed_writer_close(&f.writer) == VHD_OK);
        WT_CHECK(f.memory.length == before_length && memcmp(before, f.memory.data, WT_LENGTH) == 0);
        WT_CHECK(f.io.calls[WT_WRITE] == 0 && f.io.calls[WT_FLUSH] == 0 && f.io.calls[WT_RESIZE] == 0);
        wt_reset(&f.io);
    }
    f.memory.length = WT_LENGTH;
    memcpy(f.memory.data, f.initial, WT_LENGTH);
    for (size_t i = 1; i <= 4; ++i) {
        wt_fault(&f.io, WT_READ, i, VHD_INJECTED_FAILURE, 0, 0);
        expect_rejected(&f, VHD_INJECTED_FAILURE, VHD_FIXED_WRITER_CHECK_FIXED_ADMISSION);
        WT_CHECK(f.io.calls[WT_READ] == i);
    }
    wt_fault(&f.io, WT_LENGTH_QUERY, 1, VHD_IO_ERROR, 0, 0);
    expect_rejected(&f, VHD_IO_ERROR, VHD_FIXED_WRITER_CHECK_FIXED_ADMISSION);
    WT_CHECK(f.io.calls[WT_READ] == 0);
    for (int kind = 0; kind < 3; ++kind) {
        wt_fault(&f.io, kind == 0 ? WT_LENGTH_QUERY : WT_READ, 1,
            kind == 2 ? VHD_OK : VHD_INVALID_METADATA, 0, kind == 2 ? 129 : 0);
        expect_rejected(&f, VHD_INVALID_BACKEND, VHD_FIXED_WRITER_CHECK_BACKEND_CONTRACT);
        wt_reset(&f.io);
    }
    wt_open(&f); wt_destroy(&f);
}

static void qualification(void)
{
    unsigned char initial[WT_LENGTH], expected[WT_LENGTH], payload[513];
    wt_image(initial); memset(payload, 0x39, sizeof(payload));
    for (int kind = 0; kind < 2; ++kind) {
        vhd_memory_storage memory = { 0 };
        vhd_crash_storage crash = { 0 };
        const vhd_storage *s;
        unsigned char *allocation;
        size_t capacity;
        if (kind == 0) {
            WT_CHECK(vhd_memory_storage_init(&memory, WT_LENGTH) == VHD_OK);
            WT_CHECK(vhd_storage_write_exact(&memory.storage, 0, initial, WT_LENGTH).status == VHD_OK);
            s = &memory.storage; allocation = memory.data; capacity = memory.capacity;
        } else {
            WT_CHECK(vhd_crash_storage_init(&crash, WT_LENGTH, initial, WT_LENGTH) == VHD_OK);
            s = &crash.storage; allocation = crash.working_bytes; capacity = crash.capacity;
        }
        memcpy(expected, initial, sizeof(expected));
        WT_CHECK(vhd_storage_write_exact(s, WT_CAPACITY - 513, payload, 513).status == VHD_OK);
        memcpy(expected + WT_CAPACITY - 513, payload, 513);
        WT_CHECK(wt_equal(s, expected)); /* Complete guards/footer/length, BEFORE flush. */
        WT_CHECK((kind == 0 ? memory.data : crash.working_bytes) == allocation);
        WT_CHECK((kind == 0 ? memory.capacity : crash.capacity) == capacity);
        WT_CHECK(vhd_storage_flush(s) == VHD_OK && wt_equal(s, expected));
        if (kind == 0) vhd_memory_storage_destroy(&memory); else vhd_crash_storage_destroy(&crash);
    }
    /* Qualification controls must detect bad confinement, length or visibility.
     * These backends are deliberately NOT admitted to a writer. */
    for (int broken = 0; broken < 3; ++broken) {
        wt_fixture f;
        wt_init(&f, WT_LENGTH);
        f.io.corrupt_outside = broken == 0; f.io.corrupt_length = broken == 1;
        f.io.hide_reads = broken == 2;
        WT_CHECK(vhd_storage_write_at(&f.io.storage, 20, payload, 1).status == VHD_OK);
        memcpy(expected, initial, WT_LENGTH); expected[20] = payload[0];
        WT_CHECK(!wt_equal(&f.io.storage, expected));
        wt_destroy(&f);
    }
}

static void bytes(void)
{
    wt_fixture f;
    unsigned char expected[WT_LENGTH], payload[513], actual[WT_CAPACITY];
    const size_t lengths[] = { 1, 511, 512, 513, 1, 512 };
    const uint64_t offsets[] = { 0, 17, 255, WT_CAPACITY - 513, WT_CAPACITY - 1, 500 };
    wt_init(&f, 128); wt_open(&f); memcpy(expected, f.initial, WT_LENGTH);
    for (size_t i = 0; i < sizeof(lengths)/sizeof(lengths[0]); ++i) {
        vhd_io_result r;
        wt_reset(&f.io);
        for (size_t j = 0; j < sizeof(payload); ++j) payload[j] = (unsigned char)(j + i * 19);
        wt_prepare(&f.io, WT_WRITE, offsets[i], lengths[i]);
        r = vhd_fixed_writer_write_at(f.writer, offsets[i], payload, lengths[i]);
        wt_complete(&f.io, WT_WRITE, offsets[i], lengths[i], r, f.writer);
        WT_CHECK(r.status == VHD_OK && r.transferred == lengths[i]);
        memcpy(expected + (size_t)offsets[i], payload, lengths[i]);
        WT_CHECK(wt_equal(&f.memory.storage, expected));
        WT_CHECK(wt_diag(f.writer).state == VHD_FIXED_WRITER_DIRTY);
        WT_CHECK(wt_diag(f.writer).last_operation.persistence == VHD_FIXED_WRITER_PERSISTENCE_PENDING_FLUSH);
        WT_CHECK(f.allocator.calls == 1 && f.io.calls[WT_FLUSH] == 0 && f.io.calls[WT_RESIZE] == 0);
        wt_reset(&f.io);
        r = vhd_fixed_writer_read_at(f.writer, 0, actual, sizeof(actual));
        WT_CHECK(r.status == VHD_OK && r.transferred == sizeof(actual));
        WT_CHECK(memcmp(actual, expected, sizeof(actual)) == 0);
    }
    WT_CHECK(vhd_fixed_writer_close(&f.writer) == VHD_OK);
    {
        vhd_fixed_reader *reader = NULL;
        wt_allocator a = { 0 };
        vhd_fixed_options o;
        o.max_virtual_size = WT_CAPACITY; o.allocator = wt_options(&a, VHD_FLUSH_VOLATILE).allocator;
        WT_CHECK(vhd_fixed_reader_open(&f.memory.storage, &o, &reader).status == VHD_OK);
        WT_CHECK(vhd_fixed_reader_read_at(reader, 0, actual, sizeof(actual)).status == VHD_OK);
        WT_CHECK(memcmp(actual, expected, sizeof(actual)) == 0);
        WT_CHECK(vhd_fixed_reader_close(&reader) == VHD_OK);
    }
    WT_CHECK(wt_equal(&f.memory.storage, expected)); wt_destroy(&f);
}

static void bounds(void)
{
    const struct { uint64_t offset; size_t length; int null_buffer; vhd_status status; } cases[] = {
        { 0, 0, 1, VHD_OK }, { WT_CAPACITY, 0, 1, VHD_OK },
        { WT_CAPACITY + 1, 0, 1, VHD_OUT_OF_RANGE },
        { WT_CAPACITY, 1, 0, VHD_OUT_OF_RANGE }, { WT_CAPACITY - 1, 2, 0, VHD_OUT_OF_RANGE },
        { UINT64_MAX, 2, 0, VHD_OUT_OF_RANGE }, { 0, 1, 1, VHD_INVALID_ARGUMENT },
        { UINT64_MAX, 2, 1, VHD_INVALID_ARGUMENT }, { 0, 9, 0, VHD_OUT_OF_RANGE }
    };
    for (int dirty = 0; dirty < 2; ++dirty) {
        wt_fixture f; unsigned char payload[10] = { 5 };
        wt_init(&f, 128); f.options.max_request_bytes = 8; wt_open(&f);
        if (dirty) WT_CHECK(vhd_fixed_writer_write_at(f.writer, 0, payload, 1).status == VHD_OK);
        for (size_t i = 0; i < sizeof(cases)/sizeof(cases[0]); ++i) {
            vhd_io_result r; unsigned char before[WT_LENGTH];
            memcpy(before, f.memory.data, WT_LENGTH); wt_reset(&f.io);
            r = vhd_fixed_writer_write_at(f.writer, cases[i].offset,
                cases[i].null_buffer ? NULL : payload, cases[i].length);
            WT_CHECK(r.status == cases[i].status && r.transferred == 0);
            WT_CHECK(wt_diag(f.writer).state == (dirty ? VHD_FIXED_WRITER_DIRTY : VHD_FIXED_WRITER_READY));
            for (int j = 0; j < WT_OPS; ++j) WT_CHECK(f.io.calls[j] == 0);
            WT_CHECK(wt_equal(&f.memory.storage, before));
        }
        WT_CHECK(vhd_fixed_writer_read_at(f.writer, WT_CAPACITY, payload, 9).status == VHD_OUT_OF_RANGE);
        WT_CHECK(wt_diag(f.writer).last_operation.field == VHD_FIXED_WRITER_FIELD_MAX_REQUEST_BYTES);
        WT_CHECK(vhd_fixed_writer_read_at(f.writer, WT_CAPACITY - 1, payload, 8).transferred == 1);
        WT_CHECK(vhd_fixed_writer_read_at(f.writer, UINT64_MAX, NULL, 0).status == VHD_OK);
        wt_destroy(&f);
    }
}

static void assert_failed(wt_fixture *f)
{
    vhd_fixed_writer_diagnostics first = wt_diag(f->writer), now;
    vhd_fixed_info info, before;
    unsigned char byte = 0;
    size_t calls[WT_OPS];
    WT_CHECK(first.state == VHD_FIXED_WRITER_FAILED && first.terminal_present == 1);
    memcpy(calls, f->io.calls, sizeof(calls)); memset(&info, 0xaa, sizeof(info)); before = info;
    WT_CHECK(vhd_fixed_writer_get_info(f->writer, &info) == VHD_INVALID_ARGUMENT);
    WT_CHECK(memcmp(&info, &before, sizeof(info)) == 0);
    WT_CHECK(vhd_fixed_writer_get_info(f->writer, NULL) == VHD_INVALID_ARGUMENT);
    for (int malformed = 0; malformed < 3; ++malformed) {
        size_t n = malformed == 0 ? 0 : 2;
        const void *p = malformed == 1 ? NULL : &byte;
        vhd_io_result r = vhd_fixed_writer_write_at(f->writer, UINT64_MAX, p, n);
        WT_CHECK(r.status == VHD_INVALID_ARGUMENT && r.transferred == 0);
        r = vhd_fixed_writer_read_at(f->writer, UINT64_MAX, malformed == 1 ? NULL : &byte, n);
        WT_CHECK(r.status == VHD_INVALID_ARGUMENT && r.transferred == 0);
    }
    WT_CHECK(vhd_fixed_writer_flush(f->writer) == VHD_INVALID_ARGUMENT);
    now = wt_diag(f->writer);
    WT_CHECK(now.last_operation.check == VHD_FIXED_WRITER_CHECK_SESSION_FAILED);
    WT_CHECK(now.last_operation.callback_issued == 0 && now.last_operation.transferred == 0);
    WT_CHECK(memcmp(&first.terminal_cause, &now.terminal_cause, sizeof(first.terminal_cause)) == 0);
    WT_CHECK(vhd_fixed_writer_get_diagnostics(f->writer, NULL) == VHD_INVALID_ARGUMENT);
    WT_CHECK(memcmp(calls, f->io.calls, sizeof(calls)) == 0);
    WT_CHECK(f->allocator.calls == 1);
}

static void partial(void)
{
    const unsigned char payload[8] = { 10,11,12,13,14,15,16,17 };
    for (int dirty = 0; dirty < 2; ++dirty) for (size_t cut = 1; cut <= 3; ++cut) {
        size_t chunk = cut == 3 ? 2 : 3;
        for (size_t prefix = 0; prefix <= chunk; ++prefix) {
            wt_fixture f; unsigned char expected[WT_LENGTH];
            vhd_io_result r; vhd_fixed_writer_record d;
            wt_init(&f, 3); wt_open(&f);
            if (dirty) WT_CHECK(vhd_fixed_writer_write_at(f.writer, 0, "x", 1).status == VHD_OK);
            memcpy(expected, f.memory.data, WT_LENGTH);
            wt_fault(&f.io, WT_WRITE, cut, VHD_IO_ERROR, prefix, prefix);
            wt_prepare(&f.io, WT_WRITE, 127, sizeof(payload));
            r = vhd_fixed_writer_write_at(f.writer, 127, payload, sizeof(payload));
            wt_complete(&f.io, WT_WRITE, 127, sizeof(payload), r, f.writer);
            WT_CHECK(r.status == VHD_IO_ERROR && r.transferred == (cut - 1) * 3 + prefix);
            WT_CHECK(f.io.calls[WT_WRITE] == cut);
            memcpy(expected + 127, payload, r.transferred);
            WT_CHECK(wt_equal(&f.memory.storage, expected));
            d = wt_diag(f.writer).terminal_cause;
            WT_CHECK(d.state_before == (dirty ? VHD_FIXED_WRITER_DIRTY : VHD_FIXED_WRITER_READY));
            WT_CHECK(d.callback_offset == 127 + (cut - 1) * 3 && d.callback_length == chunk);
            WT_CHECK(d.underlying.status == VHD_IO_ERROR && d.underlying.transferred == prefix);
            WT_CHECK(d.content_effect == VHD_FIXED_WRITER_CONTENT_IN_RANGE_UNCERTAIN);
            WT_CHECK(d.persistence == VHD_FIXED_WRITER_PERSISTENCE_INDETERMINATE);
            assert_failed(&f); wt_destroy(&f);
        }
    }
    for (int mode = 0; mode < 6; ++mode) {
        wt_fixture f; vhd_io_result r; unsigned char expected[WT_LENGTH];
        wt_init(&f, 3); wt_open(&f);
        if (mode == 0) wt_fault(&f.io, WT_WRITE, 2, VHD_OK, 0, 0);
        if (mode == 1) wt_fault(&f.io, WT_WRITE, 2, VHD_IO_ERROR, 3, 0);
        if (mode == 2) wt_fault(&f.io, WT_WRITE, 2, VHD_OK, 0, 4);
        if (mode == 3) wt_fault(&f.io, WT_WRITE, 2, VHD_INVALID_METADATA, 0, 2);
        if (mode == 4) wt_fault(&f.io, WT_WRITE, 2, VHD_NO_MEMORY, 1, 1);
        if (mode == 5) wt_fault(&f.io, WT_WRITE, 2, VHD_OUT_OF_RANGE, 0, 0);
        r = vhd_fixed_writer_write_at(f.writer, 127, payload, 8);
        WT_CHECK(r.status == (mode == 0 ? VHD_NO_PROGRESS : mode == 1 ? VHD_IO_ERROR :
            mode < 4 ? VHD_INVALID_BACKEND : mode == 4 ? VHD_NO_MEMORY : VHD_OUT_OF_RANGE));
        WT_CHECK(r.transferred == (mode == 4 ? 4u : 3u) && f.io.calls[WT_WRITE] == 2);
        memcpy(expected, f.initial, WT_LENGTH);
        memcpy(expected + 127, payload, mode == 1 ? 6u : mode == 4 ? 4u : 3u);
        WT_CHECK(wt_equal(&f.memory.storage, expected));
        WT_CHECK(wt_diag(f.writer).terminal_cause.check == (mode == 2 || mode == 3 ?
            VHD_FIXED_WRITER_CHECK_BACKEND_CONTRACT : VHD_FIXED_WRITER_CHECK_WRITE));
        assert_failed(&f); wt_destroy(&f);
    }
    {
        wt_fixture f; wt_init(&f, 3); wt_open(&f); f.io.short_limit = 1;
        WT_CHECK(vhd_fixed_writer_write_at(f.writer, 0, payload, 8).transferred == 8);
        WT_CHECK(f.io.calls[WT_WRITE] == 8 && wt_diag(f.writer).state == VHD_FIXED_WRITER_DIRTY);
        wt_destroy(&f);
    }
}

static void states(void)
{
    for (int dirty = 0; dirty < 2; ++dirty) for (size_t prefix = 0; prefix <= 3; ++prefix) {
        wt_fixture f; unsigned char buffer[8], expected[WT_LENGTH];
        vhd_fixed_info info;
        vhd_io_result r;
        wt_init(&f, 3); wt_open(&f);
        if (dirty) WT_CHECK(vhd_fixed_writer_write_at(f.writer, 0, "x", 1).status == VHD_OK);
        memcpy(expected, f.memory.data, WT_LENGTH);
        wt_fault(&f.io, WT_READ, 1, VHD_IO_ERROR, prefix, prefix); memset(buffer, 0xa5, sizeof(buffer));
        r = vhd_fixed_writer_read_at(f.writer, 0, buffer, 3);
        WT_CHECK(r.status == VHD_IO_ERROR && r.transferred == prefix);
        WT_CHECK(memcmp(buffer, expected, prefix) == 0);
        for (size_t i = prefix; i < sizeof(buffer); ++i) WT_CHECK(buffer[i] == 0xa5);
        WT_CHECK(wt_diag(f.writer).state == (dirty ? VHD_FIXED_WRITER_DIRTY : VHD_FIXED_WRITER_READY));
        WT_CHECK(wt_diag(f.writer).terminal_present == 0 && f.io.calls[WT_FLUSH] == 0);
        WT_CHECK(wt_equal(&f.memory.storage, expected)); wt_reset(&f.io);
        WT_CHECK(vhd_fixed_writer_get_info(f.writer, &info) == VHD_OK && info.virtual_size == WT_CAPACITY);
        WT_CHECK(vhd_fixed_writer_get_info(f.writer, NULL) == VHD_INVALID_ARGUMENT);
        WT_CHECK(vhd_fixed_writer_read_at(f.writer, 0, buffer, 3).status == VHD_OK);
        WT_CHECK(vhd_fixed_writer_write_at(f.writer, 10, "y", 1).status == VHD_OK);
        WT_CHECK(vhd_fixed_writer_flush(f.writer) == VHD_OK);
        WT_CHECK(wt_diag(f.writer).state == VHD_FIXED_WRITER_READY && f.io.calls[WT_FLUSH] == 1);
        wt_destroy(&f);
    }
    for (int dirty = 0; dirty < 2; ++dirty) for (int failure = 0; failure < 5; ++failure) {
        wt_fixture f; unsigned char buffer[8]; vhd_io_result r;
        wt_init(&f, 3); wt_open(&f);
        if (dirty) WT_CHECK(vhd_fixed_writer_write_at(f.writer, 0, "x", 1).status == VHD_OK);
        if (failure == 0) wt_fault(&f.io, WT_READ, 2, VHD_OK, 0, 0);
        if (failure == 1) wt_fault(&f.io, WT_READ, 2, VHD_END_OF_FILE, 1, 1);
        if (failure == 2) wt_fault(&f.io, WT_READ, 2, VHD_OK, 0, 4);
        if (failure == 3) wt_fault(&f.io, WT_READ, 2, VHD_INVALID_BINDING, 0, 2);
        if (failure == 4) { wt_reset(&f.io); f.io.storage.max_transfer = 2; }
        r = vhd_fixed_writer_read_at(f.writer, 0, buffer, sizeof(buffer));
        WT_CHECK(r.status == VHD_INVALID_BACKEND);
        WT_CHECK(r.transferred == (failure == 4 ? 0u : failure == 1 ? 4u : 3u));
        WT_CHECK(wt_diag(f.writer).last_operation.reason == (failure < 2 ?
            VHD_FIXED_WRITER_REASON_PREMATURE_EOF : failure < 4 ?
            VHD_FIXED_WRITER_REASON_CALLBACK_RESULT : VHD_FIXED_WRITER_REASON_DESCRIPTOR));
        assert_failed(&f); wt_destroy(&f);
    }
    WT_CHECK(vhd_fixed_writer_read_at(NULL, 0, NULL, 0).status == VHD_INVALID_ARGUMENT);
    WT_CHECK(vhd_fixed_writer_write_at(NULL, 0, NULL, 0).status == VHD_INVALID_ARGUMENT);
    WT_CHECK(vhd_fixed_writer_flush(NULL) == VHD_INVALID_ARGUMENT);
    WT_CHECK(vhd_fixed_writer_close(NULL) == VHD_INVALID_ARGUMENT);
    { vhd_fixed_writer *w = NULL; WT_CHECK(vhd_fixed_writer_close(&w) == VHD_OK); }
}

static void scope(void)
{
    /* Synthetic declaration matching only; real HOST qualification is Windows. */
    for (int advertised = 1; advertised <= 2; ++advertised) for (int selected = 0; selected <= 3; ++selected) {
        wt_fixture f; wt_init(&f, 128);
        f.io.storage.flush_scope = (vhd_flush_scope)advertised;
        f.options.accepted_flush_scope = (vhd_flush_scope)selected;
        if (selected == 0 || selected == 3) expect_rejected(&f, VHD_INVALID_ARGUMENT, VHD_FIXED_WRITER_CHECK_ARGUMENT);
        else if (selected != advertised) expect_rejected(&f, VHD_NOT_SUPPORTED, VHD_FIXED_WRITER_CHECK_FLUSH_SCOPE);
        else {
            wt_open(&f);
            for (int i = 0; i < 2; ++i) WT_CHECK(vhd_fixed_writer_flush(f.writer) == VHD_OK);
            WT_CHECK(f.io.calls[WT_FLUSH] == 2 && f.io.calls[WT_WRITE] == 0);
            WT_CHECK(wt_diag(f.writer).last_operation.persistence == VHD_FIXED_WRITER_PERSISTENCE_SELECTED_SCOPE);
        }
        wt_destroy(&f);
    }
    for (int dirty = 0; dirty < 2; ++dirty) for (int invalid = 0; invalid < 2; ++invalid) {
        wt_fixture f; wt_init(&f, 128); wt_open(&f);
        if (dirty) WT_CHECK(vhd_fixed_writer_write_at(f.writer, 0, "x", 1).status == VHD_OK);
        wt_fault(&f.io, WT_FLUSH, 1, invalid ? VHD_INVALID_METADATA : VHD_IO_ERROR, 0, 0);
        WT_CHECK(vhd_fixed_writer_flush(f.writer) == (invalid ? VHD_INVALID_BACKEND : VHD_IO_ERROR));
        WT_CHECK(f.io.calls[WT_FLUSH] == 1);
        assert_failed(&f); wt_destroy(&f);
    }
    { wt_fixture f; wt_init(&f, 128); f.io.storage.flags &= ~VHD_STORAGE_FLUSHABLE;
      f.io.storage.flush = NULL; f.io.storage.flush_scope = VHD_FLUSH_NONE;
      expect_rejected(&f, VHD_NOT_SUPPORTED, VHD_FIXED_WRITER_CHECK_FLUSH_SCOPE); wt_destroy(&f); }
}

static void resources(void)
{
    wt_fixture f; uint64_t required;
    wt_init(&f, 128); wt_open(&f); required = wt_diag(f.writer).retained_bytes;
    WT_CHECK(required == f.allocator.size && wt_diag(f.writer).peak_bytes == f.allocator.peak);
    WT_CHECK(vhd_fixed_writer_close(&f.writer) == VHD_OK);
    for (int delta = -1; delta <= 1; ++delta) {
        uint64_t value = delta == -1 ? required - 1 : required + (uint64_t)delta;
        size_t calls = f.allocator.calls;
        f.options.max_writer_bytes = value;
        if (delta == -1) {
            vhd_fixed_writer_record r = vhd_fixed_writer_open(&f.io.storage, &f.options, &f.writer);
            WT_CHECK(r.status == VHD_OUT_OF_RANGE && r.check == VHD_FIXED_WRITER_CHECK_RESOURCE_LIMIT);
            WT_CHECK(r.field == VHD_FIXED_WRITER_FIELD_MAX_WRITER_BYTES && r.requirement == required && r.limit == value);
            WT_CHECK(r.stage == VHD_FIXED_WRITER_STAGE_ALLOCATION && f.allocator.calls == calls);
        } else { WT_CHECK(vhd_fixed_writer_open(&f.io.storage, &f.options, &f.writer).status == VHD_OK);
                 WT_CHECK(vhd_fixed_writer_close(&f.writer) == VHD_OK); }
    }
    f.options.max_writer_bytes = UINT64_MAX;
    for (uint64_t capacity = WT_CAPACITY - 1; capacity <= WT_CAPACITY + 1; ++capacity) {
        vhd_fixed_writer_record r; size_t calls = f.allocator.calls;
        f.options.max_virtual_size = capacity;
        r = vhd_fixed_writer_open(&f.io.storage, &f.options, &f.writer);
        if (capacity < WT_CAPACITY) {
            WT_CHECK(r.status == VHD_OUT_OF_RANGE && r.check == VHD_FIXED_WRITER_CHECK_RESOURCE_LIMIT);
            WT_CHECK(r.field == VHD_FIXED_WRITER_FIELD_MAX_VIRTUAL_SIZE && r.requirement == WT_CAPACITY);
            WT_CHECK(r.fixed_check == VHD_FIXED_CHECK_CAPACITY_LIMIT && f.allocator.calls == calls);
        } else { WT_CHECK(r.status == VHD_OK); WT_CHECK(vhd_fixed_writer_close(&f.writer) == VHD_OK); }
    }
    f.options.max_virtual_size = UINT64_MAX; f.allocator.fail = 1;
    expect_rejected(&f, VHD_NO_MEMORY, VHD_FIXED_WRITER_CHECK_ALLOCATION);
    WT_CHECK(f.allocator.live == 0);
    {
        vhd_fixed_writer_record r = vhd_fixed_writer_open(&f.io.storage, &f.options, &f.writer);
        WT_CHECK(r.status == VHD_NO_MEMORY && r.check == VHD_FIXED_WRITER_CHECK_ALLOCATION &&
            r.stage == VHD_FIXED_WRITER_STAGE_ALLOCATION && r.requirement == required &&
            r.limit == 0 && r.field == VHD_FIXED_WRITER_FIELD_NONE && f.writer == NULL);
    }
    /* Limit takes precedence even when the actual allocator would fail. */
    f.options.max_writer_bytes = required - 1;
    { size_t calls = f.allocator.calls; expect_rejected(&f, VHD_OUT_OF_RANGE, VHD_FIXED_WRITER_CHECK_RESOURCE_LIMIT);
      WT_CHECK(f.allocator.calls == calls); }
    f.allocator.fail = 0;
    for (int zero = 0; zero < 3; ++zero) {
        f.options = wt_options(&f.allocator, VHD_FLUSH_VOLATILE);
        if (zero == 0) f.options.max_virtual_size = 0;
        if (zero == 1) f.options.max_writer_bytes = 0;
        if (zero == 2) f.options.max_request_bytes = 0;
        f.options.mutation_authorized = 0; f.io.storage.max_transfer = 0;
        expect_rejected(&f, VHD_INVALID_ARGUMENT, VHD_FIXED_WRITER_CHECK_ARGUMENT);
        f.io.storage.max_transfer = 128;
    }
    f.options = wt_options(&f.allocator, VHD_FLUSH_VOLATILE);
    /* UINT64_MAX limits never become allocation sizes or overflow sums:
     * the implementation reserves one constant sizeof object, on both ABIs. */
    wt_open(&f); WT_CHECK(wt_diag(f.writer).retained_bytes == required);
    WT_CHECK(wt_diag(f.writer).last_operation.requirement_overflow == 0);
    wt_destroy(&f);
    for (uint64_t limit = 7; limit <= 9; ++limit) {
        unsigned char b[8] = { 0 };
        wt_init(&f, 128); f.options.max_request_bytes = limit; wt_open(&f);
        WT_CHECK(vhd_fixed_writer_write_at(f.writer, 0, b, 8).status == (limit < 8 ? VHD_OUT_OF_RANGE : VHD_OK));
        WT_CHECK(f.allocator.calls == 1); wt_destroy(&f);
    }
}

static void fault_composition(void)
{
    unsigned char initial[WT_LENGTH], expected[WT_LENGTH], payload[8] = { 1,2,3,4,5,6,7,8 };
    wt_image(initial);
    for (int kind = 0; kind < 2; ++kind) for (size_t cut = 1; cut <= 4; ++cut) {
        vhd_memory_storage memory = { 0 }; vhd_crash_storage crash = { 0 }; const vhd_storage *inner;
        vhd_fault_storage fault; vhd_fixed_writer *w = NULL; wt_allocator a = { 0 };
        vhd_fixed_writer_options o = wt_options(&a, VHD_FLUSH_VOLATILE);
        if (kind == 0) {
            WT_CHECK(vhd_memory_storage_init(&memory, WT_LENGTH) == VHD_OK);
            WT_CHECK(vhd_storage_write_exact(&memory.storage, 0, initial, WT_LENGTH).status == VHD_OK);
            inner = &memory.storage;
        } else { WT_CHECK(vhd_crash_storage_init(&crash, WT_LENGTH, initial, WT_LENGTH) == VHD_OK); inner = &crash.storage; }
        WT_CHECK(vhd_fault_storage_init(&fault, inner) == VHD_OK); fault.storage.max_transfer = 3;
        WT_CHECK(vhd_fixed_writer_open(&fault.storage, &o, &w).status == VHD_OK);
        WT_CHECK(vhd_fault_storage_arm(&fault, cut == 4 ? VHD_FAULT_FLUSH : VHD_FAULT_WRITE, cut == 4 ? 1 : cut) == VHD_OK);
        {
            vhd_io_result r = vhd_fixed_writer_write_at(w, 10, payload, 8);
            size_t done = cut == 4 ? 8 : (cut - 1) * 3;
            WT_CHECK(r.transferred == done && r.status == (cut == 4 ? VHD_OK : VHD_INJECTED_FAILURE));
            memcpy(expected, initial, WT_LENGTH); memcpy(expected + 10, payload, done);
            WT_CHECK(wt_equal(inner, expected));
            if (cut == 4) WT_CHECK(vhd_fixed_writer_flush(w) == VHD_INJECTED_FAILURE);
            WT_CHECK(wt_diag(w).state == VHD_FIXED_WRITER_FAILED);
        }
        WT_CHECK(vhd_fixed_writer_close(&w) == VHD_OK && a.live == 0);
        WT_CHECK(wt_equal(inner, expected) && fault.calls[VHD_FAULT_RESIZE] == 0);
        if (kind == 0) vhd_memory_storage_destroy(&memory); else vhd_crash_storage_destroy(&crash);
    }
}

static void crashes(void)
{
    unsigned char initial[WT_LENGTH], expected[WT_LENGTH], payload[8] = { 1,3,5,7,9,11,13,15 };
    wt_image(initial);
    /* Every subset of four disjoint ranges, persisted in reverse issue order.
     * A failing flush may have none, some or all bytes already persistent. */
    for (unsigned mask = 0; mask < 16; ++mask) {
        vhd_crash_storage crash = { 0 }; vhd_fault_storage fault; wt_allocator a = { 0 };
        vhd_fixed_writer *w = NULL; vhd_fixed_writer_options o = wt_options(&a, VHD_FLUSH_VOLATILE);
        WT_CHECK(vhd_crash_storage_init(&crash, WT_LENGTH, initial, WT_LENGTH) == VHD_OK);
        WT_CHECK(vhd_fault_storage_init(&fault, &crash.storage) == VHD_OK);
        WT_CHECK(vhd_fixed_writer_open(&fault.storage, &o, &w).status == VHD_OK);
        for (size_t i = 0; i < 4; ++i) WT_CHECK(vhd_fixed_writer_write_at(w, 127 + i * 2, payload + i * 2, 2).status == VHD_OK);
        memcpy(expected, initial, WT_LENGTH);
        for (int i = 3; i >= 0; --i) if ((mask & (1u << (unsigned)i)) != 0) {
            WT_CHECK(vhd_crash_storage_persist_range(&crash, 127 + (uint64_t)i * 2, 2) == VHD_OK);
            memcpy(expected + 127 + (size_t)i * 2, payload + (size_t)i * 2, 2);
        }
        WT_CHECK(vhd_fault_storage_arm(&fault, VHD_FAULT_FLUSH, 1) == VHD_OK);
        WT_CHECK(vhd_fixed_writer_flush(w) == VHD_INJECTED_FAILURE);
        WT_CHECK(vhd_fixed_writer_close(&w) == VHD_OK);
        WT_CHECK(vhd_crash_storage_crash(&crash) == VHD_OK && wt_equal(&crash.storage, expected));
        WT_CHECK(vhd_fixed_writer_open(&crash.storage, &o, &w).status == VHD_OK);
        WT_CHECK(wt_diag(w).state == VHD_FIXED_WRITER_READY && wt_diag(w).terminal_present == 0);
        { unsigned char actual[8]; WT_CHECK(vhd_fixed_writer_read_at(w, 127, actual, 8).status == VHD_OK);
          WT_CHECK(memcmp(actual, expected + 127, 8) == 0); }
        WT_CHECK(vhd_fixed_writer_close(&w) == VHD_OK); vhd_crash_storage_destroy(&crash);
    }
    for (size_t prefix = 0; prefix <= 8; ++prefix) {
        vhd_crash_storage c; wt_allocator a = { 0 }; vhd_fixed_writer *w = NULL;
        vhd_fixed_writer_options o = wt_options(&a, VHD_FLUSH_VOLATILE);
        WT_CHECK(vhd_crash_storage_init(&c, WT_LENGTH, initial, WT_LENGTH) == VHD_OK);
        WT_CHECK(vhd_fixed_writer_open(&c.storage, &o, &w).status == VHD_OK);
        WT_CHECK(vhd_fixed_writer_write_at(w, 127, payload, 8).status == VHD_OK);
        WT_CHECK(vhd_crash_storage_persist_range(&c, 127, prefix) == VHD_OK);
        WT_CHECK(vhd_fixed_writer_close(&w) == VHD_OK);
        WT_CHECK(vhd_crash_storage_crash(&c) == VHD_OK);
        memcpy(expected, initial, WT_LENGTH); memcpy(expected + 127, payload, prefix);
        WT_CHECK(wt_equal(&c.storage, expected));
        WT_CHECK(vhd_fixed_writer_open(&c.storage, &o, &w).status == VHD_OK);
        WT_CHECK(vhd_fixed_writer_write_at(w, 127, payload, 8).status == VHD_OK);
        WT_CHECK(vhd_fixed_writer_flush(w) == VHD_OK && vhd_fixed_writer_close(&w) == VHD_OK);
        WT_CHECK(vhd_crash_storage_crash(&c) == VHD_OK);
        memcpy(expected + 127, payload, 8); WT_CHECK(wt_equal(&c.storage, expected));
        vhd_crash_storage_destroy(&c);
    }
}

static void trace(void)
{
    wt_fixture f; const vhd_io_result empty = { VHD_OK, 0 };
    wt_init(&f, 128); f.io.trace_limit = 1;
    WT_CHECK(wt_push(&f.io, WT_PREPARE, WT_WRITE, 0, 0, empty));
    WT_CHECK(!wt_push(&f.io, WT_ATTEMPT, WT_WRITE, 0, 0, empty));
    WT_CHECK(f.io.trace_count == 1 && f.io.calls[WT_WRITE] == 0);
    wt_reset(&f.io); wt_open(&f);
    wt_fault(&f.io, WT_WRITE, 1, VHD_IO_ERROR, 0, 0);
    wt_prepare(&f.io, WT_WRITE, 20, 1);
    { vhd_io_result r = vhd_fixed_writer_write_at(f.writer, 20, "x", 1);
      wt_complete(&f.io, WT_WRITE, 20, 1, r, f.writer); }
    WT_CHECK(f.io.trace_count == 4 && f.io.trace[0].phase == WT_PREPARE &&
          f.io.trace[1].phase == WT_ATTEMPT && f.io.trace[2].phase == WT_RESULT &&
          f.io.trace[3].phase == WT_FAILURE);
    WT_CHECK(f.io.trace[2].result.status == wt_diag(f.writer).terminal_cause.underlying.status);
    WT_CHECK(f.io.operation_count == 1 && f.io.operations[0].check == VHD_FIXED_WRITER_CHECK_WRITE);
    WT_CHECK(f.io.operations[0].state_before == VHD_FIXED_WRITER_READY &&
        f.io.operations[0].state_after == VHD_FIXED_WRITER_FAILED);
    assert_failed(&f); wt_destroy(&f);
    for (int fail = 0; fail < 2; ++fail) {
        vhd_io_result r;
        wt_init(&f, 128); wt_open(&f);
        WT_CHECK(vhd_fixed_writer_write_at(f.writer, 0, "x", 1).status == VHD_OK);
        wt_reset(&f.io);
        if (fail) wt_fault(&f.io, WT_FLUSH, 1, VHD_IO_ERROR, 0, 0);
        wt_prepare(&f.io, WT_FLUSH, 0, 0);
        r.status = vhd_fixed_writer_flush(f.writer); r.transferred = 0;
        wt_complete(&f.io, WT_FLUSH, 0, 0, r, f.writer);
        WT_CHECK(f.io.trace_count == 4 && f.io.trace[1].phase == WT_ATTEMPT &&
            f.io.trace[1].op == WT_FLUSH && f.io.trace[2].phase == WT_RESULT);
        WT_CHECK(f.io.trace[3].phase == (fail ? WT_FAILURE : WT_COMPLETE));
        WT_CHECK(f.io.operations[0].operation == VHD_FIXED_WRITER_FLUSH &&
            f.io.operations[0].state_before == VHD_FIXED_WRITER_DIRTY &&
            f.io.operations[0].state_after == (fail ? VHD_FIXED_WRITER_FAILED : VHD_FIXED_WRITER_READY));
        wt_destroy(&f);
    }
}

int main(int argc, char **argv)
{
    WT_CHECK(argc == 2);
    if (strcmp(argv[1], "admission") == 0) admission();
    else if (strcmp(argv[1], "qualification") == 0) qualification();
    else if (strcmp(argv[1], "bytes") == 0) bytes();
    else if (strcmp(argv[1], "bounds") == 0) bounds();
    else if (strcmp(argv[1], "partial") == 0) partial();
    else if (strcmp(argv[1], "states") == 0) states();
    else if (strcmp(argv[1], "scope") == 0) scope();
    else if (strcmp(argv[1], "resources") == 0) resources();
    else if (strcmp(argv[1], "faults") == 0) fault_composition();
    else if (strcmp(argv[1], "crashes") == 0) crashes();
    else if (strcmp(argv[1], "trace") == 0) trace();
    else WT_CHECK(0 && "unknown test");
    return 0;
}
