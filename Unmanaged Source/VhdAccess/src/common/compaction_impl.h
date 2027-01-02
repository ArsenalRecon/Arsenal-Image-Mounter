/* Private implementation included by sparse_writer.c so P8 shares its admitted
 * mapping, footer and binding validator. No ordinary WRITE/ZERO path is changed. */
#include "vhd/compaction.h"
#include "zero_retirement_impl.h"
#include "block_zero_impl.h"
#include "zero_write_impl.h"
#define CP(x) VHD_COMPACTION_##x
/* Private inclusion probe counts nested planning visits. No production counter,
 * exported hook or additional runtime state. */
#ifndef VHD_COMPACTION_PLAN_VISIT
#define VHD_COMPACTION_PLAN_VISIT(recovery) ((void)0)
#endif

typedef struct cp_item {
    uint64_t start, end;
    size_t index;
    unsigned role;
} cp_item;
typedef struct cp_move {
    uint32_t block, old_entry, new_entry;
} cp_move;
typedef struct cp_mapping {
    uint32_t block, entry;
} cp_mapping;
typedef struct cp_slot {
    uint64_t generation, offset;
    size_t length, count;
    unsigned active, pending, reading;
    cp_mapping *maps;
    unsigned char *bitmaps;
} cp_slot;
struct vhd_compaction {
    vhd_sparse_writer *writer;
    vhd_compaction_options options;
    vhd_compaction_diagnostics diagnostics;
    unsigned busy, ordinary, unit_active, tail_active, serialized_host;
    uint64_t reserved_source, reserved_destination, reserved_tail;
    cp_item metadata[12];
    size_t metadata_count;
    unsigned char raw_header[1024], scan[1024];
    vhd_dynamic_header header;
    vhd_compaction_range *recovery;
    size_t recovery_count;
    cp_item *inventory;
    size_t inventory_count;
    uint32_t *planning_bat;
    cp_move *moves;
    size_t move_count;
    cp_slot *slots;
    uint64_t *deferred;
    unsigned char *copy;
    uint64_t extent_bytes, allocation_bytes;
};
static vhd_compaction_result cp_result(void)
{
    vhd_compaction_result r = {0};
    r.range_index = UINT64_MAX;
    r.other_index = UINT64_MAX;
    return r;
}
static int cp_error(vhd_compaction_result *r, vhd_status s, vhd_compaction_check c,
                    vhd_compaction_field f)
{
    r->status = s;
    r->check = c;
    r->field = f;
    return 0;
}
static int cp_cap(vhd_compaction_result *r, uint64_t n, uint64_t cap, vhd_compaction_field f)
{
    if (n <= cap)
        return 1;
    r->requirement = n;
    r->limit = cap;
    return cp_error(r, VHD_OUT_OF_RANGE, CP(CHECK_RESOURCE_LIMIT), f);
}
static int cp_sum(vhd_compaction_result *r, uint64_t a, uint64_t b, uint64_t *n,
                  vhd_compaction_field f)
{
    if (vhd_checked_add_u64(a, b, n) == VHD_OK)
        return 1;
    r->requirement_overflow = 1;
    return cp_error(r, VHD_OUT_OF_RANGE, CP(CHECK_RESOURCE_LIMIT), f);
}
static int cp_mul(vhd_compaction_result *r, uint64_t a, uint64_t b, uint64_t *n,
                  vhd_compaction_field f)
{
    if (vhd_checked_mul_u64(a, b, n) == VHD_OK)
        return 1;
    r->requirement_overflow = 1;
    return cp_error(r, VHD_OUT_OF_RANGE, CP(CHECK_RESOURCE_LIMIT), f);
}
static int cp_equal(const unsigned char *a, const unsigned char *b, size_t n)
{
    for (size_t i = 0; i < n; ++i)
        if (a[i] != b[i])
            return 0;
    return 1;
}
static int cp_overlap(uint64_t a, uint64_t ae, uint64_t b, uint64_t be) { return a < be && b < ae; }
static int cp_enter(vhd_compaction *c, vhd_compaction_gate g, uint32_t completion)
{
    return c->options.coordination.enter(c->options.coordination.context, g, completion) == 1;
}
static void cp_leave(vhd_compaction *c, vhd_compaction_gate g)
{
    c->options.coordination.leave(c->options.coordination.context, g);
}
/* Caller holds CONTROL. First cause is shared by compaction and every pin. */
static void cp_latch(vhd_compaction *c, vhd_compaction_result *r)
{
    vhd_sparse_writer *w = c->writer;
    int terminal = r->check == CP(CHECK_BACKEND_CONTRACT) || r->check == CP(CHECK_BINDING) ||
                   r->check == CP(CHECK_COORDINATION) ||
                   (r->status != VHD_OK && r->effect_attempted);
    if (!terminal)
        return;
    r->state_after = SW(FAILED);
    if (r->check == CP(CHECK_BACKEND_CONTRACT) || r->check == CP(CHECK_BINDING) ||
        r->check == CP(CHECK_COORDINATION)) {
        r->logical_content = CP(INDETERMINATE);
        r->visible_structure = CP(INDETERMINATE);
        r->persisted_structure = CP(INDETERMINATE);
        r->persistence = SW(INDETERMINATE);
    }
    if (!c->diagnostics.terminal_present) {
        c->diagnostics.terminal_present = 1;
        c->diagnostics.terminal_cause = *r;
    }
    if (!w->diagnostics.terminal_present) {
        vhd_sparse_writer_record *t = &w->diagnostics.terminal_cause;
        begin(w, t, SW(OPERATION_NONE));
        t->status = r->status;
        t->state_after = SW(FAILED);
        t->check = r->check == CP(CHECK_BINDING) || r->check == CP(CHECK_COORDINATION)
                       ? SW(CHECK_BINDING)
                   : r->check == CP(CHECK_BACKEND_CONTRACT) ? SW(CHECK_BACKEND_CONTRACT)
                                                            : SW(CHECK_WRITE);
        t->request_effect_attempted = r->effect_attempted;
        t->callback_offset = r->callback_offset;
        t->callback_length = r->callback_length;
        t->underlying = r->underlying;
        w->diagnostics.terminal_present = 1;
    }
    w->diagnostics.state = SW(FAILED);
    c->diagnostics.state = SW(FAILED);
}
static void cp_nested(vhd_compaction_result *r, const vhd_sparse_writer_record *s)
{
    r->nested_writer = (vhd_compaction_nested){s->status,
                                               s->check,
                                               s->field,
                                               s->phase,
                                               s->dynamic_check,
                                               s->differencing_check,
                                               s->ancestor_result,
                                               s->requirement,
                                               s->limit,
                                               s->requirement_overflow,
                                               s->request_effect_attempted};
}
static int cp_valid(vhd_compaction *c, vhd_compaction_result *r)
{
    if (c->writer->diagnostics.state == SW(FAILED))
        return cp_error(r, VHD_INVALID_ARGUMENT, CP(CHECK_SESSION_FAILED), CP(FIELD_NONE));
    vhd_sparse_writer_record nested;
    begin(c->writer, &nested, SW(OPERATION_NONE));
    if (!live(c->writer, &nested)) {
        cp_nested(r, &nested);
        cp_error(r, r->nested_writer.status,
                 r->nested_writer.check == SW(CHECK_BINDING) ? CP(CHECK_BINDING)
                                                             : CP(CHECK_BACKEND_CONTRACT),
                 CP(FIELD_BINDING));
        cp_latch(c, r);
        return 0;
    }
    return 1;
}
/* If completion coordination is lost, no new I/O is issued. Shared state can
 * only be latched under restored CONTROL; retain reservations until then. */
static int cp_control(vhd_compaction *c, vhd_compaction_result *r, uint32_t completion)
{
    if (cp_enter(c, CP(CONTROL), completion))
        return 1;
    if (completion) {
        cp_error(r, VHD_INVALID_BINDING, CP(CHECK_COORDINATION), CP(FIELD_COORDINATION));
        if (cp_enter(c, CP(CONTROL), 2)) {
            cp_latch(c, r);
            cp_leave(c, CP(CONTROL));
        }
    } else {
        r->condition = CP(COORDINATION_BUSY);
        r->more_work = 1;
    }
    return 0;
}
/* Only completion bookkeeping may use the failure fallback. Callers holding
 * this gate must not issue I/O or adopt an uncompleted publication. */
