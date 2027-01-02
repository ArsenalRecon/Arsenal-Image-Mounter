#include "compaction_test.h"

static void selected_scope(cp_fixture *t, unsigned host)
{
    if (host) {
        sw_close(t->f);
        t->f->options.accepted_flush_scope = t->f->trace.storage.flush_scope = VHD_FLUSH_HOST;
        sw_open(t->f);
        t->options.accepted_flush_scope = VHD_FLUSH_HOST;
    }
    cp_reset(t);
}
static cp_fixture *retired_tail(unsigned host)
{
    cp_fixture *t = cp_new(3, 12288, 4096, 2);
    selected_scope(t, host);
    unsigned char zeros[4096] = {0};
    /* Logical block zero is physically highest in this independent fixture. */
    vhd_io_result r = vhd_sparse_writer_write_zero_aware_at(t->f->writer, 0, zeros, sizeof(zeros));
    WT_CHECK(r.status == VHD_OK && r.transferred == sizeof(zeros));
    WT_CHECK(sw_u32(t->f->crash.working_bytes + t->f->image.table) == UINT32_MAX);
    memset(t->logical, 0, sizeof(zeros));
    cp_reset(t);
    return t;
}
static vhd_compaction_result trim(cp_fixture *t)
{
    unsigned char bat[64];
    size_t n = t->f->image.count * 4, before = t->f->trace.count;
    size_t allocations = t->allocator.calls + t->f->allocator.calls;
    WT_CHECK(n <= sizeof(bat));
    memcpy(bat, t->f->crash.working_bytes + t->f->image.table, n);
    uint64_t old_length = t->f->crash.working_length;
    vhd_compaction_result r = vhd_compaction_trim_tail(t->context);
    WT_CHECK(t->allocator.calls + t->f->allocator.calls == allocations);
    WT_CHECK(!r.relocation.applicable && !r.relocation.attempted &&
             !r.completed_units && !r.committed_extent_bytes && !r.logical_transferred &&
             !r.publication_issued && r.allocation_savings == CP(SPACE_UNKNOWN));
    WT_CHECK(memcmp(bat, t->f->crash.working_bytes + t->f->image.table, n) == 0);
    for (size_t i = before; i < t->f->trace.count; ++i) {
        sw_event e = t->f->trace.events[i];
        if (e.op == WT_WRITE) {
            WT_CHECK(r.tail.attempted && r.requested_length >= 512 &&
                     e.offset >= r.requested_length - 512 && e.offset < r.requested_length &&
                     e.length <= r.requested_length - e.offset);
        } else if (e.op == WT_RESIZE)
            WT_CHECK(e.offset < old_length && e.offset == r.requested_length);
        else if (e.op == WT_READ && t->schedule == NULL) {
            /* The operation reads metadata only, never live/retired payloads. */
            WT_CHECK((e.offset < 1536 && e.length <= 1536 - e.offset) ||
                     (e.offset >= t->f->image.table && e.offset < t->f->image.table + n &&
                      e.length <= t->f->image.table + n - e.offset) ||
                     (e.offset >= old_length - 512 && e.length <= old_length - e.offset));
        }
    }
    return r;
}
static void success(void)
{
    for (unsigned host = 0; host < 2; ++host) {
        cp_fixture *t = retired_tail(host);
        /* Copy/move budgets cannot force a relocation in tail-only mode. */
        t->options.max_moves = 1; t->options.max_copy_bytes = 1;
        cp_open(t);
        uint64_t expected = diff_block_start(&t->f->image, 1) + t->f->image.stride + 512;
        vhd_compaction_result r = trim(t);
        WT_CHECK(r.status == VHD_OK && r.condition == CP(COMPLETE) && !r.more_work &&
                 r.tail.applicable && r.tail.attempted && r.tail.status == VHD_OK &&
                 r.shrink_attempted && r.observation_valid && r.establishment_valid);
        WT_CHECK(r.observed_length == expected && r.established_length == expected &&
                 r.file_length_reduced_bytes == t->f->image.size - expected && r.barriers == 7);
        WT_CHECK(r.logical_content == CP(PRESERVED_UNDER_CONTRACT) &&
                 r.visible_structure == CP(VALID_UNDER_CONTRACT) &&
                 r.persisted_structure == CP(VALID_UNDER_CONTRACT));
        size_t count = t->f->trace.count;
        WT_CHECK(count >= 6 && t->f->trace.calls[WT_WRITE] == 1 &&
                 t->f->trace.calls[WT_RESIZE] == 1 && t->f->trace.calls[WT_FLUSH] == 3);
        const wt_op order[] = {WT_FLUSH, WT_WRITE, WT_FLUSH, WT_RESIZE, WT_LENGTH_QUERY, WT_FLUSH};
        for (size_t i = 0; i < 6; ++i) WT_CHECK(t->f->trace.events[count - 6 + i].op == order[i]);
        WT_CHECK(memcmp(t->f->crash.working_bytes + expected - 512, t->f->image.bytes, 512) == 0);
        cp_verify_bytes(t, t->f->crash.working_bytes, t->f->crash.working_length, 1);
        cp_verify_bytes(t, t->f->crash.durable_bytes, t->f->crash.durable_length, 1);
        cp_destroy(t);
    }
    /* P8's existing leaf type-4 metadata/parent protections are reused, with no
     * new retirement or parent mutation semantics. */
    cp_fixture *t = cp_new(4, 12288, 4096, 2);
    cp_open(t);
    vhd_compaction_result r = trim(t);
    WT_CHECK(r.status == VHD_OK && r.file_length_reduced_bytes == 512);
    cp_verify_bytes(t, t->f->crash.working_bytes, t->f->crash.working_length, 1);
    cp_destroy(t);
}
static void noop(void)
{
    for (int dirty = 0; dirty < 2; ++dirty) {
        cp_fixture *t = cp_new(3, 12288, 4096, 2);
        cp_open(t);
        WT_CHECK(trim(t).file_length_reduced_bytes == 512); /* Remove fixture tail padding. */
        if (dirty) {
            unsigned char x = 0x43;
            WT_CHECK(vhd_compaction_write_at(t->context, 4096, &x, 1).status == VHD_OK);
            t->logical[4096] = x;
        }
        cp_reset(t);
        vhd_compaction_result r = trim(t);
        WT_CHECK(r.status == VHD_OK && r.condition == CP(COMPLETE) && !r.more_work &&
                 !r.effect_attempted && !r.tail.attempted && !r.shrink_attempted && !r.barriers &&
                 !r.file_length_reduced_bytes && r.persistence == SW(NO_NEW_CLAIM));
        WT_CHECK(cp_diag(t).state == (dirty ? SW(DIRTY) : SW(READY)) &&
                 !t->f->trace.calls[WT_WRITE] && !t->f->trace.calls[WT_FLUSH] && !t->f->trace.calls[WT_RESIZE]);
        /* Interior holes remain. The unchanged full operation still relocates. */
        cp_reset(t);
        r = vhd_compaction_run(t->context);
        WT_CHECK(r.status == VHD_OK && r.completed_units && r.relocation.attempted);
        cp_verify_bytes(t, t->f->crash.working_bytes, t->f->crash.working_length, 1);
        cp_destroy(t);
    }
    cp_fixture *t = cp_new(3, 12288, 4096, 0);
    cp_open(t);
    vhd_compaction_result r = trim(t);
    WT_CHECK(r.status == VHD_OK && r.established_length == t->f->image.table + 1024);
    cp_verify_bytes(t, t->f->crash.working_bytes, t->f->crash.working_length, 1);
    cp_reset(t); WT_CHECK(!trim(t).effect_attempted); cp_destroy(t);
}
static void recovery(void)
{
    for (unsigned mode = 0; mode < 3; ++mode) {
        cp_fixture *t = retired_tail(0);
        vhd_compaction_range range = mode == 0 ? (vhd_compaction_range){t->f->image.tail + 7, 1} :
            mode == 1 ? (vhd_compaction_range){diff_block_start(&t->f->image, 0) + 137, 1} :
                        (vhd_compaction_range){512, 1024};
        unsigned char saved = t->f->crash.working_bytes[range.offset];
        t->options.recovery = CP(RANGES_AFFIRMED);
        t->options.recovery_ranges = &range; t->options.recovery_count = 1;
        cp_open(t);
        vhd_compaction_result r = trim(t);
        WT_CHECK(r.status == VHD_OK && !r.more_work &&
                 r.condition == (mode == 2 ? CP(COMPLETE) : CP(RECOVERY_PINNED)));
        WT_CHECK(t->f->crash.working_bytes[range.offset] == saved);
        if (mode == 0) WT_CHECK(!r.effect_attempted && !r.shrink_attempted);
        else WT_CHECK(r.shrink_attempted && r.file_length_reduced_bytes);
        if (mode == 1) {
            uint64_t expected = ((range.offset + range.length + 511) / 512) * 512 + 512;
            WT_CHECK(r.established_length == expected);
        }
        cp_verify_bytes(t, t->f->crash.working_bytes, t->f->crash.working_length, 1);
        cp_reset(t); r = trim(t);
        WT_CHECK(r.status == VHD_OK && !r.effect_attempted &&
                 r.condition == (mode == 2 ? CP(COMPLETE) : CP(RECOVERY_PINNED)));
        cp_destroy(t);
    }
}
static void tail_schedule(cp_fixture *t, const sw_event *event)
{
    if (event->op == WT_WRITE && !t->new_pin.private_owner) {
        WT_CHECK(vhd_compaction_pin_acquire(t->context, 4096, 512, &t->new_pin).status == VHD_OK);
        unsigned char got[512];
        vhd_compaction_result r = vhd_compaction_pin_read(&t->new_pin, 4096, got, sizeof(got));
        WT_CHECK(r.status == VHD_OK && memcmp(got, t->logical + 4096, sizeof(got)) == 0);
        WT_CHECK(vhd_compaction_trim_tail(t->context).condition == CP(COORDINATION_BUSY));
        WT_CHECK(vhd_compaction_write_at(t->context, 0, got, 1).condition == CP(COORDINATION_BUSY));
    }
}
static void pins(void)
{
    cp_fixture *t = cp_new(3, 8192, 4096, 2);
    cp_open(t);
    WT_CHECK(vhd_compaction_pin_acquire(t->context, 0, 512, &t->old_pin).status == VHD_OK);
    vhd_compaction_result r = vhd_compaction_run(t->context);
    WT_CHECK(r.status == VHD_OK && r.completed_units && r.deferred_sources);
    cp_reset(t); r = trim(t);
    WT_CHECK(r.status == VHD_OK && r.condition == CP(READER_PINNED) && r.more_work && !r.effect_attempted);
    unsigned char got[512];
    WT_CHECK(vhd_compaction_pin_read(&t->old_pin, 0, got, sizeof(got)).status == VHD_OK &&
             memcmp(got, t->logical, sizeof(got)) == 0);
    WT_CHECK(vhd_compaction_close(&t->context).condition == CP(READER_PINNED) && t->context);
    WT_CHECK(vhd_compaction_pin_release(&t->old_pin).status == VHD_OK);
    cp_reset(t); t->schedule = tail_schedule;
    r = trim(t); t->schedule = NULL;
    WT_CHECK(r.status == VHD_OK && r.file_length_reduced_bytes && t->new_pin.private_owner);
    WT_CHECK(vhd_compaction_pin_read(&t->new_pin, 4096, got, sizeof(got)).status == VHD_OK &&
             memcmp(got, t->logical + 4096, sizeof(got)) == 0);
    cp_verify_bytes(t, t->f->crash.working_bytes, t->f->crash.working_length, 1);
    cp_destroy(t);
}
static void reopen(void)
{
    for (unsigned host = 0; host < 2; ++host) {
        cp_fixture *t = retired_tail(host); cp_open(t);
        WT_CHECK(trim(t).file_length_reduced_bytes);
        uint64_t length = t->f->crash.working_length;
        cp_close(t); sw_close(t->f);
        WT_CHECK(vhd_crash_storage_crash(&t->f->crash) == VHD_OK);
        cp_reset(t); sw_open(t->f); sw_verify(t->f, t->logical);
        unsigned char x = 0x71;
        vhd_io_result r = vhd_sparse_writer_write_at(t->f->writer, 7, &x, 1);
        WT_CHECK(r.status == VHD_OK && r.transferred == 1 &&
                 sw_u32(t->f->crash.working_bytes + t->f->image.table) == length / 512);
        t->logical[7] = x;
        sw_close(t->f); WT_CHECK(vhd_crash_storage_crash(&t->f->crash) == VHD_OK);
        cp_reset(t); sw_open(t->f); sw_verify(t->f, t->logical);
        cp_reset(t); cp_open(t); cp_destroy(t);
    }
}
static void failed_gate(cp_fixture *t)
{
    vhd_compaction_diagnostics d = cp_diag(t);
    WT_CHECK(d.state == SW(FAILED) && d.terminal_present);
    size_t count = t->f->trace.count;
    WT_CHECK(vhd_compaction_trim_tail(t->context).check == CP(CHECK_SESSION_FAILED));
    WT_CHECK(vhd_compaction_run(t->context).check == CP(CHECK_SESSION_FAILED));
    WT_CHECK(vhd_compaction_pin_acquire(t->context, 0, 1, NULL).check == CP(CHECK_SESSION_FAILED));
    vhd_compaction_diagnostics after = cp_diag(t);
    WT_CHECK(t->f->trace.count == count && memcmp(&d.terminal_cause, &after.terminal_cause,
                                                sizeof(d.terminal_cause)) == 0);
}
static void wrong_length(cp_fixture *t, const sw_event *event)
{
    if (event->op == WT_RESIZE) t->f->trace.length_mismatch = 1;
}
static void failures(void)
{
    for (unsigned host = 0; host < 2; ++host) {
        cp_fixture *good = retired_tail(host); cp_open(good);
        WT_CHECK(trim(good).status == VHD_OK);
        sw_event events[32]; size_t count = good->f->trace.count;
        WT_CHECK(count <= sizeof(events) / sizeof(events[0]));
        memcpy(events, good->f->trace.events, count * sizeof(events[0])); cp_destroy(good);
        for (size_t cut = 0; cut < count; ++cut) for (unsigned mode = 0; mode < 3; ++mode) {
            cp_fixture *t = retired_tail(host); cp_open(t);
            sw_trace *s = &t->f->trace;
            s->fail_global = cut + 1; s->reported = SIZE_MAX;
            s->effect = mode == 0 ? 0 : mode == 1 ? events[cut].length / 2 : events[cut].length;
            t->resize_mode = mode == 0 ? 1u : mode == 1 ? 3u : 2u;
            t->intermediate = (events[cut].offset + t->f->crash.working_length) / 2;
            vhd_compaction_result r = trim(t);
            WT_CHECK(r.status == VHD_INJECTED_FAILURE && s->count == cut + 1 && !r.file_length_reduced_bytes);
            unsigned effects = 0;
            for (size_t i = 0; i <= cut; ++i)
                if (events[i].op == WT_WRITE || events[i].op == WT_FLUSH || events[i].op == WT_RESIZE) effects = 1;
            WT_CHECK(cp_diag(t).state == (effects ? SW(FAILED) : SW(READY)));
            if (effects) failed_gate(t);
            if (events[cut].op == WT_RESIZE)
                WT_CHECK(r.logical_content == CP(PRESERVED_UNDER_CONTRACT) &&
                         r.visible_structure == CP(INDETERMINATE) && !r.observation_valid && !r.establishment_valid);
            cp_verify_bytes(t, s->crash->working_bytes, s->crash->working_length,
                            events[cut].op != WT_RESIZE || mode != 1);
            cp_destroy(t);
        }
        for (unsigned bad = 0; bad < 4; ++bad) {
            cp_fixture *t = retired_tail(host); cp_open(t);
            t->f->trace.selected = WT_WRITE; t->f->trace.fail_at = 1;
            t->f->trace.effect = bad == 1 ? 1u : bad == 2 ? 512u : 0u;
            t->f->trace.reported = bad == 3 ? 513u : t->f->trace.effect;
            t->f->trace.failure = VHD_OK;
            vhd_compaction_result r = trim(t);
            WT_CHECK(r.status == (bad == 0 ? VHD_NO_PROGRESS : bad == 3 ? VHD_INVALID_BACKEND : VHD_OK));
            if (bad == 0 || bad == 3) { WT_CHECK(t->f->trace.count && !t->f->trace.calls[WT_RESIZE]); failed_gate(t); }
            else WT_CHECK(r.file_length_reduced_bytes && t->f->trace.calls[WT_FLUSH] == 3);
            cp_destroy(t);
        }
        cp_fixture *t = retired_tail(host); cp_open(t); t->schedule = wrong_length;
        vhd_compaction_result r = trim(t); t->schedule = NULL;
        WT_CHECK(r.status == VHD_INVALID_BACKEND && r.phase == CP(LENGTH) &&
                 r.observation_valid && !r.file_length_reduced_bytes && t->f->trace.calls[WT_FLUSH] == 2);
        failed_gate(t); cp_destroy(t);
    }
}
static void persistence(void)
{
    for (unsigned host = 0; host < 2; ++host) for (size_t cut = 1; cut <= 3; ++cut)
        for (int persist = 0; persist < 3; ++persist) {
            cp_fixture *t = retired_tail(host); cp_open(t);
            t->f->trace.selected = WT_FLUSH; t->f->trace.fail_at = cut;
            t->f->trace.persist_failure = persist; t->f->trace.failure = VHD_IO_ERROR;
            vhd_compaction_result r = trim(t);
            WT_CHECK(r.status == VHD_IO_ERROR && !r.file_length_reduced_bytes &&
                     t->f->trace.calls[WT_FLUSH] == cut);
            failed_gate(t);
            cp_verify_bytes(t, t->f->crash.durable_bytes, t->f->crash.durable_length, 1);
            cp_close(t); sw_close(t->f);
            WT_CHECK(vhd_crash_storage_crash(&t->f->crash) == VHD_OK);
            cp_reset(t); sw_open(t->f); sw_verify(t->f, t->logical);
            cp_destroy(t);
        }
}
static void observe_tail_gates(sw_trace *trace, const sw_event *event)
{
    cp_fixture *t = trace->observer; (void)event;
    WT_CHECK(t->gates[CP(CALLBACK)] == 1 && !t->gates[CP(CONTROL)]);
}
static void gates(void)
{
    WT_CHECK(vhd_compaction_trim_tail(NULL).status == VHD_INVALID_ARGUMENT);
    for (int dirty = 0; dirty < 2; ++dirty) for (int bad = 0; bad < 5; ++bad) {
        cp_fixture *t = retired_tail(0);
        if (dirty) {
            unsigned char x = 0x59;
            WT_CHECK(vhd_sparse_writer_write_at(t->f->writer, 4096, &x, 1).status == VHD_OK);
            t->logical[4096] = x; cp_reset(t);
        }
        cp_open(t);
        if (bad == 0) t->busy_gate = CP(CONTROL) + 1;
        if (bad == 1) t->busy_gate = CP(CALLBACK) + 1;
        if (bad == 2) { t->f->trace.selected = WT_READ; t->f->trace.fail_at = 1; t->f->trace.failure = VHD_IO_ERROR; }
        if (bad == 3) t->f->binding.state = VHD_BINDING_REVOKED;
        if (bad == 4) t->deny_completion = CP(CONTROL) + 1;
        vhd_compaction_result r = trim(t);
        WT_CHECK(!r.effect_attempted && !t->f->trace.calls[WT_WRITE] && !t->f->trace.calls[WT_RESIZE]);
        if (bad < 2) WT_CHECK(r.status == VHD_OK && r.condition == CP(COORDINATION_BUSY) && r.more_work);
        else WT_CHECK(r.status == (bad == 2 ? VHD_IO_ERROR : VHD_INVALID_BINDING));
        t->busy_gate = 0; /* Diagnostics require ordinary CONTROL acquisition. */
        WT_CHECK(cp_diag(t).state == (bad >= 3 ? SW(FAILED) : dirty ? SW(DIRTY) : SW(READY)));
        if (bad >= 3) { t->deny_completion = 0; failed_gate(t); }
        cp_destroy(t);
    }
    cp_fixture *t = retired_tail(0); cp_open(t);
    t->f->trace.observe = observe_tail_gates;
    WT_CHECK(trim(t).status == VHD_OK); t->f->trace.observe = NULL;
    cp_destroy(t);
    /* A managed WRITE can increase mappings after admission. Tail maintenance
     * must enforce the context's active-inventory cap before any backing I/O. */
    t = retired_tail(0); t->options.max_active_extents = 2; cp_open(t);
    unsigned char x = 0x63;
    WT_CHECK(vhd_compaction_write_at(t->context, 0, &x, 1).status == VHD_OK);
    cp_reset(t);
    vhd_compaction_result r = trim(t);
    WT_CHECK(r.status == VHD_OUT_OF_RANGE && r.check == CP(CHECK_RESOURCE_LIMIT) &&
             r.field == CP(FIELD_MAX_ACTIVE_EXTENTS) && !r.effect_attempted &&
             !t->f->trace.count && cp_diag(t).state == SW(READY));
    cp_destroy(t);
}
int main(int argc, char **argv)
{
    const char *names[] = {"success", "noop", "recovery", "pins", "reopen", "failures", "persistence", "gates"};
    void (*const cases[])(void) = {success, noop, recovery, pins, reopen, failures, persistence, gates};
    if (argc != 2) return 2;
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); ++i) if (!strcmp(argv[1], names[i])) {
        cases[i](); printf("compaction_tail.%s passed\n", names[i]); return 0;
    }
    return 2;
}
