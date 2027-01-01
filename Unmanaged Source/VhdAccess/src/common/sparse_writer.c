#include "vhd/sparse_writer.h"
#include "parent_view.h"
#include "chain_read_detail.h"
#include "sparse_overlay.h"
#include "sparse_writer_block_zero.h"
#define SW(x) VHD_SPARSE_WRITER_##x
_Static_assert(sizeof(size_t) <= sizeof(uint64_t), "size_t must fit uint64_t");

typedef union allocation_header {
    size_t bytes;
    uint64_t alignment;
    void *pointer_alignment;
} allocation_header;
typedef struct account {
    vhd_allocator owner;
    uint64_t live, peak, base, writer_limit, total_limit;
    vhd_sparse_writer_record *record;
} account;
typedef struct member {
    const vhd_storage *storage;
    vhd_storage descriptor;
    const void *identity;
} member;
typedef struct plan_unit {
    uint32_t block, entry;
    size_t within, length;
    uint64_t append;
    int replacement;
    vhd_sparse_writer_unit_mode zero_mode;
} plan_unit;
struct vhd_sparse_writer {
    void *compaction_owner; /* Opt-in P8 borrower; ordinary sessions remain serialized. */
    account memory;
    vhd_allocator allocator;
    const vhd_storage *storage;
    vhd_storage admitted;
    const vhd_sparse_writer_binding *binding;
    vhd_sparse_writer_binding bound;
    vhd_chain_binding ancestry;
    member *members;
    size_t member_count;
    vhd_chain_reader *chain;
    vhd_sparse_writer_options options;
    vhd_dynamic_info info;
    uint32_t *bat;
    unsigned char *bitmap, *data;
    unsigned char footer[512], scratch[512];
    size_t bitmap_bytes, plan_capacity;
    plan_unit *plan;
    vhd_sparse_writer_diagnostics diagnostics;
};

static void reject(vhd_sparse_writer_record *r, vhd_status s,
                   vhd_sparse_writer_check c, vhd_sparse_writer_field f)
{ r->status = s; r->check = c; r->field = f; }
static void violation(vhd_sparse_writer_record *r, vhd_sparse_writer_reason why)
{
    reject(r, VHD_INVALID_BACKEND, SW(CHECK_BACKEND_CONTRACT), SW(FIELD_NONE));
    r->reason = why; r->contract = SW(UNTRUSTED); r->persistence = SW(INDETERMINATE);
}
static int limit(vhd_sparse_writer_record *r, uint64_t need, uint64_t cap,
                 vhd_sparse_writer_field f)
{
    if (need <= cap) return 1;
    reject(r, VHD_OUT_OF_RANGE, SW(CHECK_RESOURCE_LIMIT), f);
    r->requirement = need; r->limit = cap; return 0;
}
static int add(vhd_sparse_writer_record *r, uint64_t a, uint64_t b,
               uint64_t *out, vhd_sparse_writer_field f)
{
    if (vhd_checked_add_u64(a, b, out) == VHD_OK) return 1;
    reject(r, VHD_OUT_OF_RANGE, SW(CHECK_RESOURCE_LIMIT), f);
    r->requirement_overflow = 1; r->reason = SW(REASON_OVERFLOW); return 0;
}
static int multiply(vhd_sparse_writer_record *r, uint64_t a, uint64_t b,
                    uint64_t *out, vhd_sparse_writer_field f)
{
    if (vhd_checked_mul_u64(a, b, out) == VHD_OK) return 1;
    reject(r, VHD_OUT_OF_RANGE, SW(CHECK_RESOURCE_LIMIT), f);
    r->requirement_overflow = 1; r->reason = SW(REASON_OVERFLOW); return 0;
}
static void *allocate(void *context, size_t bytes)
{
    account *a = context;
    vhd_sparse_writer_record *r = a->record;
    uint64_t total, live, aggregate;
    allocation_header *h;
    if (!add(r, bytes, sizeof(*h), &total, SW(FIELD_MAX_WRITER_BYTES)) ||
        !limit(r, total, SIZE_MAX, SW(FIELD_MAX_WRITER_BYTES)) ||
        !add(r, a->live, total, &live, SW(FIELD_MAX_WRITER_BYTES)) ||
        !limit(r, live, a->writer_limit, SW(FIELD_MAX_WRITER_BYTES)) ||
        !add(r, a->base, live, &aggregate, SW(FIELD_MAX_TOTAL_BYTES)) ||
        !limit(r, aggregate, a->total_limit, SW(FIELD_MAX_TOTAL_BYTES))) return NULL;
    h = a->owner.allocate(a->owner.context, (size_t)total);
    if (h == NULL) {
        reject(r, VHD_NO_MEMORY, SW(CHECK_ALLOCATION), SW(FIELD_NONE));
        r->requirement = total; return NULL;
    }
    h->bytes = (size_t)total; a->live = live;
    if (a->peak < live) a->peak = live;
    return h + 1;
}
static void deallocate(void *context, void *p)
{
    account *a = context;
    if (p != NULL) {
        allocation_header *h = (allocation_header *)p - 1;
        a->live -= h->bytes; a->owner.deallocate(a->owner.context, h);
    }
}
static void snapshot(vhd_sparse_writer *w, vhd_sparse_writer_record *r)
{
    vhd_sparse_writer_accounting *a = &w->diagnostics.accounting;
    a->owned_retained = w->memory.live; a->owned_peak = w->memory.peak;
    a->base_bytes = w->memory.base;
    a->aggregate_retained = a->owned_retained + a->base_bytes;
    a->aggregate_peak = a->owned_peak + a->base_bytes;
    a->established_length = w->info.footer.backing_length;
    a->live_mappings = w->info.allocated_extents;
    if (r != NULL) r->accounting = *a;
}
static void begin(vhd_sparse_writer *w, vhd_sparse_writer_record *r,
                  vhd_sparse_writer_operation op)
{
    *r = (vhd_sparse_writer_record){ 0 };
    r->operation = op; r->member_index = SIZE_MAX;
    r->block_index = SIZE_MAX; r->sector_index = SIZE_MAX;
    r->ancestor_result.member_index = SIZE_MAX; r->prior_barrier_block = SIZE_MAX;
    if (w != NULL) {
        r->state_before = w->diagnostics.state; r->state_after = r->state_before;
        r->selected_scope = w->options.accepted_flush_scope;
        r->advertised_scope = w->admitted.flush_scope;
        r->contract = SW(TRUSTED); r->trailer = SW(PRIOR_ESTABLISHED);
        snapshot(w, r);
    }
}
static vhd_status finish(vhd_sparse_writer *w, vhd_sparse_writer_record *r)
{
    int terminal = r->check == SW(CHECK_BACKEND_CONTRACT) || r->check == SW(CHECK_BINDING) ||
        (r->status != VHD_OK && r->request_effect_attempted);
    if (r->operation == SW(ZERO) && r->publication_issued && r->old_bat != UINT32_MAX)
        r->retirement = r->mapping == SW(COMPLETED_NEW_MAPPING) ?
            SW(RETIREMENT_COMPLETED) : SW(RETIREMENT_UNCERTAIN);
    snapshot(w, r);
    if (terminal) {
        r->state_after = SW(FAILED);
        if (!w->diagnostics.terminal_present) {
            w->diagnostics.terminal_cause = *r; w->diagnostics.terminal_present = 1;
        }
    }
    w->diagnostics.state = r->state_after; w->diagnostics.last_operation = *r;
    return r->status;
}
static int descriptor_equal(const vhd_storage *a, const vhd_storage *b)
{
    return vhd_storage_validate(a) == VHD_OK &&
        a->struct_size == b->struct_size && a->abi_version == b->abi_version &&
        a->flags == b->flags && a->flush_scope == b->flush_scope &&
        a->max_transfer == b->max_transfer && a->context == b->context &&
        a->read_at == b->read_at && a->write_at == b->write_at &&
        a->flush == b->flush && a->get_length == b->get_length && a->set_length == b->set_length;
}
static int binding_equal(const vhd_chain_binding *a, const vhd_chain_binding *b)
{
    return a->state == VHD_BINDING_STABLE && a->state == b->state &&
        a->base == b->base && a->overlays == b->overlays && a->parent_links == b->parent_links &&
        a->identity_domain == b->identity_domain && a->base_identity == b->base_identity &&
        a->generation == b->generation;
}
static int live(vhd_sparse_writer *w, vhd_sparse_writer_record *r)
{
    const vhd_sparse_writer_binding *a = w->binding, *b = &w->bound;
    if (a->state != VHD_BINDING_STABLE || a->target != b->target ||
        a->target_identity != b->target_identity || a->identity_domain != b->identity_domain ||
        a->ancestors != b->ancestors || a->generation != b->generation) goto binding;
    if (w->member_count != 0) {
        if (!binding_equal(b->ancestors, &w->ancestry)) goto binding;
        for (size_t i = 0; i < w->member_count; ++i) {
            const vhd_storage *s = i == 0 ? w->ancestry.base->storage : w->ancestry.overlays[i - 1].storage;
            const void *id = i == 0 ? w->ancestry.base_identity : w->ancestry.overlays[i - 1].object_identity;
            r->member_index = i;
            if (s != w->members[i].storage || id != w->members[i].identity) goto binding;
            if (!descriptor_equal(s, &w->members[i].descriptor)) goto descriptor;
        }
    }
    r->member_index = w->member_count;
    if (!descriptor_equal(w->storage, &w->admitted)) goto descriptor;
    r->member_index = SIZE_MAX; return 1;
binding:
    reject(r, VHD_INVALID_BINDING, SW(CHECK_BINDING), SW(FIELD_BINDING)); return 0;
descriptor:
    violation(r, SW(REASON_DESCRIPTOR)); return 0;
}
static int gate(vhd_sparse_writer *w, vhd_sparse_writer_record *r)
{
    if (w->diagnostics.state != SW(FAILED)) return 0;
    reject(r, VHD_INVALID_ARGUMENT, SW(CHECK_SESSION_FAILED), SW(FIELD_NONE));
    (void)finish(w, r); return 1;
}
static void release(vhd_sparse_writer *w)
{
    account a;
    (void)vhd_chain_reader_close(&w->chain);
    deallocate(&w->memory, w->plan); deallocate(&w->memory, w->data);
    deallocate(&w->memory, w->bitmap); deallocate(&w->memory, w->bat);
    deallocate(&w->memory, w->members);
    a = w->memory; deallocate(&a, w);
}
static void effect(vhd_sparse_writer *w, vhd_sparse_writer_record *r)
{
    if (!r->request_effect_attempted) {
        /* Entire request reservation was checked before its first effect. */
        w->diagnostics.accounting.session_append += r->request_append;
        r->request_effect_attempted = 1;
    }
}
/* Checked per-callback acquisition retains physical failure ranges and valid
 * prefixes. Metadata bitmaps are never consumed until complete. */
