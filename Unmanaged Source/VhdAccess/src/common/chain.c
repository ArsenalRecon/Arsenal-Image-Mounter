#include "vhd/chain.h"
#include "chain_read_detail.h"
#include "parent_view.h"
#include "sparse_overlay.h"

_Static_assert(sizeof(size_t) <= sizeof(uint64_t), "size_t must fit uint64_t");

typedef struct chain_overlay_state {
    vhd_dynamic_info info;
    uint32_t *bat;
    size_t bitmap_bytes;
    unsigned char bitmap[1024];
} chain_overlay_state;
typedef struct chain_member {
    const vhd_storage *storage;
    const void *identity;
    chain_overlay_state *overlay; /* NULL for the borrowed base. */
} chain_member;
typedef struct chain_frame {
    uint64_t offset;
    size_t remaining, within, chunk;
    uint32_t entry;
} chain_frame;
struct vhd_chain_reader {
    vhd_allocator allocator;
    const vhd_chain_binding *binding;
    vhd_chain_binding bound;
    chain_member *inventory;
    chain_frame *frames;
    vhd_chain_info info;
};

static int array_bytes(size_t count, size_t element, size_t *out)
{
    if (count > SIZE_MAX / element) return 0;
    *out = count * element;
    return 1;
}
static int binding_header(const vhd_chain_binding *b, const vhd_chain_binding *saved)
{
    return b->state == VHD_BINDING_STABLE && b->state == saved->state &&
        b->base == saved->base && b->overlays == saved->overlays &&
        b->parent_links == saved->parent_links && b->identity_domain == saved->identity_domain &&
        b->base_identity == saved->base_identity && b->generation == saved->generation;
}
static int same_binding(const vhd_chain_reader *r, size_t *member)
{
    *member = SIZE_MAX;
    if (!binding_header(r->binding, &r->bound)) return 0;
    *member = 0;
    if (r->bound.base->storage != r->inventory[0].storage ||
        r->bound.base_identity != r->inventory[0].identity) return 0;
    for (size_t i = 1; i < r->info.members; ++i) {
        *member = i;
        const vhd_chain_overlay *o = &r->bound.overlays[i - 1];
        if (o->storage != r->inventory[i].storage ||
            o->object_identity != r->inventory[i].identity) return 0;
    }
    *member = SIZE_MAX;
    return 1;
}
static void release(vhd_chain_reader *r)
{
    vhd_allocator a = r->allocator;
    if (r->inventory != NULL) {
        for (size_t i = 1; i < r->info.members; ++i) {
            chain_overlay_state *s = r->inventory[i].overlay;
            if (s != NULL) {
                a.deallocate(a.context, s->bat);
                a.deallocate(a.context, s);
            }
        }
        a.deallocate(a.context, r->inventory);
    }
    if (r->frames != NULL) a.deallocate(a.context, r->frames);
    a.deallocate(a.context, r);
}