static int cp_bookkeeping(vhd_compaction *c, vhd_compaction_result *r)
{
    if (cp_enter(c, CP(CONTROL), 1))
        return 1;
    cp_error(r, VHD_INVALID_BINDING, CP(CHECK_COORDINATION), CP(FIELD_COORDINATION));
    if (!cp_enter(c, CP(CONTROL), 2))
        return 0; /* Violates the admitted owner contract. */
    cp_latch(c, r);
    return 1;
}
static void cp_start(vhd_compaction *c, vhd_compaction_result *r)
{
    r->state_before = c->writer->diagnostics.state;
    r->state_after = r->state_before;
    r->original_length = c->writer->info.footer.backing_length;
    r->established_length = r->original_length;
    r->establishment_valid = 1;
}
static size_t cp_pins(const vhd_compaction *c)
{
    size_t n = 0;
    for (size_t i = 0; i < c->options.max_pins; ++i)
        if (c->slots[i].active)
            ++n;
    return n;
}
static int cp_pinned(const vhd_compaction *c, uint64_t start)
{
    for (size_t i = 0; i < c->options.max_pins; ++i)
        if (c->slots[i].active)
            for (size_t j = 0; j < c->slots[i].count; ++j)
                if (c->slots[i].maps[j].entry != UINT32_MAX &&
                    (uint64_t)c->slots[i].maps[j].entry * 512 == start)
                    return 1;
    return 0;
}
static size_t cp_deferred(vhd_compaction *c)
{
    size_t n = 0;
    for (size_t i = 0; i < c->options.max_deferred; ++i)
        if (c->deferred[i]) {
            if (!cp_pinned(c, c->deferred[i]))
                c->deferred[i] = 0;
            else
                ++n;
        }
    return n;
}
static int cp_recovery(const vhd_compaction *c, uint64_t start, uint64_t n)
{
    for (size_t i = 0; i < c->recovery_count; ++i) {
        VHD_COMPACTION_PLAN_VISIT(1);
        if (cp_overlap(start, start + n, c->recovery[i].offset,
                       c->recovery[i].offset + c->recovery[i].length))
            return 1;
    }
    return 0;
}
static void cp_assess(vhd_compaction_result *r)
{
    r->logical_content = CP(PRESERVED_UNDER_CONTRACT);
    r->visible_structure = CP(VALID_UNDER_CONTRACT);
    r->persisted_structure = CP(VALID_UNDER_CONTRACT);
}
/* One callback gate, never a whole COMPACT gate. Records/terminal state are
 * accounted under CONTROL before releasing the callback gate to other readers. */
static vhd_io_result cp_callback(vhd_compaction *c, vhd_compaction_result *r, unsigned op,
                                 uint64_t off, void *dst, const void *src, size_t n,
                                 uint64_t *length)
{
    vhd_io_result out = {VHD_OK, 0};
    uint32_t completion =
        (r->phase >= CP(SOURCE) && r->phase <= CP(LENGTH_FLUSH)) || r->effect_attempted;
    vhd_compaction_gate g = op == 5 ? CP(ANCESTOR) : CP(CALLBACK);
    if (!cp_enter(c, g, completion)) {
        if (completion)
            cp_error(r, VHD_INVALID_BINDING, CP(CHECK_COORDINATION), CP(FIELD_COORDINATION));
        else {
            r->condition = CP(COORDINATION_BUSY);
            r->more_work = 1;
        }
        return (vhd_io_result){r->status, 0};
    }
    if (!cp_control(c, r, completion)) {
        cp_leave(c, g);
        return (vhd_io_result){r->status, 0};
    }
    if (!cp_valid(c, r)) {
        cp_leave(c, CP(CONTROL));
        cp_leave(c, g);
        return (vhd_io_result){r->status, 0};
    }
    r->callback_offset = off;
    r->callback_length = n;
    if (op == 1 || op == 2 || op == 4)
        r->effect_attempted = 1;
    cp_leave(c, CP(CONTROL));
    if (op == 0)
        out = vhd_storage_read_at(c->writer->storage, off, dst, n);
    else if (op == 1)
        out = vhd_storage_write_at(c->writer->storage, off, src, n);
    else if (op == 2)
        out.status = vhd_storage_flush(c->writer->storage);
    else if (op == 3)
        out.status = vhd_storage_get_length(c->writer->storage, length);
    else if (op == 4)
        out.status = vhd_storage_set_length(c->writer->storage, off);
    else {
        vhd_chain_read_detail detail = {0};
        out = c->writer->chain ? vhd_chain_read_observed(c->writer->chain, off, dst, n, &detail)
                               : vhd_parent_read(c->writer->ancestry.base, off, dst, n);
    }
    r->underlying = out;
    if (op == 1)
        r->physical_prefix += out.transferred;
    if (r->phase == CP(PIN_READ))
        r->logical_transferred += out.transferred;
    if (!cp_control(c, r, 1)) {
        cp_leave(c, g);
        return (vhd_io_result){r->status, out.transferred};
    }
    if (out.status == VHD_INVALID_BACKEND ||
        ((op == 0 || op == 5) &&
         (out.status == VHD_END_OF_FILE || out.status == VHD_TRUNCATED_METADATA ||
          (out.status == VHD_OK && out.transferred == 0))) ||
        (op == 5 && out.status == VHD_OK && out.transferred != n))
        cp_error(r, VHD_INVALID_BACKEND, CP(CHECK_BACKEND_CONTRACT), CP(FIELD_STORAGE));
    else if (out.status == VHD_INVALID_BINDING)
        cp_error(r, out.status, CP(CHECK_BINDING), CP(FIELD_BINDING));
    else if (out.status != VHD_OK)
        cp_error(r, out.status, r->check, CP(FIELD_NONE));
    else if (op == 1 && out.transferred == 0)
        cp_error(r, VHD_NO_PROGRESS, r->check, CP(FIELD_NONE));
    if (c->writer->diagnostics.state != SW(FAILED))
        (void)cp_valid(c, r);
    else if (r->status == VHD_OK)
        cp_error(r, VHD_INVALID_ARGUMENT, CP(CHECK_SESSION_FAILED), CP(FIELD_NONE));
    if (r->status != VHD_OK) {
        if (r->tail.attempted)
            r->tail.status = r->status;
        else if (r->relocation.applicable)
            r->relocation.status = r->status;
        if (op == 1 || op == 2 || op == 4)
            r->persistence = SW(INDETERMINATE);
        cp_latch(c, r);
    }
    cp_leave(c, CP(CONTROL));
    cp_leave(c, g);
    out.status = r->status;
    return out;
}
static int cp_io(vhd_compaction *c, vhd_compaction_result *r, uint64_t off, void *dst,
                 const void *src, size_t n)
{
    size_t done = 0;
    r->physical_prefix = 0;
    while (done < n) {
        size_t chunk = n - done;
        if (chunk > c->writer->admitted.max_transfer)
            chunk = c->writer->admitted.max_transfer;
        vhd_io_result x =
            cp_callback(c, r, src ? 1u : 0u, off + done, dst ? (unsigned char *)dst + done : NULL,
                        src ? (const unsigned char *)src + done : NULL, chunk, NULL);
        done += x.transferred;
        if (src)
            r->physical_prefix = done;
        if (x.status != VHD_OK || r->condition == CP(COORDINATION_BUSY))
            return 0;
    }
    return 1;
}
static int cp_barrier(vhd_compaction *c, vhd_compaction_result *r, vhd_compaction_phase phase,
                      unsigned bit)
{
    r->phase = phase;
    r->check = CP(CHECK_FLUSH);
    if (cp_callback(c, r, 2, 0, NULL, NULL, 0, NULL).status != VHD_OK ||
        r->condition == CP(COORDINATION_BUSY)) {
        r->persistence = SW(INDETERMINATE);
        return 0;
    }
    r->barriers |= 1u << bit;
    r->persistence = SW(SELECTED_SCOPE_ESTABLISHED);
    return 1;
}
static int cp_add_item(vhd_compaction *c, vhd_compaction_result *r, uint64_t start, uint64_t n,
                       unsigned role, size_t index)
{
    uint64_t end;
    if (!cp_sum(r, start, n, &end, CP(FIELD_EXTENTS)))
        return 0;
    if (!n || end > c->writer->info.footer.backing_length) {
        r->range = (vhd_compaction_range){start, n};
        return cp_error(r, VHD_INVALID_METADATA, CP(CHECK_INVENTORY), CP(FIELD_EXTENTS));
    }
    if (!cp_cap(r, c->inventory_count + 1, c->options.max_inventory, CP(FIELD_MAX_INVENTORY)))
        return 0;
    c->inventory[c->inventory_count++] = (cp_item){start, end, index, role};
    return 1;
}
/* Equal starts retain the metadata/trailer/BAT admission order used for overlap
 * diagnostics. Within a role, entries are originally appended by index. */
