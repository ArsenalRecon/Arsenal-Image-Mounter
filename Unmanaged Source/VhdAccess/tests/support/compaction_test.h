#ifndef VHD_COMPACTION_TEST_H
#define VHD_COMPACTION_TEST_H
#include "sparse_writer_test.h"
#include "vhd/compaction.h"
#include "vhd/chain.h"
#define CP(x) VHD_COMPACTION_##x

typedef struct cp_fixture cp_fixture;
struct cp_fixture {
    sw_fixture *f;
    vhd_compaction *context;
    vhd_compaction_options options;
    chain_allocator allocator;
    unsigned gates[3], scheduled;
    int busy_gate, deny_completion;
    size_t gate_calls, deny_at;
    unsigned resize_mode; /* 0 exact; 1 before; 2 exact effect; 3 intermediate. */
    uint64_t intermediate;
    void (*schedule)(cp_fixture *, const sw_event *);
    vhd_compaction_pin old_pin, new_pin;
    unsigned char *logical;
    diff_image parent;
    dynamic_allocator pa;
    vhd_fixed_reader *fixed;
    const vhd_parent_view *parent_view;
    vhd_chain_binding ancestry;
};
static inline int cp_test_enter(void *ctx, vhd_compaction_gate g, uint32_t completion)
{
    cp_fixture *t = ctx;
    ++t->gate_calls;
    if ((t->deny_at && t->gate_calls == t->deny_at) ||
        (t->busy_gate == (int)g + 1 && !completion) ||
        (t->deny_completion && (int)g == t->deny_completion - 1 && completion == 1))
        return 0;
    if (t->gates[g])
        return 0;
    t->gates[g] = 1;
    return 1;
}
static inline void cp_test_leave(void *ctx, vhd_compaction_gate g)
{
    cp_fixture *t = ctx;
    WT_CHECK(t->gates[g] == 1);
    t->gates[g] = 0;
    if (g == CP(CALLBACK) && t->schedule && t->f->trace.count && !t->scheduled) {
        t->scheduled = 1;
        t->schedule(t, &t->f->trace.events[t->f->trace.count - 1]);
        t->scheduled = 0;
    }
}
/* P8-only override; the SW/P5/P7 must-never-resize wrappers are untouched. */
static inline vhd_status cp_test_resize(void *ctx, uint64_t n)
{
    sw_trace *s = ctx;
    cp_fixture *t = s->observer;
    int fault = sw_attempt(s, WT_RESIZE);
    vhd_status st = VHD_OK;
    if (fault) {
        if (t->resize_mode == 2)
            WT_CHECK(vhd_storage_set_length(s->inner, n) == VHD_OK);
        if (t->resize_mode == 3)
            WT_CHECK(vhd_storage_set_length(s->inner, t->intermediate) == VHD_OK);
        st = s->failure;
    } else
        st = vhd_storage_set_length(s->inner, n);
    WT_CHECK(sw_log(s, (sw_event){WT_RESIZE, n, 0, {st, 0}}));
    return st;
}
static inline vhd_compaction_options cp_options(cp_fixture *t)
{
    vhd_compaction_options o = {0};
    o.compaction_authorized = 1;
    o.storage_contract = CP(QUALIFIED_SHRINK_V1);
    o.accepted_flush_scope = VHD_FLUSH_VOLATILE;
    o.recovery = CP(NONE_AFFIRMED);
    o.coordination = (vhd_compaction_coordination){t, cp_test_enter, cp_test_leave};
    o.allocator = (vhd_allocator){&t->allocator, chain_allocate, chain_deallocate};
    o.max_owned_bytes = 64 * 1024 * 1024;
    o.max_total_bytes = 128 * 1024 * 1024;
    o.max_scan_bytes = UINT64_MAX;
    o.max_work = UINT64_MAX;
    o.max_copy_bytes = UINT64_MAX;
    o.max_pin_read_bytes = 4 * 1024 * 1024;
    o.max_bat_entries = 100000;
    o.max_active_extents = 512;
    o.max_recovery_ranges = 128;
    o.max_inventory = 1024;
    o.max_pins = 4;
    o.max_pin_mappings = 4;
    o.max_deferred = 8;
    o.max_moves = 32;
    return o;
}
static inline void cp_reset(cp_fixture *t)
{
    sw_reset(&t->f->trace);
    t->f->trace.observer = t;
    t->schedule = NULL;
    t->busy_gate = 0;
    t->deny_completion = 0;
    t->deny_at = 0;
    t->gate_calls = 0;
}
static inline cp_fixture *cp_new(uint32_t type, uint64_t capacity, uint32_t block, int mode)
{
    cp_fixture *t = calloc(1, sizeof(*t));
    WT_CHECK(t);
    t->f = sw_new(type, capacity, block, mode);
    t->f->trace.storage.set_length = cp_test_resize;
    t->f->trace.observer = t;
    t->options = cp_options(t);
    if (type == 4) {
        WT_CHECK(diff_init(&t->parent, 2, capacity, block));
        vhd_fixed_options o = {capacity, {&t->pa, dynamic_allocate, dynamic_deallocate}};
        WT_CHECK(vhd_fixed_reader_open(&t->parent.storage, &o, &t->fixed).status == VHD_OK);
        WT_CHECK(vhd_parent_view_from_fixed(t->fixed, &t->parent_view) == VHD_OK);
        t->ancestry =
            (vhd_chain_binding){t->parent_view, NULL, 0, t->f, &t->parent, 22, VHD_BINDING_STABLE};
        t->f->binding.ancestors = &t->ancestry;
    }
    sw_open(t->f);
    t->f->trace.observer = t;
    t->logical = malloc((size_t)capacity);
    WT_CHECK(t->logical);
    WT_CHECK(vhd_sparse_writer_read_at(t->f->writer, 0, t->logical, (size_t)capacity).status ==
             VHD_OK);
    cp_reset(t);
    return t;
}
static inline void cp_open(cp_fixture *t)
{
    vhd_compaction_result r = vhd_compaction_open(t->f->writer, &t->options, &t->context);
    if (r.status != VHD_OK)
        fprintf(stderr, "CP open status=%d check=%d field=%d need=%llu cap=%llu\n", r.status,
                r.check, r.field, (unsigned long long)r.requirement, (unsigned long long)r.limit);
    WT_CHECK(r.status == VHD_OK && t->context && !t->f->trace.calls[WT_WRITE] &&
             !t->f->trace.calls[WT_FLUSH] && !t->f->trace.calls[WT_RESIZE]);
    cp_reset(t);
}
static inline vhd_compaction_diagnostics cp_diag(cp_fixture *t)
{
    vhd_compaction_diagnostics d;
    WT_CHECK(vhd_compaction_get_diagnostics(t->context, &d).status == VHD_OK);
    return d;
}
static inline void cp_close(cp_fixture *t)
{
    t->schedule = NULL;
    t->busy_gate = 0;
    t->deny_completion = 0;
    size_t calls = t->f->trace.count;
    WT_CHECK(vhd_compaction_pin_release(&t->old_pin).status == VHD_OK);
    WT_CHECK(vhd_compaction_pin_release(&t->new_pin).status == VHD_OK);
    WT_CHECK(vhd_compaction_close(&t->context).status == VHD_OK && !t->context);
    WT_CHECK(t->f->trace.count == calls && !t->allocator.used && !t->allocator.bad);
}
static inline void cp_destroy(cp_fixture *t)
{
    cp_close(t);
    sw_destroy(t->f);
    WT_CHECK(vhd_fixed_reader_close(&t->fixed) == VHD_OK && !t->pa.used);
    WT_CHECK(!t->parent.mutations);
    free(t->parent.bytes);
    free(t->logical);
    free(t);
}
/* Independent raw mapping/content oracle plus strict fresh reader on a copy.
 * The original active session and pins are not bypassed by a second live reader. */