vhd_chain_open_result vhd_chain_reader_open(const vhd_parent_view *base,
    const vhd_chain_overlay *overlays, size_t depth, const vhd_chain_binding *binding,
    const vhd_chain_options *o, vhd_chain_reader **output)
{
    vhd_chain_open_result result = { VHD_INVALID_ARGUMENT, VHD_CHAIN_CHECK_ARGUMENT,
                                    SIZE_MAX, VHD_DIFFERENCING_CHECK_NONE };
    vhd_chain_reader *r = NULL;
    size_t members, inventory_bytes, frame_bytes, used = 0;
    vhd_parent_info pi;
    vhd_chain_binding bound;
    vhd_fixed_info parent;
#define FAIL(st, ck, idx) do { result.status = (st); result.check = (ck); \
    result.member_index = (idx); goto done; } while (0)
    if (base == NULL || overlays == NULL || o == NULL || output == NULL ||
        depth == 0 || o->allocator.allocate == NULL || o->allocator.deallocate == NULL) return result;
    /* CH11: no D+1, media I/O, allocation or member indexing before this gate. */
    if (o->max_parent_links == 0 || depth > o->max_parent_links || depth == SIZE_MAX)
        FAIL(VHD_OUT_OF_RANGE, VHD_CHAIN_CHECK_DEPTH, SIZE_MAX);
    members = depth + 1;
    if (!array_bytes(members, sizeof(chain_member), &inventory_bytes) ||
        !array_bytes(depth, sizeof(chain_frame), &frame_bytes) || o->max_metadata_bytes == 0)
        FAIL(VHD_OUT_OF_RANGE, VHD_CHAIN_CHECK_RESOURCE_LIMIT, SIZE_MAX);
    if (binding == NULL || binding->state != VHD_BINDING_STABLE || binding->base != base ||
        binding->overlays != overlays || binding->parent_links != depth ||
        binding->identity_domain == NULL || binding->base_identity == NULL)
        FAIL(VHD_INVALID_BINDING, VHD_CHAIN_CHECK_BINDING, SIZE_MAX);
    bound = *binding;
    result.status = vhd_parent_view_get_info(base, &pi);
    if (result.status != VHD_OK) FAIL(result.status, VHD_CHAIN_CHECK_BASE, 0);
    if (!vhd_sparse_reserve(&used, pi.committed_metadata_bytes, o->max_metadata_bytes) ||
        !vhd_sparse_reserve(&used, sizeof(*r), o->max_metadata_bytes) ||
        !vhd_sparse_reserve(&used, inventory_bytes, o->max_metadata_bytes) ||
        !vhd_sparse_reserve(&used, frame_bytes, o->max_metadata_bytes))
        FAIL(VHD_OUT_OF_RANGE, VHD_CHAIN_CHECK_RESOURCE_LIMIT, SIZE_MAX);
    r = o->allocator.allocate(o->allocator.context, sizeof(*r));
    if (r == NULL) FAIL(VHD_NO_MEMORY, VHD_CHAIN_CHECK_ALLOCATION, SIZE_MAX);
    *r = (vhd_chain_reader){ 0 };
    r->allocator = o->allocator; r->binding = binding; r->bound = bound;
    r->info.base = pi.footer; r->info.parent_links = depth; r->info.members = members;
    r->info.base_metadata_bytes = pi.committed_metadata_bytes;
    r->info.retained_metadata_bytes = used; r->info.peak_metadata_bytes = used;
    r->inventory = o->allocator.allocate(o->allocator.context, inventory_bytes);
    if (r->inventory == NULL) FAIL(VHD_NO_MEMORY, VHD_CHAIN_CHECK_ALLOCATION, SIZE_MAX);
    /* Initialize every owned pointer before any failure can enter release. */
    for (size_t i = 0; i < members; ++i) r->inventory[i] = (chain_member){ 0 };
    r->inventory[0].storage = base->storage; r->inventory[0].identity = bound.base_identity;
    for (size_t i = 1; i < members; ++i) {
        r->inventory[i].storage = overlays[i - 1].storage;
        r->inventory[i].identity = overlays[i - 1].object_identity;
        if (r->inventory[i].storage == NULL || r->inventory[i].identity == NULL)
            FAIL(VHD_INVALID_BINDING, VHD_CHAIN_CHECK_BINDING, i);
        for (size_t j = 0; j < i; ++j) {
            if (r->inventory[i].identity == r->inventory[j].identity ||
                r->inventory[i].storage == r->inventory[j].storage)
                FAIL(VHD_INVALID_BINDING, VHD_CHAIN_CHECK_IDENTITY, i);
        }
    }
    r->frames = o->allocator.allocate(o->allocator.context, frame_bytes);
    if (r->frames == NULL) FAIL(VHD_NO_MEMORY, VHD_CHAIN_CHECK_ALLOCATION, SIZE_MAX);
    if (!same_binding(r, &result.member_index))
        FAIL(VHD_INVALID_BINDING, VHD_CHAIN_CHECK_BINDING, result.member_index);
    parent = pi.footer;
    for (size_t i = 1; i < members; ++i) {
        vhd_sparse_prepared p = { 0 };
        vhd_differencing_options limits = { o->max_virtual_size, o->max_block_size,
            o->max_bat_entries, o->max_allocated_extents, o->max_locator_payload_bytes,
            o->max_metadata_bytes, o->allocator };
        /* Remaining totals bound the shared validator BEFORE the corresponding
         * BAT/extent loops or payload acquisition. Counters never exceed caps. */
        uint64_t remaining = o->max_total_bat_entries - r->info.total_bat_entries;
        if (remaining < limits.max_bat_entries) limits.max_bat_entries = (uint32_t)remaining;
        remaining = o->max_total_allocated_extents - r->info.total_allocated_extents;
        if (remaining < limits.max_allocated_extents) limits.max_allocated_extents = (uint32_t)remaining;
        remaining = o->max_total_locator_payload_bytes - r->info.total_locator_payload_bytes;
        if (remaining < limits.max_locator_payload_bytes) limits.max_locator_payload_bytes = remaining;
        vhd_differencing_open_result admission = vhd_sparse_prepare(r->inventory[i].storage,
            &parent, &limits, r->info.retained_metadata_bytes, sizeof(chain_overlay_state), &p);
        if (admission.status != VHD_OK) {
            result.member_check = admission.check;
            FAIL(admission.status, VHD_CHAIN_CHECK_MEMBER, i);
        }
        chain_overlay_state *s = o->allocator.allocate(o->allocator.context, sizeof(*s));
        if (s == NULL) {
            vhd_sparse_dispose(&o->allocator, &p);
            FAIL(VHD_NO_MEMORY, VHD_CHAIN_CHECK_ALLOCATION, i);
        }
        s->info = p.info; s->bat = p.bat; s->bitmap_bytes = p.bitmap_bytes;
        r->inventory[i].overlay = s; p.bat = NULL;
        if (p.peak_bytes > r->info.peak_metadata_bytes) r->info.peak_metadata_bytes = p.peak_bytes;
        /* Both requested sizes were checked/reserved together with scratch by
         * prepare. The additions below cannot exceed its admitted peak. */
        r->info.retained_metadata_bytes += sizeof(*s) + p.bat_bytes;
        r->info.total_bat_entries += p.info.bat_entries;
        r->info.total_allocated_extents += p.info.allocated_extents;
        r->info.total_locator_payload_bytes += p.payload_bytes;
        parent = p.info.footer;
        vhd_sparse_dispose(&o->allocator, &p);
    }
    if (!same_binding(r, &result.member_index))
        FAIL(VHD_INVALID_BINDING, VHD_CHAIN_CHECK_BINDING, result.member_index);
    r->info.leaf = parent;
    r->info.chain_metadata_bytes = r->info.retained_metadata_bytes - pi.committed_metadata_bytes;
    *output = r;
    result = (vhd_chain_open_result){ VHD_OK, VHD_CHAIN_CHECK_NONE, SIZE_MAX, VHD_DIFFERENCING_CHECK_NONE };
    return result;