static int cp_item_before(const cp_item *a, const cp_item *b)
{
    if (a->start != b->start) return a->start < b->start;
    if (a->role != b->role) return a->role < b->role;
    return a->index < b->index;
}
static void cp_sift(cp_item *items, size_t root, size_t count)
{
    cp_item value = items[root];
    while (root < count / 2) {
        size_t child = root * 2 + 1;
        if (child + 1 < count && cp_item_before(&items[child], &items[child + 1]))
            ++child;
        if (!cp_item_before(&value, &items[child])) break;
        items[root] = items[child];
        root = child;
    }
    items[root] = value;
}
static void cp_sort(cp_item *items, size_t count)
{
    for (size_t i = count / 2; i != 0; --i)
        cp_sift(items, i - 1, count);
    for (size_t n = count; n > 1; --n) {
        cp_item top = items[0];
        items[0] = items[n - 1];
        items[n - 1] = top;
        cp_sift(items, 0, n - 1);
    }
}
static int cp_inventory_mode(vhd_compaction *c, vhd_compaction_result *r, const uint32_t *bat,
                             int trailer, int recovery)
{
    c->inventory_count = 0;
    for (size_t i = 0; i < c->metadata_count; ++i) {
        cp_item e = c->metadata[i];
        if (!cp_add_item(c, r, e.start, e.end - e.start, e.role, e.index))
            return 0;
    }
    if (trailer &&
        !cp_add_item(c, r, c->writer->info.footer.backing_length - 512, 512, 2, SIZE_MAX))
        return 0;
    for (size_t i = 0; i < c->writer->info.bat_entries; ++i)
        if (bat[i] != UINT32_MAX)
            if (!cp_add_item(c, r, (uint64_t)bat[i] * 512, c->extent_bytes, 3, i))
                return 0;
    cp_sort(c->inventory, c->inventory_count);
    for (size_t i = 1; i < c->inventory_count; ++i)
        if (c->inventory[i].start < c->inventory[i - 1].end) {
            cp_item a = c->inventory[i - 1], b = c->inventory[i];
            r->range = (vhd_compaction_range){a.start, a.end - a.start};
            r->other_range = (vhd_compaction_range){b.start, b.end - b.start};
            r->range_index = a.index;
            r->other_index = b.index;
            return cp_error(r, VHD_INVALID_METADATA, CP(CHECK_INVENTORY), CP(FIELD_EXTENTS));
        }
    size_t sorted_count = c->inventory_count;
    for (size_t i = 0; recovery && i < c->recovery_count; ++i)
        if (!cp_add_item(c, r, c->recovery[i].offset, c->recovery[i].length, 4, i))
            return 0;
    for (size_t i = 0; i < c->options.max_pins; ++i)
        if (c->slots[i].active)
            for (size_t j = 0; j < c->slots[i].count; ++j)
                if (c->slots[i].maps[j].entry != UINT32_MAX &&
                    !cp_add_item(c, r, (uint64_t)c->slots[i].maps[j].entry * 512, c->extent_bytes,
                                 5, i))
                    return 0;
    for (size_t i = 0; i < c->options.max_deferred; ++i)
        if (c->deferred[i] && !cp_add_item(c, r, c->deferred[i], c->extent_bytes, 6, i))
            return 0;
    if (c->inventory_count != sorted_count)
        cp_sort(c->inventory, c->inventory_count);
    return 1;
}
static int cp_inventory(vhd_compaction *c, vhd_compaction_result *r, const uint32_t *bat,
                        int trailer)
{
    return cp_inventory_mode(c, r, bat, trailer, 1);
}
static int cp_choose(vhd_compaction *c, const uint32_t *bat, cp_move *m, int recovery)
{
    uint64_t end = 0;
    for (size_t i = 0; i < c->inventory_count; ++i) {
        uint64_t start;
        if (vhd_round_up_u64(end, 512, &start) != VHD_OK)
            return 0;
        if (c->inventory[i].start >= start && c->inventory[i].start - start >= c->extent_bytes &&
            start / 512 < UINT32_MAX) {
            uint64_t best = 0;
            size_t block = SIZE_MAX;
            for (size_t j = 0; j < c->writer->info.bat_entries; ++j) {
                VHD_COMPACTION_PLAN_VISIT(0);
                if (bat[j] != UINT32_MAX) {
                    uint64_t source = (uint64_t)bat[j] * 512;
                    if (source >= start + c->extent_bytes && source > best &&
                        (!recovery ||
                         (!cp_recovery(c, source, c->extent_bytes) &&
                          !cp_recovery(c, c->writer->info.table_offset + j * UINT64_C(4), 4)))) {
                        best = source;
                        block = j;
                    }
                }
            }
            if (block != SIZE_MAX) {
                *m = (cp_move){(uint32_t)block, bat[block], (uint32_t)(start / 512)};
                return 1;
            }
        }
        if (end < c->inventory[i].end)
            end = c->inventory[i].end;
    }
    return 0;
}
/* The serialized HOST pass has no recovery ranges or pins. The last mapped
 * physical extent is the only source we need to consider: if it cannot fit
 * an earlier hole, no other live extent can shorten the physical tail. */
static int cp_choose_host(vhd_compaction *c, cp_move *move)
{
    size_t last = c->inventory_count;
    while (last && c->inventory[last - 1].role != 3) --last;
    if (!last) return 0;
    cp_item source = c->inventory[last - 1];
    uint64_t end = 0;
    for (size_t i = 0; i < last; ++i) {
        cp_item item = c->inventory[i];
        /* All items in this private classic-VHD inventory are sector aligned. */
        if (item.start - end >= c->extent_bytes && end / 512 < UINT32_MAX) {
            *move = (cp_move){(uint32_t)source.index, (uint32_t)(source.start / 512), (uint32_t)(end / 512)};
            return 1;
        }
        end = item.end;
    }
    return 0;
}
/* Diagnostic counterfactual only: retain metadata, active extents and reader
 * protection, omit immutable recovery ranges. Never execute this plan. */