static inline void cp_verify_bytes(cp_fixture *t, const unsigned char *bytes, size_t length,
                                   int structural)
{
    diff_image f = t->f->image;
    f.bytes = (unsigned char *)bytes;
    f.size = length;
    f.tail = length - 512;
    for (size_t b = 0; b < f.count; ++b) {
        uint32_t e = sw_u32(bytes + f.table + b * 4);
        if (e == UINT32_MAX) {
            for (size_t j = 0; j < f.block && b * (uint64_t)f.block + j < f.capacity; ++j) {
                uint64_t off = b * (uint64_t)f.block + j;
                WT_CHECK(t->logical[off] == (f.type == 4 ? diff_parent_byte(off) : 0));
            }
            continue;
        }
        uint64_t start = (uint64_t)e * 512;
        WT_CHECK(start + f.stride <= length);
        for (size_t j = 0; j < f.block && b * (uint64_t)f.block + j < f.capacity; ++j) {
            size_t s = j / 512;
            uint64_t off = b * (uint64_t)f.block + j;
            unsigned char actual = (bytes[start + s / 8] & (128u >> (s % 8)))
                                       ? bytes[start + f.bitmap + j]
                                   : f.type == 4 ? diff_parent_byte(off)
                                                 : 0;
            WT_CHECK(actual == t->logical[off]);
        }
    }
    if (!structural)
        return;
    WT_CHECK(length % 512 == 0 && memcmp(bytes, bytes + length - 512, 512) == 0);
    diff_storage(&f);
    dynamic_allocator a = {0};
    unsigned char *got = malloc((size_t)f.capacity);
    WT_CHECK(got);
    if (f.type == 3) {
        vhd_dynamic_reader *r = NULL;
        vhd_dynamic_options o = dynamic_options(&a);
        WT_CHECK(vhd_dynamic_reader_open(&f.storage, &o, &r).status == VHD_OK);
        WT_CHECK(vhd_dynamic_reader_read_at(r, 0, got, (size_t)f.capacity).status == VHD_OK);
        WT_CHECK(vhd_dynamic_reader_close(&r) == VHD_OK);
    } else {
        /* Reopen through the driver's one-link chain reader. The standalone
         * user-mode differencing reader is outside the driver source set. */
        vhd_chain_reader *r = NULL;
        vhd_chain_overlay overlay = {&f.storage, &f};
        vhd_chain_binding binding = {
            t->parent_view, &overlay, 1, t, &t->parent, 1, VHD_BINDING_STABLE
        };
        vhd_chain_options options = {
            1, SIZE_MAX, UINT64_MAX, 4194304, 100000, 100000, UINT64_MAX,
            100000, 100000, UINT64_MAX, {&a, dynamic_allocate, dynamic_deallocate}
        };
        WT_CHECK(vhd_chain_reader_open(t->parent_view, &overlay, 1, &binding, &options, &r).status ==
                 VHD_OK);
        WT_CHECK(vhd_chain_reader_read_at(r, 0, got, (size_t)f.capacity).status == VHD_OK);
        WT_CHECK(vhd_chain_reader_close(&r) == VHD_OK);
    }
    WT_CHECK(!a.used && memcmp(got, t->logical, (size_t)f.capacity) == 0);
    free(got);
}
#endif