static vhd_io_result io(vhd_sparse_writer *w, vhd_sparse_writer_record *r,
    uint64_t off, void *dst, const void *src, size_t n, vhd_sparse_writer_check check)
{
    vhd_io_result out = { VHD_OK, 0 };
    r->physical_prefix = 0;
    while (out.transferred < n) {
        size_t chunk = n - out.transferred;
        vhd_io_result step;
        if (!live(w, r)) break;
        if (chunk > w->admitted.max_transfer) chunk = w->admitted.max_transfer;
        r->member_index = w->member_count;
        r->callback_offset = off + out.transferred; r->callback_length = chunk;
        if (src != NULL) {
            effect(w, r); r->unit_write_issued = 1;
            step = vhd_storage_write_at(w->storage, r->callback_offset,
                                       (const unsigned char *)src + out.transferred, chunk);
        } else step = vhd_storage_read_at(w->storage, r->callback_offset,
                                         (unsigned char *)dst + out.transferred, chunk);
        r->underlying = step;
        if (step.status == VHD_INVALID_BACKEND) { violation(r, SW(REASON_CALLBACK_RESULT)); break; }
        out.transferred += step.transferred; r->physical_prefix = out.transferred;
        if (!live(w, r)) break;
        r->member_index = w->member_count;
        if (src == NULL && (step.status == VHD_END_OF_FILE ||
                           (step.status == VHD_OK && step.transferred == 0))) {
            violation(r, SW(REASON_PREMATURE_EOF)); break;
        }
        if (step.status != VHD_OK || step.transferred == 0) {
            reject(r, step.status == VHD_OK ? VHD_NO_PROGRESS : step.status, check, SW(FIELD_NONE));
            if (src != NULL) r->persistence = SW(INDETERMINATE);
            break;
        }
        if (src != NULL) { r->state_after = SW(DIRTY); r->persistence = SW(PENDING_FLUSH); }
    }
    out.status = r->status;
    if (out.status == VHD_OK) { r->callback_offset = 0; r->callback_length = 0; r->underlying = (vhd_io_result){0}; }
    return out;
}
static int bitmap(vhd_sparse_writer *w, vhd_sparse_writer_record *r,
                  uint32_t entry, vhd_sparse_writer_check check)
{
    if (entry == UINT32_MAX) {
        for (size_t i = 0; i < w->bitmap_bytes; ++i) w->bitmap[i] = 0;
        return 1;
    }
    return io(w, r, (uint64_t)entry * 512, w->bitmap, NULL, w->bitmap_bytes, check).status == VHD_OK;
}
static int present(const vhd_sparse_writer *w, size_t sector)
{ return (w->bitmap[sector / 8] & (0x80u >> (sector % 8))) != 0; }
static vhd_io_result parent_read(vhd_sparse_writer *w, vhd_sparse_writer_record *r,
                                uint64_t off, void *buf, size_t n, vhd_sparse_writer_check check)
{
    vhd_io_result out;
    r->member_index = w->chain == NULL ? 0 : SIZE_MAX;
    r->callback_offset = off; r->callback_length = n;
    vhd_chain_read_detail detail = { SIZE_MAX, 0, 0, { VHD_OK, 0 }, 0, 0 };
    out = w->chain != NULL ? vhd_chain_read_observed(w->chain, off, buf, n, &detail) :
                            vhd_parent_read(w->ancestry.base, off, buf, n);
    r->underlying = out; r->physical_prefix = out.transferred;
    if (!live(w, r)) { out.status = r->status; return out; }
    r->member_index = w->chain == NULL ? 0 : detail.member_index;
    r->ancestor_logical_range = w->chain == NULL || detail.logical_base;
    if (w->chain != NULL) {
        r->callback_offset = detail.offset; r->callback_length = detail.length;
        r->underlying = detail.result; r->ancestor_bitmap = (uint32_t)detail.bitmap;
    }
    if (out.status == VHD_INVALID_BACKEND) violation(r, SW(REASON_CALLBACK_RESULT));
    else if (out.status == VHD_END_OF_FILE || out.status == VHD_TRUNCATED_METADATA ||
             (out.status == VHD_OK && out.transferred != n)) violation(r, SW(REASON_SHORT_PARENT));
    else if (out.status == VHD_INVALID_BINDING) reject(r, out.status, SW(CHECK_BINDING), SW(FIELD_BINDING));
    else if (out.status != VHD_OK) reject(r, out.status, check, SW(FIELD_NONE));
    out.status = r->status; return out;
}
static int flush(vhd_sparse_writer *w, vhd_sparse_writer_record *r,
                 vhd_sparse_writer_phase phase, size_t index)
{
    vhd_status st;
    r->phase = phase; r->physical_prefix = 0;
    r->callback_offset = 0; r->callback_length = 0;
    if (!live(w, r)) return 0;
    r->member_index = w->member_count;
    effect(w, r); r->unit_flush_issued = 1;
    st = vhd_storage_flush(w->storage); r->underlying = (vhd_io_result){ st, 0 };
    if (st == VHD_INVALID_BACKEND) { violation(r, SW(REASON_CALLBACK_RESULT)); return 0; }
    if (!live(w, r)) return 0;
    r->member_index = w->member_count;
    if (st != VHD_OK) {
        reject(r, st, SW(CHECK_FLUSH), SW(FIELD_NONE)); r->persistence = SW(INDETERMINATE); return 0;
    }
    r->barriers |= (uint32_t)(1u << index);
    r->barrier_logical_prefix[index] = r->logical_transferred;
    r->state_after = SW(READY); r->persistence = SW(SELECTED_SCOPE_ESTABLISHED); return 1;
}