static int cp_recovery_obstructs(vhd_compaction *c, vhd_compaction_result *r)
{
    cp_move unused;
    uint64_t high = 0, footer, length;
    if (!c->recovery_count)
        return 0;
    if (!cp_inventory_mode(c, r, c->writer->bat, 1, 0))
        return 0;
    if (cp_choose(c, c->writer->bat, &unused, 0))
        return 1;
    if (!cp_inventory_mode(c, r, c->writer->bat, 0, 0))
        return 0;
#if defined(_MSC_VER)
    /* Keep this bounded max reduction scalar: MSVC otherwise emits a user-CRT
     * __isa_available dispatch dependency in the optimized x64 common object. */
#pragma loop(no_vector)
#endif
    for (size_t i = 0; i < c->inventory_count; ++i)
        if (high < c->inventory[i].end)
            high = c->inventory[i].end;
    return vhd_round_up_u64(high, 512, &footer) == VHD_OK &&
           vhd_checked_add_u64(footer, 512, &length) == VHD_OK &&
           length < c->writer->info.footer.backing_length;
}
static int cp_scan(vhd_compaction *c, vhd_compaction_result *r, int initial)
{
    vhd_sparse_writer *w = c->writer;
    uint64_t length = 0;
    r->phase = CP(SCAN);
    r->check = CP(CHECK_LENGTH);
    if (cp_callback(c, r, 3, 0, NULL, NULL, 0, &length).status != VHD_OK || r->condition)
        return 0;
    if (length != w->info.footer.backing_length)
        return cp_error(r, VHD_INVALID_BACKEND, CP(CHECK_BACKEND_CONTRACT), CP(FIELD_STORAGE));
    r->check = CP(CHECK_SOURCE_READ);
    if (!cp_io(c, r, 0, c->scan, NULL, 512) || !cp_equal(c->scan, w->footer, 512))
        goto mismatch;
    if (!cp_io(c, r, length - 512, c->scan, NULL, 512) || !cp_equal(c->scan, w->footer, 512))
        goto mismatch;
    if (!cp_io(c, r, w->info.footer.data_offset, c->scan, NULL, 1024))
        return 0;
    if (initial) {
        for (size_t i = 0; i < 1024; ++i)
            c->raw_header[i] = c->scan[i];
        if (vhd_decode_dynamic_header(c->scan, 1024, &c->header) != VHD_OK ||
            c->header.table_offset != w->info.table_offset ||
            c->header.max_table_entries != w->info.bat_entries ||
            c->header.block_size != w->info.block_size)
            goto mismatch;
        if (c->serialized_host) {
            if (c->header.data_offset != UINT64_MAX) goto mismatch;
            for (size_t i = 40; i < sizeof(c->raw_header); ++i)
                if (c->scan[i] != 0) goto mismatch;
            /* The one worker owns the same exclusive object for this entire
             * pass. The writer validated the BAT on open and adopts only
             * successfully published changes; cp_inventory checks its bounds. */
            return 1;
        }
    } else if (!cp_equal(c->scan, c->raw_header, 1024))
        goto mismatch;
    for (size_t i = 0; i < w->info.bat_entries;) {
        size_t n = w->info.bat_entries - i;
        if (n > 256)
            n = 256;
        if (!cp_io(c, r, w->info.table_offset + i * UINT64_C(4), c->scan, NULL, n * 4))
            return 0;
        for (size_t j = 0; j < n; ++j) {
            unsigned char *p = c->scan + j * 4;
            uint32_t e = (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
            if (e != w->bat[i + j])
                goto mismatch;
        }
        i += n;
    }
    return 1;
mismatch:
    if (r->status != VHD_OK || r->condition)
        return 0;
    return cp_error(r, VHD_INVALID_BACKEND, CP(CHECK_BACKEND_CONTRACT), CP(FIELD_STORAGE));
}
/* All arena pieces have uint64/pointer alignment; padding is included. */
static int cp_piece(vhd_compaction_result *r, uint64_t count, uint64_t size, uint64_t *total)
{
    uint64_t n;
    return cp_mul(r, count, size, &n, CP(FIELD_MAX_OWNED_BYTES)) &&
           cp_sum(r, n, 7, &n, CP(FIELD_MAX_OWNED_BYTES)) &&
           cp_sum(r, *total, n & ~UINT64_C(7), total, CP(FIELD_MAX_OWNED_BYTES));
}
static void *cp_take(unsigned char **p, size_t n)
{
    void *v = *p;
    *p += (n + 7) & ~(size_t)7;
    return v;
}
static void cp_snapshot(vhd_compaction *c, vhd_compaction_result *r)
{
    vhd_compaction_accounting *a = &c->diagnostics.accounting;
    a->pins = cp_pins(c);
    a->deferred_sources = cp_deferred(c);
    a->aggregate_retained = c->allocation_bytes + c->writer->memory.live + c->writer->memory.base;
    if (a->aggregate_peak < a->aggregate_retained)
        a->aggregate_peak = a->aggregate_retained;
    r->pins = a->pins;
    r->deferred_sources = a->deferred_sources;
    r->state_after = c->writer->diagnostics.state;
    c->diagnostics.state = r->state_after;
}
static vhd_compaction_result cp_finish(vhd_compaction *c, vhd_compaction_result r, int record)
{
    if (!cp_bookkeeping(c, &r))
        return r;
    cp_latch(c, &r);
    cp_snapshot(c, &r);
    if (record)
        c->diagnostics.last_operation = r;
    cp_leave(c, CP(CONTROL));
    return r;
}
static vhd_compaction_result cp_open_context(vhd_sparse_writer *w, const vhd_compaction_options *o,
                                             vhd_compaction **out, int serialized_host)
{
    vhd_compaction_result r = cp_result();
    vhd_compaction *c = NULL;
    uint64_t total = 0, maps, bitmap_bytes, inventory, scan, work, n, rounds, recovery_work;
    unsigned char *arena;
    r.phase = CP(ADMISSION);
#define CP_FAIL(s, k, f)                                                                           \
    do {                                                                                           \
        cp_error(&r, (s), CP(CHECK_##k), CP(FIELD_##f));                                           \
        goto done;                                                                                 \
    } while (0)
    if (out == NULL || *out != NULL)
        CP_FAIL(VHD_INVALID_ARGUMENT, ARGUMENT, OUTPUT);
    if (w == NULL)
        CP_FAIL(VHD_INVALID_ARGUMENT, ARGUMENT, BINDING);
    if (w->diagnostics.state == SW(FAILED))
        CP_FAIL(VHD_INVALID_ARGUMENT, SESSION_FAILED, NONE);
    if (o == NULL)
        CP_FAIL(VHD_INVALID_ARGUMENT, ARGUMENT, OPTIONS);
    if (o->allocator.allocate == NULL || o->allocator.deallocate == NULL)
        CP_FAIL(VHD_INVALID_ARGUMENT, ARGUMENT, ALLOCATOR);
    if (o->coordination.enter == NULL || o->coordination.leave == NULL)
        CP_FAIL(VHD_INVALID_ARGUMENT, ARGUMENT, COORDINATION);
#define CP_POS(x, F)                                                                               \
    if (!o->x)                                                                                     \
    CP_FAIL(VHD_INVALID_ARGUMENT, ARGUMENT, F)
    CP_POS(max_owned_bytes, MAX_OWNED_BYTES);
    CP_POS(max_total_bytes, MAX_TOTAL_BYTES);
    CP_POS(max_scan_bytes, MAX_SCAN_BYTES);
    CP_POS(max_work, MAX_WORK);
    CP_POS(max_copy_bytes, MAX_COPY_BYTES);
    CP_POS(max_pin_read_bytes, MAX_PIN_READ_BYTES);
    CP_POS(max_bat_entries, MAX_BAT_ENTRIES);
    CP_POS(max_inventory, MAX_INVENTORY);
    CP_POS(max_pins, MAX_PINS);
    CP_POS(max_pin_mappings, MAX_PIN_MAPPINGS);
    CP_POS(max_moves, MAX_MOVES);
#undef CP_POS
    if (o->accepted_flush_scope != VHD_FLUSH_VOLATILE && o->accepted_flush_scope != VHD_FLUSH_HOST)
        CP_FAIL(VHD_INVALID_ARGUMENT, ARGUMENT, FLUSH_SCOPE);
    if ((o->recovery == CP(NONE_AFFIRMED) && (o->recovery_count || o->recovery_ranges)) ||
        (o->recovery == CP(RANGES_AFFIRMED) && (!o->recovery_count || !o->recovery_ranges)))
        CP_FAIL(VHD_INVALID_ARGUMENT, ARGUMENT, RECOVERY_RANGES);
    if (o->compaction_authorized != 1)
        CP_FAIL(VHD_INVALID_ARGUMENT, OWNER_AUTHORIZATION, COMPACTION_AUTHORIZED);
    if (o->recovery != CP(NONE_AFFIRMED) && o->recovery != CP(RANGES_AFFIRMED))
        CP_FAIL(VHD_NOT_SUPPORTED, RECOVERY_PROTECTION, RECOVERY_PROTECTION);
    if (w->compaction_owner)
        CP_FAIL(VHD_INVALID_ARGUMENT, ARGUMENT, BINDING);
    vhd_sparse_writer_record nested;
    begin(w, &nested, SW(OPERATION_NONE));
    if (!live(w, &nested)) {
        cp_nested(&r, &nested);
        CP_FAIL(nested.status, BINDING, BINDING);
    }
    if (!(w->admitted.flags & VHD_STORAGE_WRITABLE))
        CP_FAIL(VHD_READ_ONLY, STORAGE, STORAGE);
    if (o->storage_contract != CP(QUALIFIED_SHRINK_V1) || !w->admitted.set_length ||
        w->admitted.max_transfer < 4)
        CP_FAIL(VHD_NOT_SUPPORTED, STORAGE_CONTRACT, STORAGE_CONTRACT);
    if (o->accepted_flush_scope != w->options.accepted_flush_scope ||
        w->admitted.flush_scope != o->accepted_flush_scope)
        CP_FAIL(VHD_NOT_SUPPORTED, FLUSH_SCOPE, FLUSH_SCOPE);
    /* Ordinary CREATE grants a mutable classic standalone image. Restrict
     * inferred absence of format recovery ranges to the canonical metadata
     * layout, matching footers and the strictly validated type-3 header.
     * A recovery/footer disagreement never reaches the ordinary writer. */
    if (serialized_host && (!w->options.initialize_write_blocks || w->member_count ||
        w->info.footer.features != 2 || w->info.footer.saved_state ||
        w->info.footer.data_offset != 512 || w->info.table_offset != 1536 ||
        o->accepted_flush_scope != VHD_FLUSH_HOST || o->recovery != CP(NONE_AFFIRMED) ||
        o->max_moves != 1 || o->max_pins != 1 || o->max_pin_mappings != 1 || o->max_deferred != 1))
        CP_FAIL(VHD_NOT_SUPPORTED, RECOVERY_PROTECTION, RECOVERY_PROTECTION);
    if (!cp_cap(&r, w->info.bat_entries, o->max_bat_entries, CP(FIELD_MAX_BAT_ENTRIES)) ||
        !cp_cap(&r, w->info.allocated_extents, o->max_active_extents,
                CP(FIELD_MAX_ACTIVE_EXTENTS)) ||
        !cp_cap(&r, o->recovery_count, o->max_recovery_ranges, CP(FIELD_MAX_RECOVERY_RANGES)))
        goto done;
    if (!cp_mul(&r, o->max_pins, o->max_pin_mappings, &maps, CP(FIELD_MAX_PIN_MAPPINGS)) ||
        !cp_mul(&r, maps, w->bitmap_bytes, &bitmap_bytes, CP(FIELD_MAX_OWNED_BYTES)))
        goto done;
    /* 4+8 metadata/reservations, active bounds, recovery, pins, deferred, two in-flight. */
    inventory = 14;
    if (!cp_sum(&r, inventory, o->max_active_extents, &inventory, CP(FIELD_MAX_INVENTORY)) ||
        !cp_sum(&r, inventory, o->recovery_count, &inventory, CP(FIELD_MAX_INVENTORY)) ||
        !cp_sum(&r, inventory, maps, &inventory, CP(FIELD_MAX_INVENTORY)) ||
        !cp_sum(&r, inventory, o->max_deferred, &inventory, CP(FIELD_MAX_INVENTORY)) ||
        !cp_cap(&r, inventory, o->max_inventory, CP(FIELD_MAX_INVENTORY)))
        goto done;
    scan = 2048 + (serialized_host ? 0 : (uint64_t)w->info.bat_entries * 4);
    if (!cp_cap(&r, scan, o->max_scan_bytes, CP(FIELD_MAX_SCAN_BYTES)))
        goto done;
    /* I=reserved inventory, N=BAT entries, R=input recovery ranges, P=max moves.
     * At most 2P+5 inventory rebuilds (up to two heap sorts each), admission
     * recovery sorting/union and linear inventory/pin/deferred passes fit in
     * (4P+16)I^2. BAT rebuild/copy/scan passes fit in (4P+8)N.
     * P+1 planned choices plus one diagnostic counterfactual each visit at most
     * I*N BAT candidates, with up to two R-entry recovery scans per candidate.
     * Reserve all visits before allocation/effects, including the counterfactual.
     */
    if (serialized_host) {
        /* Up to two heap sorts of at most UINT32_MAX entries, two BAT walks
         * and linear source selection, reservation and tail checks. */
        if (!cp_mul(&r, inventory, 512, &work, CP(FIELD_MAX_WORK)) ||
            !cp_sum(&r, work, 2 * (uint64_t)w->info.bat_entries, &work, CP(FIELD_MAX_WORK)) ||
            !cp_cap(&r, work, o->max_work, CP(FIELD_MAX_WORK))) goto done;
    } else if (!cp_mul(&r, o->max_moves, 4, &n, CP(FIELD_MAX_WORK)) ||
        !cp_sum(&r, n, 16, &n, CP(FIELD_MAX_WORK)) ||
        !cp_mul(&r, inventory, inventory, &work, CP(FIELD_MAX_WORK)) ||
        !cp_mul(&r, work, n, &work, CP(FIELD_MAX_WORK)) ||
        !cp_mul(&r, o->max_moves, 4, &n, CP(FIELD_MAX_WORK)) ||
        !cp_sum(&r, n, 8, &n, CP(FIELD_MAX_WORK)) ||
        !cp_mul(&r, n, w->info.bat_entries, &n, CP(FIELD_MAX_WORK)) ||
        !cp_sum(&r, work, n, &work, CP(FIELD_MAX_WORK)) ||
        !cp_mul(&r, o->recovery_count, 2, &recovery_work, CP(FIELD_MAX_WORK)) ||
        !cp_sum(&r, recovery_work, 1, &recovery_work, CP(FIELD_MAX_WORK)) ||
        !cp_sum(&r, o->max_moves, 2, &rounds, CP(FIELD_MAX_WORK)) ||
        !cp_mul(&r, inventory, w->info.bat_entries, &n, CP(FIELD_MAX_WORK)) ||
        !cp_mul(&r, n, rounds, &n, CP(FIELD_MAX_WORK)) ||
        !cp_mul(&r, n, recovery_work, &n, CP(FIELD_MAX_WORK)) ||
        !cp_sum(&r, work, n, &work, CP(FIELD_MAX_WORK)) ||
        !cp_cap(&r, work, o->max_work, CP(FIELD_MAX_WORK)))
        goto done;
    if (!cp_piece(&r, 1, sizeof(*c), &total) ||
        !cp_piece(&r, o->recovery_count, sizeof(vhd_compaction_range), &total) ||
        !cp_piece(&r, o->max_inventory, sizeof(cp_item), &total) ||
        !cp_piece(&r, serialized_host ? 0 : w->info.bat_entries, sizeof(uint32_t), &total) ||
        !cp_piece(&r, o->max_moves, sizeof(cp_move), &total) ||
        !cp_piece(&r, o->max_pins, sizeof(cp_slot), &total) ||
        !cp_piece(&r, maps, sizeof(cp_mapping), &total) || !cp_piece(&r, bitmap_bytes, 1, &total) ||
        !cp_piece(&r, o->max_deferred, sizeof(uint64_t), &total) ||
        !cp_piece(&r, 1, w->bitmap_bytes + (uint64_t)w->info.block_size, &total) ||
        !cp_cap(&r, total, SIZE_MAX, CP(FIELD_MAX_OWNED_BYTES)) ||
        !cp_cap(&r, total, o->max_owned_bytes, CP(FIELD_MAX_OWNED_BYTES)) ||
        !cp_sum(&r, total, w->memory.live, &n, CP(FIELD_MAX_TOTAL_BYTES)) ||
        !cp_sum(&r, n, w->memory.base, &n, CP(FIELD_MAX_TOTAL_BYTES)) ||
        !cp_cap(&r, n, o->max_total_bytes, CP(FIELD_MAX_TOTAL_BYTES)))
        goto done;
    for (size_t i = 0; i < o->recovery_count; ++i) {
        vhd_compaction_range e = o->recovery_ranges[i];
        r.range_index = i;
        r.range = e;
        if (!e.length || e.offset > w->info.footer.backing_length ||
            e.length > w->info.footer.backing_length - e.offset)
            CP_FAIL(VHD_OUT_OF_RANGE, RECOVERY_RANGE, RECOVERY_RANGES);
    }
    c = o->allocator.allocate(o->allocator.context, (size_t)total);
    if (!c) {
        r.requirement = total;
        CP_FAIL(VHD_NO_MEMORY, ALLOCATION, MAX_OWNED_BYTES);
    }
    for (size_t i = 0; i < (size_t)total; ++i)
        ((unsigned char *)c)[i] = 0;
    c->writer = w;
    c->serialized_host = (unsigned)serialized_host;
    c->options = *o;
    c->options.recovery_ranges = NULL;
    c->allocation_bytes = total;
    c->extent_bytes = w->bitmap_bytes + (uint64_t)w->info.block_size;
    arena = (unsigned char *)c;
    (void)cp_take(&arena, sizeof(*c));
    c->recovery = cp_take(&arena, o->recovery_count * sizeof(*c->recovery));
    c->inventory = cp_take(&arena, o->max_inventory * sizeof(*c->inventory));
    c->planning_bat = cp_take(&arena, (serialized_host ? 0 : w->info.bat_entries) * sizeof(uint32_t));
    c->moves = cp_take(&arena, o->max_moves * sizeof(cp_move));
    c->slots = cp_take(&arena, o->max_pins * sizeof(cp_slot));
    cp_mapping *mapping_pool = cp_take(&arena, (size_t)maps * sizeof(cp_mapping));
    unsigned char *bitmap_pool = cp_take(&arena, (size_t)bitmap_bytes);
    for (size_t i = 0; i < o->max_pins; ++i) {
        c->slots[i].maps = mapping_pool + i * o->max_pin_mappings;
        c->slots[i].bitmaps = bitmap_pool + i * o->max_pin_mappings * w->bitmap_bytes;
    }
    c->deferred = cp_take(&arena, o->max_deferred * sizeof(uint64_t));
    c->copy = cp_take(&arena, (size_t)c->extent_bytes);
    c->diagnostics.accounting =
        (vhd_compaction_accounting){total, total, n, n, scan, work, 0, o->max_inventory, 0, 0};
    cp_start(c, &r);
    if (!cp_scan(c, &r, 1))
        goto done;
    c->metadata[c->metadata_count++] = (cp_item){0, 512, 0, 1};
    c->metadata[c->metadata_count++] =
        (cp_item){w->info.footer.data_offset, w->info.footer.data_offset + 1024, 1, 1};
    vhd_bat_size bs;
    (void)vhd_calc_bat_size(w->info.bat_entries, &bs);
    c->metadata[c->metadata_count++] =
        (cp_item){w->info.table_offset, w->info.table_offset + bs.stored_bytes, 2, 1};
    for (size_t i = 0; i < 8; ++i) {
        const vhd_parent_locator *l = &c->header.locators[i];
        if (l->data_space_raw && !cp_equal(l->platform_code, (const unsigned char[4]){0}, 4))
            c->metadata[c->metadata_count++] =
                (cp_item){l->data_offset, l->data_offset + l->data_space_raw, i + 3, 1};
    }
    if (!cp_inventory(c, &r, w->bat, 1))
        goto done;
    /* Closure uses the validated active inventory, including the old trailer. */
    for (size_t i = 0; i < o->recovery_count; ++i) {
        uint64_t start = o->recovery_ranges[i].offset, end = start + o->recovery_ranges[i].length;
        for (size_t j = 0; j < c->inventory_count; ++j) {
            cp_item e = c->inventory[j];
            if (cp_overlap(start, end, e.start, e.end)) {
                if (start > e.start)
                    start = e.start;
                if (end < e.end)
                    end = e.end;
            }
        }
        c->recovery[i] = (vhd_compaction_range){start, end - start};
    }
    for (size_t i = 1; i < o->recovery_count; ++i) {
        vhd_compaction_range e = c->recovery[i];
        size_t j = i;
        while (j && c->recovery[j - 1].offset > e.offset) {
            c->recovery[j] = c->recovery[j - 1];
            --j;
        }
        c->recovery[j] = e;
    }
    for (size_t i = 0; i < o->recovery_count; ++i) {
        vhd_compaction_range e = c->recovery[i];
        if (c->recovery_count && e.offset <= c->recovery[c->recovery_count - 1].offset +
                                                 c->recovery[c->recovery_count - 1].length) {
            vhd_compaction_range *p = &c->recovery[c->recovery_count - 1];
            if (e.offset + e.length > p->offset + p->length)
                p->length = e.offset + e.length - p->offset;
        } else
            c->recovery[c->recovery_count++] = e;
    }
    r.check = CP(CHECK_NONE);
    r.phase = CP(ADMISSION);
    r.range_index = UINT64_MAX;
    w->compaction_owner = c;
    c->diagnostics.state = w->diagnostics.state;
    c->diagnostics.last_operation = r;
    *out = c;
    return r;
done:
    if (c) {
        if (r.check == CP(CHECK_BACKEND_CONTRACT) || r.check == CP(CHECK_BINDING))
            r = cp_finish(c, r, 0);
        o->allocator.deallocate(o->allocator.context, c);
    }
    return r;
#undef CP_FAIL
}
vhd_compaction_result vhd_compaction_open(vhd_sparse_writer *w, const vhd_compaction_options *o,
                                         vhd_compaction **out)
{
    return cp_open_context(w, o, out, 0);
}
vhd_compaction_result vhd_compaction_open_serialized_host(vhd_sparse_writer *w,
    const vhd_compaction_options *o, vhd_compaction **out)
{
    return cp_open_context(w, o, out, 1);
}
static int cp_plan(vhd_compaction *c, vhd_compaction_result *r)
{
    cp_move move;
    c->move_count = 0;
    if (c->serialized_host) {
        if (cp_choose_host(c, &move)) {
            if (!cp_cap(r, c->extent_bytes, c->options.max_copy_bytes, CP(FIELD_MAX_COPY_BYTES))) return 0;
            c->moves[c->move_count++] = move;
        }
        c->diagnostics.accounting.copy_reserved = c->move_count * c->extent_bytes;
        return 1;
    }
    for (size_t i = 0; i < c->writer->info.bat_entries; ++i)
        c->planning_bat[i] = c->writer->bat[i];
    for (;;) {
        if (!cp_inventory(c, r, c->planning_bat, 1))
            return 0;
        if (!cp_choose(c, c->planning_bat, &move, 1))
            break;
        if (c->move_count == c->options.max_moves) {
            r->condition = CP(BATCH_LIMIT);
            r->more_work = 1;
            break;
        }
        uint64_t bytes;
        if (!cp_mul(r, c->move_count + 1, c->extent_bytes, &bytes, CP(FIELD_MAX_COPY_BYTES)) ||
            !cp_cap(r, bytes, c->options.max_copy_bytes, CP(FIELD_MAX_COPY_BYTES)))
            return 0;
        c->moves[c->move_count++] = move;
        c->planning_bat[move.block] = move.new_entry;
    }
    if (c->move_count && !cp_cap(r, 1, c->options.max_deferred, CP(FIELD_MAX_DEFERRED)))
        return 0;
    c->diagnostics.accounting.copy_reserved = c->move_count * c->extent_bytes;
    return 1;
}
static int cp_free_destination(vhd_compaction *c, vhd_compaction_result *r, uint64_t dest)
{
    if (!c->serialized_host && !cp_inventory(c, r, c->writer->bat, 1))
        return 0;
    for (size_t i = 0; i < c->inventory_count; ++i)
        if (cp_overlap(dest, dest + c->extent_bytes, c->inventory[i].start, c->inventory[i].end)) {
            r->condition = CP(READER_PINNED);
            r->more_work = 1;
            return 0;
        }
    return 1;
}
static int cp_move_unit(vhd_compaction *c, vhd_compaction_result *r, cp_move m)
{
    unsigned char word[4];
    vhd_io_result x;
    size_t slot = SIZE_MAX;
    r->source = (uint64_t)m.old_entry * 512;
    r->destination = (uint64_t)m.new_entry * 512;
    r->extent_bytes = c->extent_bytes;
    r->old_bat = m.old_entry;
    r->new_bat = m.new_entry;
    r->bat_offset = c->writer->info.table_offset + (uint64_t)m.block * 4;
    r->physical_prefix = 0;
    r->publication_issued = 0;
    r->barriers = 0;
    if (!cp_control(c, r, r->effect_attempted))
        return 0;
    if (!cp_free_destination(c, r, r->destination)) {
        cp_leave(c, CP(CONTROL));
        return 0;
    }
    (void)cp_deferred(c);
    for (size_t i = 0; i < c->options.max_deferred; ++i)
        if (!c->deferred[i]) {
            slot = i;
            break;
        }
    if (slot == SIZE_MAX) {
        if (c->options.max_deferred == 0)
            cp_cap(r, 1, 0, CP(FIELD_MAX_DEFERRED));
        else {
            r->condition = CP(READER_PINNED);
            r->more_work = 1;
        }
        cp_leave(c, CP(CONTROL));
        return 0;
    }
    c->unit_active = 1;
    c->reserved_source = r->source;
    c->reserved_destination = r->destination;
    cp_leave(c, CP(CONTROL));
    r->phase = CP(SOURCE);
    r->check = CP(CHECK_SOURCE_READ);
    if (!cp_io(c, r, r->source, c->copy, NULL, (size_t)c->extent_bytes))
        return 0;
    cp_assess(r);
    r->relocation.attempted = 1;
    if (!cp_barrier(c, r, CP(BASELINE), 0))
        return 0;
    r->phase = CP(COPY);
    r->check = CP(CHECK_COPY);
    r->persistence = SW(PENDING_FLUSH);
    if (!cp_io(c, r, r->destination, NULL, c->copy, (size_t)c->extent_bytes))
        return 0;
    if (!cp_barrier(c, r, CP(COPY_FLUSH), 1))
        return 0;
    r->phase = CP(BAT);
    r->check = CP(CHECK_PUBLICATION);
    r->publication_issued = 1;
    r->logical_content = CP(INDETERMINATE);
    r->visible_structure = CP(INDETERMINATE);
    r->persisted_structure = CP(INDETERMINATE);
    r->persistence = SW(INDETERMINATE);
    for (size_t i = 0; i < 4; ++i)
        word[i] = (unsigned char)(m.new_entry >> (24 - i * 8));
    r->physical_prefix = 0;
    x = cp_callback(c, r, 1, r->bat_offset, NULL, word, 4, NULL);
    r->physical_prefix = x.transferred;
    if (x.status != VHD_OK)
        return 0;
    if (x.transferred != 4)
        return cp_error(r, x.transferred ? VHD_IO_ERROR : VHD_NO_PROGRESS,
                        CP(CHECK_PUBLICATION_SHORT), CP(FIELD_BAT_ENTRY));
    if (!cp_barrier(c, r, CP(BAT_FLUSH), 2))
        return 0;
    if (!cp_control(c, r, 1))
        return 0;
    if (!cp_valid(c, r)) {
        cp_leave(c, CP(CONTROL));
        return 0;
    }
    c->writer->bat[m.block] = m.new_entry;
    c->writer->diagnostics.state = SW(READY);
    if (cp_pinned(c, r->source))
        c->deferred[slot] = r->source;
    c->unit_active = 0;
    c->reserved_source = 0;
    c->reserved_destination = 0;
    ++r->completed_units;
    r->committed_extent_bytes += c->extent_bytes;
    r->phase = CP(ADOPT);
    cp_assess(r);
    cp_leave(c, CP(CONTROL));
    return 1;
}
static int cp_tail(vhd_compaction *c, vhd_compaction_result *r)
{
    uint64_t high = 0, length = c->writer->info.footer.backing_length, new_length, footer;
    if (!cp_control(c, r, r->effect_attempted))
        return 0;
    if (cp_recovery(c, length - 512, 512)) {
        /* Final classification proves whether recovery actually obstructed
         * work; protecting an already-minimal trailer is harmless. */
        r->more_work = 0;
        cp_leave(c, CP(CONTROL));
        return 1;
    }
    if (c->serialized_host && !r->completed_units) {
        --c->inventory_count; /* The admitted old trailer is last. */
    } else if (!cp_inventory(c, r, c->writer->bat, 0)) {
        cp_leave(c, CP(CONTROL));
        return 0;
    }
    for (size_t i = 0; i < c->inventory_count; ++i)
        if (high < c->inventory[i].end)
            high = c->inventory[i].end;
    if (vhd_round_up_u64(high, 512, &footer) != VHD_OK ||
        !cp_sum(r, footer, 512, &new_length, CP(FIELD_EXTENTS))) {
        cp_leave(c, CP(CONTROL));
        return 0;
    }
    if (new_length >= length) {
        cp_leave(c, CP(CONTROL));
        return 1;
    }
    c->unit_active = 1;
    c->tail_active = 1;
    c->reserved_tail = footer;
    r->tail.applicable = 1;
    r->requested_length = new_length;
    cp_leave(c, CP(CONTROL));
    cp_assess(r);
    r->tail.attempted = 1;
    r->barriers = 0;
    if (!cp_barrier(c, r, CP(BASELINE), 0))
        return 0;
    r->phase = CP(FOOTER);
    r->check = CP(CHECK_FOOTER);
    r->persistence = SW(PENDING_FLUSH);
    if (!cp_io(c, r, footer, NULL, c->writer->footer, 512))
        return 0;
    if (!cp_barrier(c, r, CP(FOOTER_FLUSH), 1))
        return 0;
    r->phase = CP(TRUNCATE);
    r->check = CP(CHECK_TRUNCATE);
    r->shrink_attempted = 1;
    r->visible_structure = CP(INDETERMINATE);
    r->persisted_structure = CP(INDETERMINATE);
    r->persistence = SW(INDETERMINATE);
    r->establishment_valid = 0;
    if (cp_callback(c, r, 4, new_length, NULL, NULL, 0, NULL).status != VHD_OK)
        return 0;
    r->phase = CP(LENGTH);
    r->check = CP(CHECK_LENGTH);
    if (cp_callback(c, r, 3, 0, NULL, NULL, 0, &r->observed_length).status != VHD_OK)
        return 0;
    r->observation_valid = 1;
    if (r->observed_length != new_length)
        return cp_error(r, VHD_INVALID_BACKEND, CP(CHECK_BACKEND_CONTRACT), CP(FIELD_STORAGE));
    r->visible_structure = CP(VALID_UNDER_CONTRACT);
    if (!cp_barrier(c, r, CP(LENGTH_FLUSH), 2))
        return 0;
    if (!cp_control(c, r, 1))
        return 0;
    if (!cp_valid(c, r)) {
        cp_leave(c, CP(CONTROL));
        return 0;
    }
    c->writer->info.footer.backing_length = new_length;
    c->writer->diagnostics.state = SW(READY);
    c->writer->diagnostics.accounting.established_length = new_length;
    c->unit_active = 0;
    c->tail_active = 0;
    c->reserved_tail = 0;
    r->established_length = new_length;
    r->establishment_valid = 1;
    r->file_length_reduced_bytes = length - new_length;
    cp_assess(r);
    cp_leave(c, CP(CONTROL));
    return 1;
}
vhd_compaction_result vhd_compaction_run(vhd_compaction *c)
{
    vhd_compaction_result r = cp_result();
    int ok = 1;
    if (!c) {
        cp_error(&r, VHD_INVALID_ARGUMENT, CP(CHECK_ARGUMENT), CP(FIELD_BINDING));
        return r;
    }
    if (!cp_control(c, &r, 0))
        return r;
    cp_start(c, &r);
    if (!cp_valid(c, &r)) {
        cp_leave(c, CP(CONTROL));
        return cp_finish(c, r, 1);
    }
    if (c->busy || c->ordinary) {
        r.condition = CP(COORDINATION_BUSY);
        r.more_work = 1;
        cp_leave(c, CP(CONTROL));
        return r;
    }
    c->busy = 1;
    (void)cp_deferred(c);
    cp_leave(c, CP(CONTROL));
    if (!cp_cap(&r, c->writer->info.allocated_extents, c->options.max_active_extents,
                CP(FIELD_MAX_ACTIVE_EXTENTS)) ||
        (!c->serialized_host && !cp_scan(c, &r, 0)))
        goto done;
    if (!cp_control(c, &r, 0))
        goto done;
    ok = cp_plan(c, &r);
    cp_leave(c, CP(CONTROL));
    if (!ok)
        goto done;
    r.relocation.applicable = c->move_count != 0;
    /* Plan prefix condition is restored after each unit, not an I/O stop. */
    unsigned batch = r.more_work;
    r.condition = CP(NONE);
    r.more_work = 0;
    for (size_t i = 0; i < c->move_count; ++i)
        if (!cp_move_unit(c, &r, c->moves[i])) {
            ok = 0;
            break;
        }
    r.relocation.status = r.status;
    if (ok) {
        if (!batch)
            ok = cp_tail(c, &r);
        else {
            r.condition = CP(BATCH_LIMIT);
            r.more_work = 1;
        }
    }
    if (r.tail.attempted)
        r.tail.status = r.status;
    if (ok && c->serialized_host && r.completed_units) {
        cp_move next;
        if (cp_choose_host(c, &next)) {
            r.condition = CP(BATCH_LIMIT);
            r.more_work = 1;
        }
    }
    if (ok && r.status == VHD_OK && r.condition == CP(NONE)) {
        if (!cp_control(c, &r, 1))
            goto done;
        if (cp_pins(c) && cp_deferred(c)) {
            r.condition = CP(READER_PINNED);
            r.more_work = 1;
        } else if (cp_recovery_obstructs(c, &r))
            r.condition = CP(RECOVERY_PINNED);
        else
            r.condition = CP(COMPLETE);
        cp_leave(c, CP(CONTROL));
    }
done:
    if (cp_bookkeeping(c, &r)) {
        cp_latch(c, &r);
        c->busy = 0;
        if (c->writer->diagnostics.state != SW(FAILED)) {
            c->unit_active = 0;
            c->tail_active = 0;
            c->reserved_source = 0;
            c->reserved_destination = 0;
            c->reserved_tail = 0;
        }
        cp_leave(c, CP(CONTROL));
    }
    if (r.status == VHD_OK) {
        r.check = CP(CHECK_NONE);
        r.field = CP(FIELD_NONE);
    }
    return cp_finish(c, r, 1);
}
/* Tail-only counterfactual: omit recovery, retain metadata/live/pin/deferred
 * protection. Interior relocation opportunities do not obstruct this operation. */
static int cp_tail_recovery_obstructs(vhd_compaction *c, vhd_compaction_result *r)
{
    uint64_t high = 0, footer, length;
    if (!c->recovery_count || !cp_inventory_mode(c, r, c->writer->bat, 0, 0))
        return 0;
#if defined(_MSC_VER)
#pragma loop(no_vector)
#endif
    for (size_t i = 0; i < c->inventory_count; ++i)
        if (high < c->inventory[i].end)
            high = c->inventory[i].end;
    return vhd_round_up_u64(high, 512, &footer) == VHD_OK &&
           vhd_checked_add_u64(footer, 512, &length) == VHD_OK &&
           length < c->writer->info.footer.backing_length;
}
vhd_compaction_result vhd_compaction_trim_tail(vhd_compaction *c)
{
    vhd_compaction_result r = cp_result();
    int ok;
    if (!c) {
        cp_error(&r, VHD_INVALID_ARGUMENT, CP(CHECK_ARGUMENT), CP(FIELD_BINDING));
        return r;
    }
    if (!cp_control(c, &r, 0))
        return r;
    cp_start(c, &r);
    if (!cp_valid(c, &r)) {
        cp_leave(c, CP(CONTROL));
        return cp_finish(c, r, 1);
    }
    if (c->busy || c->ordinary) {
        r.condition = CP(COORDINATION_BUSY);
        r.more_work = 1;
        cp_leave(c, CP(CONTROL));
        return r;
    }
    c->busy = 1;
    (void)cp_deferred(c);
    cp_leave(c, CP(CONTROL));
    if (!cp_cap(&r, c->writer->info.allocated_extents, c->options.max_active_extents,
                CP(FIELD_MAX_ACTIVE_EXTENTS)) || !cp_scan(c, &r, 0))
        goto done;
    /* cp_tail rechecks the complete protected inventory under CONTROL and
     * reserves the footer/tail before its first effect. No placement plan. */
    ok = cp_tail(c, &r);
    if (r.tail.attempted)
        r.tail.status = r.status;
    if (ok && r.status == VHD_OK && r.condition == CP(NONE)) {
        if (!cp_control(c, &r, 1))
            goto done;
        if (cp_pins(c) && cp_deferred(c)) {
            r.condition = CP(READER_PINNED);
            r.more_work = 1;
        } else {
            int recovery = cp_tail_recovery_obstructs(c, &r);
            if (r.status == VHD_OK)
                r.condition = recovery ? CP(RECOVERY_PINNED) : CP(COMPLETE);
        }
        cp_leave(c, CP(CONTROL));
    }
done:
    if (cp_bookkeeping(c, &r)) {
        cp_latch(c, &r);
        c->busy = 0;
        if (c->writer->diagnostics.state != SW(FAILED)) {
            c->unit_active = 0;
            c->tail_active = 0;
            c->reserved_source = 0;
            c->reserved_destination = 0;
            c->reserved_tail = 0;
        }
        cp_leave(c, CP(CONTROL));
    }
    if (r.status == VHD_OK) {
        r.check = CP(CHECK_NONE);
        r.field = CP(FIELD_NONE);
    }
    return cp_finish(c, r, 1);
}
static cp_slot *cp_token(vhd_compaction *c, const vhd_compaction_pin *p, vhd_compaction_result *r)
{
    if (p->private_owner != c || p->private_slot >= c->options.max_pins)
        goto bad;
    cp_slot *s = &c->slots[p->private_slot];
    if (s->active && !s->pending && s->generation == p->private_generation)
        return s;
bad:
    cp_error(r, VHD_INVALID_ARGUMENT, CP(CHECK_ARGUMENT), CP(FIELD_PIN));
    return NULL;
}
vhd_compaction_result vhd_compaction_pin_acquire(vhd_compaction *c, uint64_t off, size_t n,
                                                 vhd_compaction_pin *out)
{
    vhd_compaction_result r = cp_result();
    size_t slot = SIZE_MAX, count;
    cp_slot *s;
    r.phase = CP(PIN_ACQUIRE);
    if (!c) {
        cp_error(&r, VHD_INVALID_ARGUMENT, CP(CHECK_ARGUMENT), CP(FIELD_BINDING));
        return r;
    }
    if (!cp_control(c, &r, 0))
        return r;
    cp_start(c, &r);
    if (!cp_valid(c, &r))
        goto unlock;
    if (!out || out->private_owner || out->private_generation || out->private_slot) {
        cp_error(&r, VHD_INVALID_ARGUMENT, CP(CHECK_ARGUMENT), CP(FIELD_OUTPUT));
        goto unlock;
    }
    if ((uint64_t)n > UINT64_MAX - off) {
        r.requirement_overflow = 1;
        cp_error(&r, VHD_OUT_OF_RANGE, CP(CHECK_RESOURCE_LIMIT), CP(FIELD_MAX_PIN_READ_BYTES));
        goto unlock;
    }
    if (!cp_cap(&r, n, c->options.max_pin_read_bytes, CP(FIELD_MAX_PIN_READ_BYTES)))
        goto unlock;
    if (c->ordinary) {
        r.condition = CP(COORDINATION_BUSY);
        r.more_work = 1;
        goto unlock;
    }
    if (off >= c->writer->info.footer.virtual_size)
        n = 0;
    else if (n > c->writer->info.footer.virtual_size - off)
        n = (size_t)(c->writer->info.footer.virtual_size - off);
    if (!n)
        goto unlock;
    count = (size_t)((off % c->writer->info.block_size + n - 1) / c->writer->info.block_size + 1);
    if (!cp_cap(&r, count, c->options.max_pin_mappings, CP(FIELD_MAX_PIN_MAPPINGS)))
        goto unlock;
    for (size_t i = 0; i < c->options.max_pins; ++i)
        if (!c->slots[i].active) {
            slot = i;
            break;
        }
    if (slot == SIZE_MAX) {
        cp_cap(&r, c->options.max_pins + 1, c->options.max_pins, CP(FIELD_MAX_PINS));
        goto unlock;
    }
    s = &c->slots[slot];
    if (s->generation == UINT64_MAX) {
        r.requirement_overflow = 1;
        cp_error(&r, VHD_OUT_OF_RANGE, CP(CHECK_RESOURCE_LIMIT), CP(FIELD_GENERATION));
        goto unlock;
    }
    for (size_t i = 0; i < count; ++i) {
        uint32_t b = (uint32_t)(off / c->writer->info.block_size + i), e = c->writer->bat[b];
        if (e != UINT32_MAX && c->tail_active &&
            (uint64_t)e * 512 + c->extent_bytes > c->reserved_tail) {
            r.condition = CP(READER_PINNED);
            r.more_work = 1;
            goto unlock;
        }
        s->maps[i] = (cp_mapping){b, e};
    }
    ++s->generation;
    s->offset = off;
    s->length = n;
    s->count = count;
    s->active = 1;
    s->pending = 1;
    cp_leave(c, CP(CONTROL));
    r.check = CP(CHECK_SOURCE_READ);
    for (size_t i = 0; i < count; ++i) {
        unsigned char *p = s->bitmaps + i * c->writer->bitmap_bytes;
        if (s->maps[i].entry == UINT32_MAX) {
            for (size_t j = 0; j < c->writer->bitmap_bytes; ++j)
                p[j] = 0;
        } else if (!cp_io(c, &r, (uint64_t)s->maps[i].entry * 512, p, NULL,
                          c->writer->bitmap_bytes))
            break;
    }
    if (!cp_bookkeeping(c, &r))
        return r;
    if (r.status == VHD_OK && !r.condition && cp_valid(c, &r)) {
        s->pending = 0;
        *out = (vhd_compaction_pin){c, s->generation, slot};
        r.check = CP(CHECK_NONE);
    } else {
        s->active = 0;
        s->pending = 0;
        s->count = 0;
    }
unlock:
    cp_latch(c, &r);
    cp_snapshot(c, &r);
    cp_leave(c, CP(CONTROL));
    return r;
}
vhd_compaction_result vhd_compaction_pin_read(vhd_compaction_pin *p, uint64_t off, void *buf,
                                              size_t n)
{
    vhd_compaction_result r = cp_result();
    vhd_compaction *c;
    cp_slot *s;
    r.phase = CP(PIN_READ);
    if (!p || !p->private_owner) {
        cp_error(&r, VHD_INVALID_ARGUMENT, CP(CHECK_ARGUMENT), CP(FIELD_PIN));
        return r;
    }
    c = p->private_owner;
    if (!cp_control(c, &r, 0))
        return r;
    cp_start(c, &r);
    if (!cp_valid(c, &r))
        goto unlock;
    s = cp_token(c, p, &r);
    if (!s)
        goto unlock;
    if (!buf && n) {
        cp_error(&r, VHD_INVALID_ARGUMENT, CP(CHECK_ARGUMENT), CP(FIELD_BUFFER));
        goto unlock;
    }
    if ((uint64_t)n > UINT64_MAX - off || off < s->offset || off > s->offset + s->length) {
        cp_error(&r, VHD_OUT_OF_RANGE, CP(CHECK_ARGUMENT), CP(FIELD_PIN));
        goto unlock;
    }
    if (!cp_cap(&r, n, c->options.max_pin_read_bytes, CP(FIELD_MAX_PIN_READ_BYTES)))
        goto unlock;
    if (n > s->offset + s->length - off)
        n = (size_t)(s->offset + s->length - off);
    if (s->reading) {
        r.condition = CP(READER_PINNED);
        r.more_work = 1;
        goto unlock;
    }
    s->reading = 1;
    cp_leave(c, CP(CONTROL));
    r.check = CP(CHECK_SOURCE_READ);
    while (r.logical_transferred < n) {
        uint32_t block = (uint32_t)(off / c->writer->info.block_size);
        size_t i = (size_t)(block - s->maps[0].block);
        size_t pos = (size_t)(off % c->writer->info.block_size),
               remain = c->writer->info.block_size - pos;
        if (remain > n - r.logical_transferred)
            remain = n - r.logical_transferred;
        int has;
        size_t run = vhd_sparse_presence_run(
            s->maps[i].entry, s->bitmaps + i * c->writer->bitmap_bytes, pos, remain, &has);
        unsigned char *dest = (unsigned char *)buf + r.logical_transferred;
        vhd_io_result x = {VHD_OK, run};
        if (has) {
            if (run > c->writer->admitted.max_transfer)
                run = c->writer->admitted.max_transfer;
            x = cp_callback(c, &r, 0,
                            (uint64_t)s->maps[i].entry * 512 + c->writer->bitmap_bytes + pos, dest,
                            NULL, run, NULL);
        } else if (c->writer->member_count)
            x = cp_callback(c, &r, 5, off, dest, NULL, run, NULL);
        else
            for (size_t j = 0; j < run; ++j)
                dest[j] = 0;
        if (!has && !c->writer->member_count)
            r.logical_transferred += x.transferred;
        if (x.status != VHD_OK || r.condition)
            break;
        off += x.transferred;
    }
    if (!cp_bookkeeping(c, &r))
        return r;
    s->reading = 0;
    if (r.status == VHD_OK)
        r.check = CP(CHECK_NONE);
unlock:
    cp_latch(c, &r);
    cp_snapshot(c, &r);
    cp_leave(c, CP(CONTROL));
    return r;
}
vhd_compaction_result vhd_compaction_pin_release(vhd_compaction_pin *p)
{
    vhd_compaction_result r = cp_result();
    vhd_compaction *c;
    cp_slot *s;
    if (!p) {
        cp_error(&r, VHD_INVALID_ARGUMENT, CP(CHECK_ARGUMENT), CP(FIELD_PIN));
        return r;
    }
    if (!p->private_owner) {
        if (p->private_generation || p->private_slot)
            cp_error(&r, VHD_INVALID_ARGUMENT, CP(CHECK_ARGUMENT), CP(FIELD_PIN));
        return r;
    }
    c = p->private_owner;
    if (!cp_control(c, &r, 0))
        return r;
    cp_start(c, &r);
    s = cp_token(c, p, &r);
    if (s) {
        if (s->reading) {
            r.condition = CP(READER_PINNED);
            r.more_work = 1;
        } else {
            s->active = 0;
            s->count = 0;
            *p = (vhd_compaction_pin){0};
            (void)cp_deferred(c);
        }
    }
    cp_snapshot(c, &r);
    cp_leave(c, CP(CONTROL));
    return r;
}
/* Owner gate around existing serialized operations. No pins or compaction can
 * enter while ordinary is set. Recovery conservatively excludes WRITE/ZERO. */
static vhd_compaction_result cp_mutate(vhd_compaction *c, uint64_t off, const void *buf, size_t n,
                                       unsigned op)
{
    vhd_compaction_result r = cp_result();
    vhd_io_result x = {VHD_OK, 0};
    r.phase = CP(MUTATION);
    if (!c) {
        cp_error(&r, VHD_INVALID_ARGUMENT, CP(CHECK_ARGUMENT), CP(FIELD_BINDING));
        return r;
    }
    if (!cp_control(c, &r, 0))
        return r;
    cp_start(c, &r);
    if (!cp_valid(c, &r))
        goto unlock;
    if (c->busy || c->ordinary) {
        r.condition = CP(COORDINATION_BUSY);
        r.more_work = 1;
        goto unlock;
    }
    if (cp_pins(c)) {
        r.condition = CP(READER_PINNED);
        r.more_work = 1;
        goto unlock;
    }
    if (op != 2 && c->recovery_count) {
        r.condition = CP(RECOVERY_PINNED);
        goto unlock;
    }
    c->ordinary = 1;
    cp_leave(c, CP(CONTROL));
    if (!cp_enter(c, CP(CALLBACK), 0)) {
        r.condition = CP(COORDINATION_BUSY);
        r.more_work = 1;
    } else if (!cp_control(c, &r, 1)) {
        if (cp_bookkeeping(c, &r)) {
            c->ordinary = 0;
            cp_leave(c, CP(CONTROL));
        }
        cp_leave(c, CP(CALLBACK));
        return r;
    } else {
        if (op == 0)
            x = vhd_sparse_writer_write_at(c->writer, off, buf, n);
        else if (op == 1) {
            vhd_sparse_writer_zero_result z = vhd_sparse_writer_zero_at(c->writer, off, n);
            x = (vhd_io_result){z.status, z.logical_transferred};
        } else
            x.status = vhd_sparse_writer_flush(c->writer);
        r.status = x.status;
        r.logical_transferred = x.transferred;
        cp_nested(&r, &c->writer->diagnostics.last_operation);
        cp_leave(c, CP(CONTROL));
        cp_leave(c, CP(CALLBACK));
    }
    if (!cp_bookkeeping(c, &r))
        return r;
    c->ordinary = 0;
    if (c->writer->diagnostics.state == SW(FAILED) && !c->diagnostics.terminal_present) {
        r.effect_attempted = r.nested_writer.request_effect_attempted;
        r.check = r.nested_writer.check == SW(CHECK_BINDING)            ? CP(CHECK_BINDING)
                  : r.nested_writer.check == SW(CHECK_BACKEND_CONTRACT) ? CP(CHECK_BACKEND_CONTRACT)
                                                                        : CP(CHECK_COPY);
        c->diagnostics.terminal_present = 1;
        c->diagnostics.terminal_cause = r;
    }
unlock:
    cp_snapshot(c, &r);
    cp_leave(c, CP(CONTROL));
    return r;
}
vhd_compaction_result vhd_compaction_write_at(vhd_compaction *c, uint64_t off, const void *buf,
                                              size_t n)
{
    return cp_mutate(c, off, buf, n, 0);
}
vhd_compaction_result vhd_compaction_zero_at(vhd_compaction *c, uint64_t off, size_t n)
{
    return cp_mutate(c, off, NULL, n, 1);
}
vhd_compaction_result vhd_compaction_flush(vhd_compaction *c)
{
    return cp_mutate(c, 0, NULL, 0, 2);
}
vhd_compaction_result vhd_compaction_get_diagnostics(vhd_compaction *c,
                                                     vhd_compaction_diagnostics *out)
{
    vhd_compaction_result r = cp_result();
    if (!c || !out) {
        cp_error(&r, VHD_INVALID_ARGUMENT, CP(CHECK_ARGUMENT),
                 !c ? CP(FIELD_BINDING) : CP(FIELD_OUTPUT));
        return r;
    }
    if (!cp_control(c, &r, 0))
        return r;
    *out = c->diagnostics;
    out->state = c->writer->diagnostics.state;
    cp_leave(c, CP(CONTROL));
    return r;
}
vhd_compaction_result vhd_compaction_close(vhd_compaction **owner)
{
    vhd_compaction_result r = cp_result();
    vhd_compaction *c;
    if (!owner) {
        cp_error(&r, VHD_INVALID_ARGUMENT, CP(CHECK_ARGUMENT), CP(FIELD_OUTPUT));
        return r;
    }
    c = *owner;
    if (!c)
        return r;
    if (!cp_control(c, &r, 0))
        return r;
    cp_start(c, &r);
    if (c->busy || c->ordinary || cp_pins(c)) {
        r.condition = CP(READER_PINNED);
        r.more_work = 1;
        cp_leave(c, CP(CONTROL));
        return r;
    }
    c->writer->compaction_owner = NULL;
    cp_leave(c, CP(CONTROL));
    c->options.allocator.deallocate(c->options.allocator.context, c);
    *owner = NULL;
    return r;
}
#undef CP