done:
    if (r != NULL) release(r);
    return result;
#undef FAIL
}

vhd_status vhd_chain_reader_get_info(const vhd_chain_reader *r, vhd_chain_info *out)
{
    size_t member;
    if (r == NULL || out == NULL) return VHD_INVALID_ARGUMENT;
    if (!same_binding(r, &member)) return VHD_INVALID_BINDING;
    *out = r->info;
    return VHD_OK;
}
static void advance(chain_frame *f, size_t n)
{
    /* n <= chunk <= remaining, contained in the original checked request. */
    f->offset += n; f->remaining -= n; f->within += n; f->chunk -= n;
}
static vhd_io_result observed_exact(const vhd_storage *storage, uint64_t off,
    void *buffer, size_t length, vhd_chain_read_detail *detail)
{
    vhd_io_result out = { VHD_OK, 0 };
    while (out.transferred < length) {
        size_t n = length - out.transferred;
        if (n > storage->max_transfer) n = storage->max_transfer;
        detail->offset = off + out.transferred; detail->length = n;
        detail->result = vhd_storage_read_at(storage, detail->offset,
            (unsigned char *)buffer + out.transferred, n);
        out.status = detail->result.status;
        if (out.status == VHD_INVALID_BACKEND) break;
        out.transferred += detail->result.transferred;
        if (out.status != VHD_OK) break;
        if (detail->result.transferred == 0) { out.status = VHD_END_OF_FILE; break; }
    }
    return out;
}
vhd_io_result vhd_chain_read_observed(vhd_chain_reader *r, uint64_t off, void *buffer,
                                    size_t length, vhd_chain_read_detail *detail)
{
    vhd_io_result result = { VHD_INVALID_ARGUMENT, 0 };
    size_t member;
    if (r == NULL || (length != 0 && buffer == NULL)) return result;
    if (!same_binding(r, &member)) { result.status = VHD_INVALID_BINDING; return result; }
    for (size_t i = 0; i < r->info.members; ++i) {
        result.status = vhd_storage_validate(r->inventory[i].storage);
        if (result.status != VHD_OK) return result;
    }
    if ((uint64_t)length > UINT64_MAX - off) { result.status = VHD_OUT_OF_RANGE; return result; }
    if (length == 0 || off >= r->info.leaf.virtual_size) return result;
    if ((uint64_t)length > r->info.leaf.virtual_size - off)
        length = (size_t)(r->info.leaf.virtual_size - off);
    size_t level = r->info.parent_links;
    r->frames[level - 1] = (chain_frame){ off, length, 0, 0, 0 };
    for (;;) {
        chain_frame *f = &r->frames[level - 1];
        chain_overlay_state *s = r->inventory[level].overlay;
        if (f->remaining == 0) {
            if (level == r->info.parent_links) return result;
            ++level; /* Return to the already advanced suspended descendant. */
            continue;
        }
        if (f->chunk == 0) {
            f->within = (size_t)(f->offset % s->info.block_size);
            f->chunk = s->info.block_size - f->within;
            if (f->chunk > f->remaining) f->chunk = f->remaining;
            f->entry = s->bat[(size_t)(f->offset / s->info.block_size)];
            if (f->entry != UINT32_MAX) {
                if (detail != NULL) {
                    detail->member_index = level; detail->logical_base = 0; detail->bitmap = 1;
                    result.status = observed_exact(r->inventory[level].storage,
                        (uint64_t)f->entry * 512, s->bitmap, s->bitmap_bytes, detail).status;
                    if (result.status == VHD_END_OF_FILE) result.status = VHD_TRUNCATED_METADATA;
                } else result.status = vhd_sparse_record(r->inventory[level].storage,
                    (uint64_t)f->entry * 512, s->bitmap, s->bitmap_bytes);
                if (result.status != VHD_OK) return result;
            }
        }
        int present;
        size_t run = vhd_sparse_presence_run(f->entry, s->bitmap, f->within, f->chunk, &present);
        if (!present && level > 1) {
            /* One active frame/bitmap per member. Ancestor scratch cannot
             * overwrite a suspended descendant's bitmap. No recursive call. */
            r->frames[level - 2] = (chain_frame){ f->offset, run, 0, 0, 0 };
            advance(f, run);
            --level;
            continue;
        }
        unsigned char *target = (unsigned char *)buffer + result.transferred;
        vhd_io_result io;
        if (detail != NULL) {
            detail->member_index = present ? level : 0;
            detail->logical_base = !present; detail->bitmap = 0;
            if (present) io = observed_exact(r->inventory[level].storage,
                (uint64_t)f->entry * 512 + s->bitmap_bytes + f->within, target, run, detail);
            else {
                io = vhd_parent_read(r->bound.base, f->offset, target, run);
                detail->offset = f->offset; detail->length = run; detail->result = io;
            }
        } else io = present ? vhd_storage_read_exact(r->inventory[level].storage,
            (uint64_t)f->entry * 512 + s->bitmap_bytes + f->within, target, run) :
            vhd_parent_read(r->bound.base, f->offset, target, run);
        result.transferred += io.transferred;
        if (io.status != VHD_OK) { result.status = io.status; return result; }
        if (io.transferred != run) { result.status = VHD_END_OF_FILE; return result; }
        advance(f, run);
    }
}
vhd_io_result vhd_chain_reader_read_at(vhd_chain_reader *r, uint64_t off, void *buffer, size_t length)
{ return vhd_chain_read_observed(r, off, buffer, length, NULL); }
vhd_status vhd_chain_reader_close(vhd_chain_reader **owner)
{
    if (owner == NULL) return VHD_INVALID_ARGUMENT;
    vhd_chain_reader *r = *owner;
    if (r == NULL) return VHD_OK;
    *owner = NULL;
    release(r);
    return VHD_OK;
}