vhd_sparse_writer_record vhd_sparse_writer_open(const vhd_storage *s,
    const vhd_sparse_writer_binding *b, const vhd_sparse_writer_options *o,
    vhd_sparse_writer **output)
{
    vhd_sparse_writer_record r;
    vhd_sparse_writer *w = NULL;
    account a = { 0 };
    vhd_parent_info pi = { 0 };
    vhd_fixed_info parent = { 0 };
    size_t count = 0;
    uint64_t bytes, cap;
    vhd_sparse_writer_field missing = SW(FIELD_NONE);
    begin(NULL, &r, SW(OPEN)); r.phase = SW(ARGUMENT);
#define FAIL(st, ck, f) do { reject(&r, (st), SW(CHECK_##ck), SW(FIELD_##f)); goto done; } while (0)
    if (output == NULL || *output != NULL) missing = SW(FIELD_OUTPUT);
    else if (s == NULL) missing = SW(FIELD_STORAGE);
    else if (o == NULL) missing = SW(FIELD_OPTIONS);
    else if (b == NULL) missing = SW(FIELD_BINDING);
    else if (o->allocator.allocate == NULL || o->allocator.deallocate == NULL) missing = SW(FIELD_ALLOCATOR);
    if (missing != SW(FIELD_NONE)) { reject(&r, VHD_INVALID_ARGUMENT, SW(CHECK_ARGUMENT), missing); return r; }
    r.selected_scope = o->accepted_flush_scope;
#define POSITIVE(x, name) if (o->x == 0) missing = SW(FIELD_##name)
    if (o->disk_type != 3 && o->disk_type != 4) missing = SW(FIELD_DISK_TYPE);
    else POSITIVE(max_virtual_size, MAX_VIRTUAL_SIZE);
    else POSITIVE(max_block_size, MAX_BLOCK_SIZE);
    else POSITIVE(max_bat_entries, MAX_BAT_ENTRIES);
    else POSITIVE(max_writer_bytes, MAX_WRITER_BYTES);
    else POSITIVE(max_total_bytes, MAX_TOTAL_BYTES);
    else POSITIVE(max_request_bytes, MAX_REQUEST_BYTES);
    else POSITIVE(max_request_blocks, MAX_REQUEST_BLOCKS);
    else POSITIVE(max_physical_length, MAX_PHYSICAL_LENGTH);
    else if (o->disk_type == 4 && o->max_parent_links == 0) missing = SW(FIELD_MAX_PARENT_LINKS);
    else if (o->accepted_flush_scope != VHD_FLUSH_VOLATILE && o->accepted_flush_scope != VHD_FLUSH_HOST)
        missing = SW(FIELD_FLUSH_SCOPE);
#undef POSITIVE
    if (missing != SW(FIELD_NONE)) { reject(&r, VHD_INVALID_ARGUMENT, SW(CHECK_ARGUMENT), missing); return r; }
    if (o->initialize_write_blocks > 1 ||
        (o->initialize_write_blocks && (o->disk_type != 3 || o->accepted_flush_scope != VHD_FLUSH_HOST)))
        FAIL(VHD_INVALID_ARGUMENT, ARGUMENT, OPTIONS);
    if (o->mutation_authorized != 1) FAIL(VHD_INVALID_ARGUMENT, OWNER_AUTHORIZATION, MUTATION_AUTHORIZED);
    if (o->relationships_safe != 1) FAIL(VHD_INVALID_ARGUMENT, OWNER_AUTHORIZATION, RELATIONSHIPS_SAFE);
    if (b->state != VHD_BINDING_STABLE || b->target != s ||
        b->target_identity == NULL || b->identity_domain == NULL) FAIL(VHD_INVALID_BINDING, BINDING, BINDING);
    if (o->disk_type == 3) {
        if (b->ancestors != NULL) FAIL(VHD_INVALID_BINDING, BINDING, BINDING);
    } else {
        const vhd_chain_binding *c = b->ancestors;
        if (c == NULL) FAIL(VHD_INVALID_BINDING, BINDING, BINDING);
        if (c->parent_links == SIZE_MAX) {
            r.requirement_overflow = 1; FAIL(VHD_OUT_OF_RANGE, RESOURCE_LIMIT, MAX_PARENT_LINKS);
        }
        count = c->parent_links + 1;
        if (!multiply(&r, count, sizeof(member), &bytes, SW(FIELD_MAX_WRITER_BYTES)) ||
            !limit(&r, bytes, SIZE_MAX, SW(FIELD_MAX_WRITER_BYTES))) goto done;
        if (!limit(&r, count, o->max_parent_links, SW(FIELD_MAX_PARENT_LINKS))) goto done;
        if (c->state != VHD_BINDING_STABLE || c->base == NULL || c->base_identity == NULL ||
            c->identity_domain != b->identity_domain || (c->parent_links != 0 && c->overlays == NULL))
            FAIL(VHD_INVALID_BINDING, BINDING, BINDING);
        for (size_t i = 0; i < count; ++i) {
            const vhd_storage *ms = i == 0 ? c->base->storage : c->overlays[i - 1].storage;
            const void *id = i == 0 ? c->base_identity : c->overlays[i - 1].object_identity;
            r.member_index = i;
            if (ms == NULL || id == NULL || id == b->target_identity || ms == s)
                FAIL(VHD_INVALID_BINDING, BINDING, BINDING);
            for (size_t j = 0; j < i; ++j) {
                const vhd_storage *js = j == 0 ? c->base->storage : c->overlays[j - 1].storage;
                const void *ji = j == 0 ? c->base_identity : c->overlays[j - 1].object_identity;
                if (id == ji || ms == js) FAIL(VHD_INVALID_BINDING, BINDING, BINDING);
            }
        }
        r.status = vhd_parent_view_get_info(c->base, &pi);
        if (r.status != VHD_OK) FAIL(r.status, ANCESTOR_ADMISSION, BINDING);
        parent = pi.footer;
    }
    r.member_index = count; r.status = vhd_storage_validate(s);
    if (r.status != VHD_OK) FAIL(r.status, STORAGE, STORAGE);
    r.advertised_scope = s->flush_scope;
    if (!(s->flags & VHD_STORAGE_WRITABLE)) FAIL(VHD_READ_ONLY, STORAGE, STORAGE);
    if (o->storage_contract != SW(ORDERED_APPEND_V1)) FAIL(VHD_NOT_SUPPORTED, STORAGE_CONTRACT, STORAGE_CONTRACT);
    if (o->barrier_contract != SW(ORDERED_REPLACEMENT_BARRIERS_V1)) FAIL(VHD_NOT_SUPPORTED, STORAGE_CONTRACT, BARRIER_CONTRACT);
    if (s->max_transfer < 4) { r.requirement = 4; r.limit = s->max_transfer; FAIL(VHD_NOT_SUPPORTED, STORAGE_CONTRACT, MAX_TRANSFER); }
    if (s->flush == NULL || s->flush_scope != o->accepted_flush_scope) FAIL(VHD_NOT_SUPPORTED, FLUSH_SCOPE, FLUSH_SCOPE);
    a.owner = o->allocator; a.base = pi.committed_metadata_bytes;
    a.writer_limit = o->max_writer_bytes; a.total_limit = o->max_total_bytes; a.record = &r;
    if (!limit(&r, a.base, a.total_limit, SW(FIELD_MAX_TOTAL_BYTES))) goto done;
    r.phase = SW(ALLOCATION);
    w = allocate(&a, sizeof(*w));
    if (w == NULL) goto done;
    /* Avoid an unoptimized block-sized aggregate temporary on the kernel stack. */
    for (size_t i = 0; i < sizeof(*w); ++i) ((unsigned char *)w)[i] = 0;
    w->memory = a;
    w->allocator = (vhd_allocator){ &w->memory, allocate, deallocate };
    w->options = *o; w->storage = s; w->admitted = *s; w->binding = b; w->bound = *b;
    if (count != 0) {
        w->ancestry = *b->ancestors;
        if (!multiply(&r, count, sizeof(member), &bytes, SW(FIELD_MAX_WRITER_BYTES)) ||
            !limit(&r, bytes, SIZE_MAX, SW(FIELD_MAX_WRITER_BYTES))) goto done;
        w->members = allocate(&w->memory, (size_t)bytes);
        if (w->members == NULL) goto done;
        for (size_t i = 0; i < count; ++i) {
            const vhd_storage *ms = i == 0 ? w->ancestry.base->storage : w->ancestry.overlays[i - 1].storage;
            r.member_index = i; r.status = vhd_storage_validate(ms);
            if (r.status != VHD_OK) FAIL(r.status, ANCESTOR_ADMISSION, STORAGE);
            w->members[i] = (member){ ms, *ms, i == 0 ? w->ancestry.base_identity : w->ancestry.overlays[i - 1].object_identity };
        }
        w->member_count = count;
        if (count > 1) {
            vhd_chain_options co = o->ancestors;
            vhd_chain_info ci;
            co.allocator = w->allocator; r.phase = SW(ANCESTOR_ADMISSION);
            r.ancestor_result = vhd_chain_reader_open(w->ancestry.base, w->ancestry.overlays,
                count - 1, b->ancestors, &co, &w->chain);
            if (r.status != VHD_OK) goto done; /* Accounting failure, distinct from CH caps. */
            if (r.ancestor_result.status != VHD_OK) {
                r.member_index = r.ancestor_result.member_index;
                FAIL(r.ancestor_result.status, ANCESTOR_ADMISSION, NONE);
            }
            r.status = vhd_chain_reader_get_info(w->chain, &ci);
            if (r.status != VHD_OK) FAIL(r.status, BINDING, BINDING);
            parent = ci.leaf;
        }
    }
    r.phase = SW(TARGET_ADMISSION); r.member_index = count;
    if (o->disk_type == 3) {
        vhd_dynamic_reader *dr = NULL;
        vhd_dynamic_options opts = { o->max_virtual_size, o->max_block_size,
            o->max_bat_entries, o->max_allocated_extents, SIZE_MAX, w->allocator };
        vhd_dynamic_open_result result = vhd_dynamic_reader_open(s, &opts, &dr);
        r.dynamic_check = result.check;
        if (r.status != VHD_OK) goto done;
        if (result.status != VHD_OK) FAIL(result.status, TARGET_ADMISSION, NONE);
        (void)vhd_dynamic_reader_get_info(dr, &w->info);
        (void)vhd_dynamic_reader_close(&dr);
        if (!multiply(&r, w->info.bat_entries, sizeof(uint32_t), &bytes, SW(FIELD_MAX_WRITER_BYTES)) ||
            !limit(&r, bytes, SIZE_MAX, SW(FIELD_MAX_WRITER_BYTES))) goto done;
        w->bat = allocate(&w->memory, (size_t)bytes);
        if (w->bat == NULL) goto done;
        for (size_t i = 0; i < w->info.bat_entries;) {
            size_t n = w->info.bat_entries - i;
            if (n > 128) n = 128;
            if (io(w, &r, w->info.table_offset + i * UINT64_C(4), w->scratch, NULL, n * 4, SW(CHECK_TARGET_ADMISSION)).status != VHD_OK) goto done;
            for (size_t j = 0; j < n; ++j) {
                const unsigned char *p = w->scratch + j * 4;
                w->bat[i + j] = (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
            }
            i += n;
        }
        if (io(w, &r, 0, w->footer, NULL, 512, SW(CHECK_TARGET_ADMISSION)).status != VHD_OK) goto done;
    } else {
        vhd_sparse_prepared p = { 0 };
        vhd_differencing_options opts = { o->max_virtual_size, o->max_block_size,
            o->max_bat_entries, o->max_allocated_extents, o->max_locator_payload_bytes,
            SIZE_MAX, w->allocator };
        vhd_differencing_open_result result = vhd_sparse_prepare(s, &parent, &opts, 0, 0, &p);
        r.differencing_check = result.check;
        if (result.status == VHD_OK) {
            w->info = p.info; w->bat = p.bat; p.bat = NULL;
            for (size_t i = 0; i < 512; ++i) w->footer[i] = p.work->front[i];
        }
        vhd_sparse_dispose(&w->allocator, &p);
        if (r.status != VHD_OK) goto done;
        if (result.status != VHD_OK) FAIL(result.status, TARGET_ADMISSION, NONE);
    }
    if (!limit(&r, w->info.footer.backing_length, o->max_physical_length, SW(FIELD_MAX_PHYSICAL_LENGTH))) goto done;
    if (w->info.footer.saved_state != 0) {
        r.observed_saved_state = w->info.footer.saved_state; FAIL(VHD_NOT_SUPPORTED, SAVED_STATE, NONE);
    }
    w->diagnostics.accounting.original_length = w->info.footer.backing_length;
    w->bitmap_bytes = (size_t)(((uint64_t)w->info.block_size / 512 + 4095) / 4096 * 512);
    r.phase = SW(TARGET_SCAN);
    if (!multiply(&r, w->info.allocated_extents, w->bitmap_bytes + (uint64_t)w->info.block_size,
                  &bytes, SW(FIELD_MAX_TARGET_SCAN_BYTES)) ||
        !limit(&r, bytes, o->max_target_scan_bytes, SW(FIELD_MAX_TARGET_SCAN_BYTES))) goto done;
    w->diagnostics.accounting.scan_reserved = bytes;
    w->bitmap = allocate(&w->memory, w->bitmap_bytes);
    if (w->bitmap == NULL) goto done;
    /* Reuse the writer's already-required block buffer. Verify every clear
     * physical sector (including tail beyond virtual EOF), batching adjacent
     * clear sectors only. No new buffer or relaxed admission rule. */
    r.phase = SW(ALLOCATION);
    w->data = allocate(&w->memory, w->info.block_size);
    if (w->data == NULL) goto done;
    r.phase = SW(TARGET_SCAN);
    for (size_t i = 0; i < w->info.bat_entries; ++i) {
        uint32_t entry = w->bat[i];
        r.block_index = i;
        if (entry == UINT32_MAX) continue;
        vhd_io_result read = io(w, &r, (uint64_t)entry * 512, w->bitmap, NULL, w->bitmap_bytes, SW(CHECK_TARGET_SCAN));
        w->diagnostics.accounting.scan_read += read.transferred;
        if (read.status != VHD_OK) goto done;
        for (size_t j = 0; j < w->info.block_size / 512;) {
            if (present(w, j)) { ++j; continue; }
            size_t first = j;
            do { ++j; } while (j < w->info.block_size / 512 &&
                j - first < 128 && !present(w, j)); /* At most 64 KiB. */
            size_t length = (j - first) * 512;
            uint64_t off = (uint64_t)entry * 512 + w->bitmap_bytes + first * UINT64_C(512);
            r.sector_index = first;
            read = io(w, &r, off, w->data, NULL, length, SW(CHECK_TARGET_SCAN));
            w->diagnostics.accounting.scan_read += read.transferred;
            if (read.status != VHD_OK) goto done;
            unsigned char nonzero = 0;
            for (size_t k = 0; k < length; ++k) nonzero |= w->data[k];
            /* Find the same first corrupt sector only on a nonzero batch.
             * The successful path still examines every byte. */
            if (nonzero != 0) for (size_t k = 0; k < length; ++k) if (w->data[k] != 0) {
                r.sector_index = first + k / 512;
                r.callback_offset = off + (k / 512) * UINT64_C(512); r.callback_length = 512;
                r.physical_prefix = 512; /* Exact fully acquired corrupt sector. */
                FAIL(VHD_INVALID_METADATA, CLEAR_SECTOR_NONZERO, NONE);
            }
        }
    }
    r.phase = SW(ALLOCATION);
    /* 1+ceil((max_request_bytes-1)/B), avoiding addition before division. */
    bytes = o->max_request_bytes - 1;
    cap = bytes / w->info.block_size + (bytes % w->info.block_size != 0 ? 1u : 0u);
    if (!add(&r, cap, 1, &cap, SW(FIELD_MAX_REQUEST_BLOCKS))) goto done;
    if (cap > w->info.bat_entries) cap = w->info.bat_entries;
    if (cap > o->max_request_blocks) cap = o->max_request_blocks;
    w->plan_capacity = (size_t)cap;
    if (!multiply(&r, cap, sizeof(plan_unit), &bytes, SW(FIELD_MAX_WRITER_BYTES)) ||
        !limit(&r, bytes, SIZE_MAX, SW(FIELD_MAX_WRITER_BYTES))) goto done;
    w->plan = allocate(&w->memory, (size_t)bytes);
    if (w->plan == NULL || !live(w, &r)) goto done;
    w->diagnostics.state = SW(READY); begin(w, &r, SW(OPEN)); r.state_before = SW(STATE_NONE);
    w->diagnostics.last_operation = r; w->memory.record = NULL; *output = w;
    return r;
done:
    if (r.status == VHD_INVALID_BACKEND && r.check != SW(CHECK_BACKEND_CONTRACT))
        violation(&r, SW(REASON_CALLBACK_RESULT));
    if (w != NULL) { snapshot(w, &r); release(w); }
    return r;
#undef FAIL
}

vhd_status vhd_sparse_writer_get_info(vhd_sparse_writer *w, vhd_sparse_writer_info *out)
{
    vhd_sparse_writer_record r;
    if (w == NULL) return VHD_INVALID_ARGUMENT;
    begin(w, &r, SW(INFO)); if (gate(w, &r)) return r.status;
    if (out == NULL) return VHD_INVALID_ARGUMENT; /* Healthy invalid INFO preserves records. */
    if (live(w, &r)) *out = (vhd_sparse_writer_info){ w->info, w->member_count, w->diagnostics.accounting };
    return finish(w, &r);
}
static int request(vhd_sparse_writer *w, vhd_sparse_writer_record *r,
                   uint64_t off, const void *buf, size_t n, int writing)
{
    r->offset = off; r->length = n;
    if (!live(w, r)) return 0;
    if (buf == NULL && n != 0) reject(r, VHD_INVALID_ARGUMENT, SW(CHECK_ARGUMENT), SW(FIELD_BUFFER));
    else if ((uint64_t)n > UINT64_MAX - off) {
        reject(r, VHD_OUT_OF_RANGE, SW(CHECK_RANGE), SW(FIELD_NONE)); r->reason = SW(REASON_OVERFLOW);
    } else if (writing && (off > w->info.footer.virtual_size || n > w->info.footer.virtual_size - off)) {
        reject(r, VHD_OUT_OF_RANGE, SW(CHECK_RANGE), SW(FIELD_NONE)); r->reason = SW(REASON_EOF);
    } else (void)limit(r, n, w->options.max_request_bytes, SW(FIELD_MAX_REQUEST_BYTES));
    return r->status == VHD_OK;
}
vhd_io_result vhd_sparse_writer_read_at(vhd_sparse_writer *w, uint64_t off, void *buf, size_t n)
{
    vhd_sparse_writer_record r;
    if (w == NULL) return (vhd_io_result){ VHD_INVALID_ARGUMENT, 0 };
    begin(w, &r, SW(READ)); r.phase = SW(PUBLIC_READ);
    if (gate(w, &r)) return (vhd_io_result){ r.status, 0 };
    if (!request(w, &r, off, buf, n, 0)) goto done;
    if (off >= w->info.footer.virtual_size) n = 0;
    else if (n > w->info.footer.virtual_size - off) n = (size_t)(w->info.footer.virtual_size - off);
    while (r.logical_transferred < n) {
        uint32_t block = (uint32_t)(off / w->info.block_size);
        size_t pos = (size_t)(off % w->info.block_size), remain = w->info.block_size - pos;
        r.block_index = block;
        if (remain > n - r.logical_transferred) remain = n - r.logical_transferred;
        if (!bitmap(w, &r, w->bat[block], SW(CHECK_READ))) break;
        while (remain != 0) {
            int has;
            size_t run = vhd_sparse_presence_run(w->bat[block], w->bitmap, pos, remain, &has);
            unsigned char *p = (unsigned char *)buf + r.logical_transferred;
            vhd_io_result step = { VHD_OK, run };
            if (has) step = io(w, &r, (uint64_t)w->bat[block] * 512 + w->bitmap_bytes + pos, p, NULL, run, SW(CHECK_READ));
            else if (w->member_count != 0) step = parent_read(w, &r, off, p, run, SW(CHECK_READ));
            else for (size_t j = 0; j < run; ++j) p[j] = 0;
            r.logical_transferred += step.transferred;
            if (step.status != VHD_OK) goto done;
            off += run; pos += run; remain -= run;
        }
    }
done:
    return (vhd_io_result){ finish(w, &r), r.logical_transferred };
}
static int zero_bytes(const unsigned char *src, size_t n)
{
    for (size_t i = 0; i < n; ++i)
        if (src[i] != 0) return 0;
    return 1;
}
/* Shared standalone ZERO classification. Preserve the physical tail of a
 * short last block through the same staged replacement as any partial ZERO. */
static int standalone_zero(vhd_sparse_writer *w, vhd_sparse_writer_record *r, plan_unit *p)
{
    p->zero_mode = SW(UNIT_NO_OP);
    if (p->entry == UINT32_MAX) return 1;
    if (p->within == 0 && p->length == w->info.block_size) {
        p->zero_mode = SW(UNIT_REMOVE);
        return 1;
    }
    if (!bitmap(w, r, p->entry, SW(CHECK_PLAN_READ))) return 0;
    for (size_t j = p->within / 512; j <= (p->within + p->length - 1) / 512; ++j)
        if (present(w, j)) {
            p->zero_mode = SW(UNIT_REPLACE);
            break;
        }
    return 1;
}
static int plan(vhd_sparse_writer *w, vhd_sparse_writer_record *r, uint64_t off,
                const unsigned char *zero_input, size_t n, size_t *count)
{
    uint64_t blocks = (off % w->info.block_size + (uint64_t)n - 1) / w->info.block_size + 1;
    uint64_t append_bytes = 0, eof = w->info.footer.backing_length, mappings = w->info.allocated_extents;
    uint64_t charge = w->bitmap_bytes + (uint64_t)w->info.block_size + 512;
    uint64_t retired = 0, staged = 0, total;
    r->phase = SW(PLAN);
    if (!limit(r, blocks, w->plan_capacity, SW(FIELD_MAX_REQUEST_BLOCKS))) return 0;
    *count = (size_t)blocks;
    for (size_t i = 0; i < *count; ++i) {
        plan_unit *p = &w->plan[i];
        *p = (plan_unit){0};
        p->block = (uint32_t)(off / w->info.block_size); p->entry = w->bat[p->block];
        p->within = (size_t)(off % w->info.block_size); p->length = w->info.block_size - p->within;
        if (p->length > n) p->length = n;
        r->block_index = p->block;
        if (zero_input != NULL && zero_bytes(zero_input, p->length)) {
            if (!standalone_zero(w, r, p)) return 0;
            p->replacement = p->zero_mode == SW(UNIT_REPLACE);
            if (p->zero_mode == SW(UNIT_REMOVE)) { --mappings; ++retired; }
        } else {
            if (!bitmap(w, r, p->entry, SW(CHECK_PLAN_READ))) return 0;
            for (size_t j = p->within / 512; j <= (p->within + p->length - 1) / 512; ++j)
                if (!present(w, j)) p->replacement = 1;
        }
        if (p->replacement) {
            p->append = eof;
            if (eof / 512 >= UINT32_MAX) {
                reject(r, VHD_OUT_OF_RANGE, SW(CHECK_ADDRESSABILITY), SW(FIELD_BAT_ADDRESS));
                r->requirement = eof / 512; r->limit = UINT32_MAX - 1; return 0;
            }
            if (!add(r, eof, charge, &eof, SW(FIELD_MAX_PHYSICAL_LENGTH)) ||
                !add(r, append_bytes, charge, &append_bytes, SW(FIELD_MAX_REQUEST_APPEND_BYTES))) return 0;
            if (p->entry == UINT32_MAX) ++mappings;
            else ++retired;
            ++staged;
        }
        if (zero_input != NULL) {
            if (!limit(r, mappings, w->options.max_allocated_extents, SW(FIELD_MAX_ALLOCATED_EXTENTS))) return 0;
            zero_input += p->length;
        }
        off += p->length; n -= p->length;
    }
    r->request_append = append_bytes;
    if (!limit(r, mappings, w->options.max_allocated_extents, SW(FIELD_MAX_ALLOCATED_EXTENTS)) ||
        !limit(r, append_bytes, w->options.max_request_append_bytes, SW(FIELD_MAX_REQUEST_APPEND_BYTES)) ||
        !limit(r, eof, w->options.max_physical_length, SW(FIELD_MAX_PHYSICAL_LENGTH))) return 0;
    if (!add(r, w->diagnostics.accounting.session_append, append_bytes, &charge, SW(FIELD_MAX_SESSION_APPEND_BYTES))) return 0;
    return limit(r, charge, w->options.max_session_append_bytes, SW(FIELD_MAX_SESSION_APPEND_BYTES)) &&
        add(r, w->diagnostics.accounting.staged_units, staged, &total, SW(FIELD_STAGED_UNITS)) &&
        add(r, w->diagnostics.accounting.retired_units, retired, &total, SW(FIELD_RETIRED_UNITS));
}
static void unit(vhd_sparse_writer *w, vhd_sparse_writer_record *r, const plan_unit *p)
{
    int zero = r->operation == SW(ZERO) ||
        (r->operation == SW(WRITE) && p->zero_mode != SW(UNIT_NONE));
    if (r->barriers != 0) {
        r->prior_barriers = r->barriers; r->prior_barrier_block = r->block_index;
        for (size_t i = 0; i < 4; ++i) r->prior_barrier_logical_prefix[i] = r->barrier_logical_prefix[i];
    }
    if (zero) {
        r->zero_mode = p->zero_mode; r->retirement = SW(RETIREMENT_NONE);
        r->callback_offset = 0; r->callback_length = 0; r->underlying = (vhd_io_result){0};
        r->ancestor_logical_range = 0; r->ancestor_bitmap = 0;
    }
    r->block_index = p->block; r->sector_index = SIZE_MAX; r->member_index = w->member_count;
    r->unit_offset = (uint64_t)p->block * w->info.block_size + p->within; r->unit_length = p->length;
    r->old_bat = p->entry; r->new_bat = 0; r->bat_offset = w->info.table_offset + (uint64_t)p->block * 4;
    r->old_extent = p->entry == UINT32_MAX ? 0 : (uint64_t)p->entry * 512;
    r->replacement_extent = p->append; r->extent_bytes = w->bitmap_bytes + (uint64_t)w->info.block_size;
    r->old_eof = w->info.footer.backing_length; r->planned_eof = 0; r->verified_eof = 0; r->length_verified = 0;
    r->unit_write_issued = 0; r->unit_flush_issued = 0; r->publication_issued = 0;
    r->physical_prefix = 0; r->barriers = 0;
    for (size_t i = 0; i < 4; ++i) r->barrier_logical_prefix[i] = 0;
    r->mapping = p->replacement ? SW(OLD_MAPPING_RETAINED) : SW(ORDINARY_OVERWRITE);
    r->trailer = SW(PRIOR_ESTABLISHED); r->persistence = SW(NO_NEW_CLAIM);
    if (zero && p->zero_mode != SW(UNIT_REPLACE)) {
        r->replacement_extent = 0; r->extent_bytes = 0; r->old_eof = 0;
        r->mapping = p->zero_mode == SW(UNIT_REMOVE) ? SW(OLD_MAPPING_RETAINED) : SW(NO_NEW_CHANGE);
        r->new_bat = p->zero_mode == SW(UNIT_REMOVE) ? UINT32_MAX : 0;
        if (p->zero_mode == SW(UNIT_NO_OP)) {
            r->member_index = SIZE_MAX; r->old_bat = 0; r->bat_offset = 0; r->old_extent = 0;
            r->trailer = SW(TRAILER_NONE);
        }
    }
}
static int assemble(vhd_sparse_writer *w, vhd_sparse_writer_record *r, const plan_unit *p, const unsigned char *src)
{
    size_t end = p->within + p->length;
    r->phase = SW(ASSEMBLE);
    if (!bitmap(w, r, p->entry, SW(CHECK_SOURCE_READ))) return 0;
    for (size_t i = 0; i < w->info.block_size; ++i) w->data[i] = 0;
    for (size_t j = 0; j < w->info.block_size / 512; ++j) {
        size_t start = j * 512;
        int full = p->within <= start && end >= start + 512;
        int touched = p->within < start + 512 && end > start;
        r->sector_index = j;
        if (!full && present(w, j)) {
            if (io(w, r, (uint64_t)p->entry * 512 + w->bitmap_bytes + start,
                   w->data + start, NULL, 512, SW(CHECK_SOURCE_READ)).status != VHD_OK) return 0;
        } else if (!full && touched && w->member_count != 0) {
            if (parent_read(w, r, (uint64_t)p->block * w->info.block_size + start,
                            w->data + start, 512, SW(CHECK_SOURCE_READ)).status != VHD_OK) return 0;
        }
        if (touched && (src != NULL || w->member_count != 0)) w->bitmap[j / 8] |= (unsigned char)(0x80u >> (j % 8));
    }
    /* Existing bitmap padding is never copied as initialized metadata. */
    size_t sectors = w->info.block_size / 512, raw = (sectors + 7) / 8;
    if (sectors % 8 != 0) w->bitmap[raw - 1] &= (unsigned char)(0xffu << (8 - sectors % 8));
    for (size_t j = raw; j < w->bitmap_bytes; ++j) w->bitmap[j] = 0;
    for (size_t j = 0; j < p->length; ++j) w->data[p->within + j] = src == NULL ? 0 : src[j];
    if (r->operation == SW(WRITE) && w->options.initialize_write_blocks) {
        /* Already initialized in scratch. Make the visible sectors present
         * in the staged bitmap. Preserve presence and data past virtual EOF. */
        uint64_t block_start = (uint64_t)p->block * w->info.block_size;
        uint64_t visible = (w->info.footer.virtual_size - block_start) / 512;
        if (visible > sectors) visible = sectors;
        size_t complete_bytes = (size_t)visible / 8;
        for (size_t j = 0; j < complete_bytes; ++j) w->bitmap[j] = 0xff;
        if (visible % 8) w->bitmap[complete_bytes] |= (unsigned char)(0xffu << (8 - visible % 8));
    }
    return 1;
}
static int publish(vhd_sparse_writer *w, vhd_sparse_writer_record *r)
{
    unsigned char bat[4];
    vhd_status st;
    vhd_io_result publication;
    r->phase = SW(BAT_PUBLICATION);
    if (!live(w, r)) return 0;
    for (size_t i = 0; i < 4; ++i) bat[i] = (unsigned char)(r->new_bat >> (24 - 8 * i));
    r->publication_issued = 1; r->unit_write_issued = 1;
    r->mapping = SW(PUBLICATION_INDETERMINATE); r->callback_offset = r->bat_offset; r->callback_length = 4;
    r->member_index = w->member_count;
    publication = vhd_storage_write_at(w->storage, r->bat_offset, bat, 4);
    r->underlying = publication; r->physical_prefix = 0;
    if (publication.status == VHD_INVALID_BACKEND) { violation(r, SW(REASON_CALLBACK_RESULT)); return 0; }
    if (!live(w, r)) return 0;
    r->member_index = w->member_count; r->physical_prefix = publication.transferred;
    if (publication.status != VHD_OK || publication.transferred != 4) {
        st = publication.status != VHD_OK ? publication.status : publication.transferred == 0 ? VHD_NO_PROGRESS : VHD_IO_ERROR;
        reject(r, st, publication.status == VHD_OK ? SW(CHECK_PUBLICATION_SHORT) : SW(CHECK_PUBLICATION), SW(FIELD_NONE));
        r->persistence = SW(INDETERMINATE); return 0;
    }
    r->mapping = SW(LIVE_NEW_MAPPING); r->state_after = SW(DIRTY); r->persistence = SW(PENDING_FLUSH);
    if (!flush(w, r, SW(PUBLICATION_FLUSH), 2)) return 0;
    r->phase = SW(EXPOSE); r->mapping = SW(COMPLETED_NEW_MAPPING);
    return 1;
}
static int replace(vhd_sparse_writer *w, vhd_sparse_writer_record *r, const plan_unit *p, const unsigned char *src)
{
    vhd_status st;
    r->planned_eof = p->append + r->extent_bytes + 512;
    r->new_bat = (uint32_t)(p->append / 512);
    if (!assemble(w, r, p, src) || !flush(w, r, SW(BASELINE_FLUSH), 0)) return 0;
    r->trailer = SW(APPEND_TRAILER_UNCERTAIN); r->phase = SW(STAGE_BITMAP);
    ++w->diagnostics.accounting.staged_units;
    if (io(w, r, p->append, NULL, w->bitmap, w->bitmap_bytes, SW(CHECK_WRITE)).status != VHD_OK) return 0;
    r->phase = SW(STAGE_DATA);
    if (io(w, r, p->append + w->bitmap_bytes, NULL, w->data, w->info.block_size, SW(CHECK_WRITE)).status != VHD_OK) return 0;
    r->phase = SW(STAGE_FOOTER);
    if (io(w, r, p->append + r->extent_bytes, NULL, w->footer, 512, SW(CHECK_WRITE)).status != VHD_OK) return 0;
    r->trailer = SW(NEW_TRAILER_CONFIRMED); r->phase = SW(VERIFY_LENGTH);
    r->physical_prefix = 0;
    if (!live(w, r)) return 0;
    r->member_index = w->member_count;
    st = vhd_storage_get_length(w->storage, &r->verified_eof); r->underlying = (vhd_io_result){st, 0};
    if (st == VHD_INVALID_BACKEND) { violation(r, SW(REASON_CALLBACK_RESULT)); return 0; }
    if (!live(w, r)) return 0;
    r->member_index = w->member_count;
    if (st != VHD_OK) { reject(r, st, SW(CHECK_WRITE), SW(FIELD_NONE)); return 0; }
    if (r->verified_eof != r->planned_eof) { violation(r, SW(REASON_LENGTH_MISMATCH)); return 0; }
    r->length_verified = 1;
    if (!flush(w, r, SW(PREPARATION_FLUSH), 1)) return 0;
    r->trailer = SW(NEW_TRAILER_SCOPE_ESTABLISHED);
    if (!publish(w, r)) return 0;
    w->bat[p->block] = r->new_bat; w->info.footer.backing_length = r->planned_eof;
    if (p->entry == UINT32_MAX) ++w->info.allocated_extents;
    else ++w->diagnostics.accounting.retired_units;
    r->logical_transferred += p->length; ++r->completed_units;
    return 1;
}
static int retire_zero_mapping(vhd_sparse_writer *, vhd_sparse_writer_record *, uint64_t, uint64_t);

static int perform_zero(vhd_sparse_writer *w, vhd_sparse_writer_record *r, const plan_unit *p)
{
    if (p->replacement) return replace(w, r, p, NULL);
    if (p->zero_mode == SW(UNIT_REMOVE) &&
        !retire_zero_mapping(w, r, p->block, w->diagnostics.accounting.retired_units + 1)) return 0;
    r->phase = SW(EXPOSE);
    r->logical_transferred += p->length;
    ++r->completed_units;
    return 1;
}

static vhd_io_result write_at(vhd_sparse_writer *w, uint64_t off, const void *buf, size_t n,
    int initialized, vhd_sparse_zero_candidate candidate, void *context)
{
    vhd_sparse_writer_record r;
    vhd_status status;
    size_t count = 0;
    if (w == NULL) return (vhd_io_result){VHD_INVALID_ARGUMENT, 0};
    begin(w, &r, SW(WRITE));
    if (gate(w, &r)) return (vhd_io_result){r.status, 0};
    if (!request(w, &r, off, buf, n, 1) || n == 0) goto done;
    if (initialized && (!w->options.initialize_write_blocks || w->compaction_owner != NULL)) {
        reject(&r, VHD_NOT_SUPPORTED, SW(CHECK_ARGUMENT), SW(FIELD_BINDING)); goto done;
    }
    if (!plan(w, &r, off, initialized ? buf : NULL, n, &count)) goto done;
    for (size_t i = 0; i < count; ++i) {
        const plan_unit *p = &w->plan[i];
        const unsigned char *src = (const unsigned char *)buf + r.logical_transferred;
        unit(w, &r, p);
        if (p->zero_mode != SW(UNIT_NONE)) { if (!perform_zero(w, &r, p)) break; }
        else if (p->replacement) { if (!replace(w, &r, p, src)) break; }
        else {
            r.phase = SW(IN_PLACE);
            vhd_io_result out = io(w, &r, (uint64_t)p->entry * 512 + w->bitmap_bytes + p->within,
                                   NULL, src, p->length, SW(CHECK_WRITE));
            r.logical_transferred += out.transferred;
            if (out.status != VHD_OK) break;
            ++r.completed_units;
        }
    }
done:
    status = finish(w, &r);
    if (status == VHD_OK && candidate != NULL)
        for (size_t i = 0; i < count; ++i)
            if (w->plan[i].zero_mode == SW(UNIT_REPLACE))
                candidate(context, w->plan[i].block);
    return (vhd_io_result){status, r.logical_transferred};
}
vhd_io_result vhd_sparse_writer_write_at(vhd_sparse_writer *w, uint64_t off, const void *buf, size_t n)
{
    return write_at(w, off, buf, n, 0, NULL, NULL);
}
vhd_io_result vhd_sparse_writer_write_initialized_at(vhd_sparse_writer *w, uint64_t off,
    const void *buf, size_t n, vhd_sparse_zero_candidate candidate, void *context)
{
    return write_at(w, off, buf, n, 1, candidate, context);
}
/* Complete ZERO plan before effects. Geometry/presence only: payload is never
 * searched for zero. M04 qualification makes admitted dynamic clear bits enough. */
static int zero_plan(vhd_sparse_writer *w, vhd_sparse_writer_record *r,
                     uint64_t off, size_t n, size_t *count)
{
    uint64_t blocks = (off % w->info.block_size + (uint64_t)n - 1) / w->info.block_size + 1;
    uint64_t eof = w->info.footer.backing_length, append_bytes = 0, total;
    uint64_t mappings = w->info.allocated_extents, staged = 0, retired = 0;
    uint64_t charge = w->bitmap_bytes + (uint64_t)w->info.block_size + 512;
    r->phase = SW(PLAN);
    if (!limit(r, blocks, w->plan_capacity, SW(FIELD_MAX_REQUEST_BLOCKS)) ||
        !limit(r, mappings, w->options.max_allocated_extents, SW(FIELD_MAX_ALLOCATED_EXTENTS))) return 0;
    *count = (size_t)blocks;
    for (size_t i = 0; i < *count; ++i) {
        plan_unit *p = &w->plan[i];
        *p = (plan_unit){0};
        p->block = (uint32_t)(off / w->info.block_size); p->entry = w->bat[p->block];
        p->within = (size_t)(off % w->info.block_size); p->length = w->info.block_size - p->within;
        if (p->length > n) p->length = n;
        r->block_index = p->block;
        p->zero_mode = SW(UNIT_NO_OP);
        if (w->member_count != 0) {
            p->zero_mode = SW(UNIT_REPLACE);
            if (!bitmap(w, r, p->entry, SW(CHECK_PLAN_READ))) return 0;
        } else if (!standalone_zero(w, r, p)) return 0;
        p->replacement = p->zero_mode == SW(UNIT_REPLACE);
        if (p->replacement) {
            p->append = eof;
            if (eof / 512 >= UINT32_MAX) {
                reject(r, VHD_OUT_OF_RANGE, SW(CHECK_ADDRESSABILITY), SW(FIELD_BAT_ADDRESS));
                r->requirement = eof / 512; r->limit = UINT32_MAX - 1; return 0;
            }
            if (!add(r, eof, charge, &eof, SW(FIELD_MAX_PHYSICAL_LENGTH)) ||
                !add(r, append_bytes, charge, &append_bytes, SW(FIELD_MAX_REQUEST_APPEND_BYTES))) return 0;
            ++staged;
            if (p->entry == UINT32_MAX) ++mappings;
            else ++retired;
        } else if (p->zero_mode == SW(UNIT_REMOVE)) { --mappings; ++retired; }
        if (!limit(r, mappings, w->options.max_allocated_extents, SW(FIELD_MAX_ALLOCATED_EXTENTS))) return 0;
        off += p->length; n -= p->length;
    }
    r->request_append = append_bytes;
    if (!limit(r, append_bytes, w->options.max_request_append_bytes, SW(FIELD_MAX_REQUEST_APPEND_BYTES)) ||
        !limit(r, eof, w->options.max_physical_length, SW(FIELD_MAX_PHYSICAL_LENGTH)) ||
        !add(r, w->diagnostics.accounting.session_append, append_bytes, &total, SW(FIELD_MAX_SESSION_APPEND_BYTES)) ||
        !limit(r, total, w->options.max_session_append_bytes, SW(FIELD_MAX_SESSION_APPEND_BYTES)) ||
        !add(r, w->diagnostics.accounting.staged_units, staged, &total, SW(FIELD_STAGED_UNITS)) ||
        !add(r, w->diagnostics.accounting.retired_units, retired, &total, SW(FIELD_RETIRED_UNITS))) return 0;
    return 1;
}
vhd_sparse_writer_zero_result vhd_sparse_writer_zero_at(vhd_sparse_writer *w, uint64_t off, size_t n)
{
    vhd_sparse_writer_record r;
    vhd_sparse_writer_zero_result out = { VHD_INVALID_ARGUMENT, 0, SW(RECLAMATION_UNSUPPORTED), 0, 0 };
    size_t count = 0;
    if (w == NULL) return out;
    begin(w, &r, SW(ZERO));
    if (gate(w, &r)) { out.status = r.status; return out; }
    /* ZERO has no buffer; the non-NULL marker is never read by request(). */
    if (!request(w, &r, off, w, n, 1) || n == 0 || !zero_plan(w, &r, off, n, &count)) goto done;
    for (size_t i = 0; i < count; ++i) {
        const plan_unit *p = &w->plan[i];
        unit(w, &r, p);
        if (!perform_zero(w, &r, p)) break;
    }
done:
    out.status = finish(w, &r); out.logical_transferred = r.logical_transferred;
    return out;
}
vhd_status vhd_sparse_writer_flush(vhd_sparse_writer *w)
{
    vhd_sparse_writer_record r;
    if (w == NULL) return VHD_INVALID_ARGUMENT;
    begin(w, &r, SW(FLUSH)); if (gate(w, &r)) return r.status;
    (void)flush(w, &r, SW(PUBLIC_FLUSH), 3);
    return finish(w, &r);
}
vhd_status vhd_sparse_writer_get_diagnostics(const vhd_sparse_writer *w, vhd_sparse_writer_diagnostics *out)
{
    if (w == NULL || out == NULL) return VHD_INVALID_ARGUMENT;
    *out = w->diagnostics; return VHD_OK;
}
uint64_t vhd_sparse_writer_retired_units(const vhd_sparse_writer *w)
{
    return w->diagnostics.accounting.retired_units;
}
vhd_status vhd_sparse_writer_close(vhd_sparse_writer **owner)
{
    vhd_sparse_writer *w;
    if (owner == NULL) return VHD_INVALID_ARGUMENT;
    w = *owner;
    if (w == NULL) return VHD_OK;
    *owner = NULL; release(w); return VHD_OK;
}

/* Shares the one committed BAT and admission-retained footer; no second writer. */
#include "compaction_impl.h"
