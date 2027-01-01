#include "sparse_overlay.h"
_Static_assert(sizeof(size_t) <= sizeof(uint64_t), "size_t must fit uint64_t");

static int equal_bytes(const unsigned char *a, const unsigned char *b, size_t n)
{
    for (size_t i = 0; i < n; ++i) if (a[i] != b[i]) return 0;
    return 1;
}
static int zero_bytes(const unsigned char *a, size_t n)
{
    for (size_t i = 0; i < n; ++i) if (a[i] != 0) return 0;
    return 1;
}
static int bounded(extent e, uint64_t length)
{
    return e.start <= length && e.length <= length - e.start;
}
static int overlap(extent a, extent b)
{
    return a.start < b.start + b.length && b.start < a.start + a.length;
}
vhd_status vhd_sparse_record(const vhd_storage *s, uint64_t offset, void *p, size_t n)
{
    vhd_status status = vhd_storage_read_exact(s, offset, p, n).status;
    return status == VHD_END_OF_FILE ? VHD_TRUNCATED_METADATA : status;
}
int vhd_sparse_reserve(size_t *used, size_t bytes, size_t limit)
{
    if (*used > limit || bytes > limit - *used) return 0;
    *used += bytes;
    return 1;
}

static void sift(extent *a, size_t root, size_t count)
{
    while (root < count / 2) {
        size_t child = root * 2 + 1;
        if (child + 1 < count && a[child].start < a[child + 1].start) ++child;
        if (a[root].start >= a[child].start) break;
        extent tmp = a[root]; a[root] = a[child]; a[child] = tmp;
        root = child;
    }
}
static void sort_extents(extent *a, size_t count)
{
    for (size_t i = count / 2; i != 0; --i) sift(a, i - 1, count);
    for (size_t n = count; n > 1; --n) {
        extent tmp = a[0]; a[0] = a[n - 1]; a[n - 1] = tmp;
        sift(a, 0, n - 1);
    }
}

static vhd_fixed_info footer_info(const vhd_footer *f, uint64_t length)
{
    vhd_fixed_info i = { 0 };
    i.virtual_size = f->current_size; i.backing_length = length;
    i.original_size = f->original_size; i.data_offset = f->data_offset;
    i.features = f->features; i.format_version = f->format_version;
    i.timestamp = f->timestamp; i.creator_version = f->creator_version;
    i.disk_type = f->disk_type; i.checksum = f->checksum;
    i.cylinders = f->cylinders; i.heads = f->heads;
    i.sectors_per_track = f->sectors_per_track; i.saved_state = f->saved_state;
    for (size_t n = 0; n < 4; ++n) {
        i.creator_application[n] = f->creator_application[n];
        i.creator_host_os[n] = f->creator_host_os[n];
    }
    for (size_t n = 0; n < 16; ++n) i.unique_id[n] = f->unique_id[n];
    return i;
}

static vhd_differencing_open_result prepare_impl(const vhd_storage *s,
    const vhd_fixed_info *parent, const vhd_differencing_options *o,
    size_t initial_bytes, size_t session_bytes, vhd_sparse_prepared *out)
{
    vhd_differencing_open_result result = { VHD_OK, VHD_DIFFERENCING_CHECK_NONE };
    workspace *w = NULL;
    uint32_t *bat = NULL;
    extent *extents = NULL;
    uint64_t length, required, payload_bytes = 0, extent_bytes;
    size_t used = initial_bytes, bat_bytes, inventory_bytes, extent_count;
    size_t metadata_count = 4;
    uint32_t locators = 0, allocated = 0;
    vhd_bat_size bs;
    vhd_block_size block;
    vhd_status front_status, tail_status;
#define FAIL(st, ck) do { result.status = (st); result.check = (ck); goto done; } while (0)
#define LIMIT(bytes) do { if (!vhd_sparse_reserve(&used, (bytes), o->max_metadata_bytes)) \
    FAIL(VHD_OUT_OF_RANGE, VHD_DIFFERENCING_CHECK_RESOURCE_LIMIT); } while (0)
    result.status = vhd_storage_validate(s);
    if (result.status != VHD_OK) FAIL(result.status, VHD_DIFFERENCING_CHECK_STORAGE);
    result.status = vhd_storage_get_length(s, &length);
    if (result.status != VHD_OK) FAIL(result.status, VHD_DIFFERENCING_CHECK_LENGTH);
    if (length < 1024) FAIL(VHD_TRUNCATED_METADATA, VHD_DIFFERENCING_CHECK_LENGTH);
    if (length % 512 != 0) FAIL(VHD_NOT_SUPPORTED, VHD_DIFFERENCING_CHECK_LENGTH);
    LIMIT(sizeof(*w));
    w = o->allocator.allocate(o->allocator.context, sizeof(*w));
    if (w == NULL) FAIL(VHD_NO_MEMORY, VHD_DIFFERENCING_CHECK_ALLOCATION);
    result.status = vhd_sparse_record(s, 0, w->front, 512);
    if (result.status != VHD_OK) FAIL(result.status, VHD_DIFFERENCING_CHECK_FOOTERS);
    result.status = vhd_sparse_record(s, length - 512, w->raw, 512);
    if (result.status != VHD_OK) FAIL(result.status, VHD_DIFFERENCING_CHECK_FOOTERS);
    front_status = vhd_decode_footer(w->front, 512, &w->footer);
    tail_status = vhd_decode_footer(w->raw, 512, &w->tail);
    if (front_status != VHD_OK && tail_status != VHD_OK)
        FAIL(VHD_INVALID_METADATA, VHD_DIFFERENCING_CHECK_FOOTERS);
    if (front_status != VHD_OK || tail_status != VHD_OK)
        FAIL(VHD_NOT_SUPPORTED, VHD_DIFFERENCING_CHECK_RECOVERY);
    if (w->footer.disk_type != 4 || w->tail.disk_type != 4)
        FAIL(VHD_NOT_SUPPORTED, VHD_DIFFERENCING_CHECK_TYPE);
    if (!equal_bytes(w->front, w->raw, 512))
        FAIL(VHD_NOT_SUPPORTED, VHD_DIFFERENCING_CHECK_DISAGREEMENT);
    if ((w->footer.features != 2 && w->footer.features != 3) ||
        w->footer.saved_state > 1 || !zero_bytes(w->footer.reserved, sizeof(w->footer.reserved)))
        FAIL(VHD_NOT_SUPPORTED, VHD_DIFFERENCING_CHECK_FOOTER_FIELDS);
    if (w->footer.current_size == 0 || w->footer.current_size % 512 != 0)
        FAIL(VHD_INVALID_METADATA, VHD_DIFFERENCING_CHECK_CAPACITY);
    if (w->footer.current_size > VHD_CLASSIC_MAX_VIRTUAL)
        FAIL(VHD_NOT_SUPPORTED, VHD_DIFFERENCING_CHECK_CAPACITY);
    if (w->footer.current_size > o->max_virtual_size)
        FAIL(VHD_OUT_OF_RANGE, VHD_DIFFERENCING_CHECK_RESOURCE_LIMIT);
    w->metadata[0] = (extent){ 0, 512 };
    w->metadata[1] = (extent){ length - 512, 512 };
    w->metadata[2] = (extent){ w->footer.data_offset, 1024 };
    if (w->metadata[2].start % 512 != 0 || !bounded(w->metadata[2], length) ||
        overlap(w->metadata[2], w->metadata[0]) || overlap(w->metadata[2], w->metadata[1]))
        FAIL(VHD_INVALID_METADATA, VHD_DIFFERENCING_CHECK_METADATA_EXTENTS);
    result.status = vhd_sparse_record(s, w->metadata[2].start, w->raw, 1024);
    if (result.status == VHD_OK) result.status = vhd_decode_dynamic_header(w->raw, 1024, &w->header);
    if (result.status != VHD_OK) FAIL(result.status, VHD_DIFFERENCING_CHECK_HEADER);
    if (w->header.data_offset != UINT64_MAX)
        FAIL(VHD_NOT_SUPPORTED, VHD_DIFFERENCING_CHECK_SENTINEL);
    if (w->header.reserved != 0 ||
        !zero_bytes(w->header.reserved_tail, sizeof(w->header.reserved_tail)))
        FAIL(VHD_NOT_SUPPORTED, VHD_DIFFERENCING_CHECK_RESERVED);
    /* Parent Timestamp is informational. Validate the selected parent's UUID and capacity. */
    if (parent != NULL && !equal_bytes(w->header.parent_unique_id, parent->unique_id, 16))
        FAIL(VHD_PARENT_MISMATCH, VHD_DIFFERENCING_CHECK_PARENT_UUID);
    if (parent != NULL && w->footer.current_size != parent->virtual_size)
        FAIL(VHD_PARENT_MISMATCH, VHD_DIFFERENCING_CHECK_PARENT_CAPACITY);
    if (vhd_calc_block_size(w->header.block_size, &block) != VHD_OK)
        FAIL(VHD_INVALID_METADATA, VHD_DIFFERENCING_CHECK_BLOCK_SIZE);
    if (w->header.block_size > 4194304)
        FAIL(VHD_NOT_SUPPORTED, VHD_DIFFERENCING_CHECK_BLOCK_SIZE);
    if (w->header.block_size > o->max_block_size)
        FAIL(VHD_OUT_OF_RANGE, VHD_DIFFERENCING_CHECK_RESOURCE_LIMIT);
    result.status = vhd_calc_required_bat_entries(w->footer.current_size, w->header.block_size, &required);
    if (result.status != VHD_OK) FAIL(result.status, VHD_DIFFERENCING_CHECK_BAT_COVERAGE);
    if (w->header.max_table_entries < required)
        FAIL(VHD_INVALID_METADATA, VHD_DIFFERENCING_CHECK_BAT_COVERAGE);
    if (w->header.max_table_entries > required)
        FAIL(VHD_NOT_SUPPORTED, VHD_DIFFERENCING_CHECK_BAT_COVERAGE);
    if (required > o->max_bat_entries)
        FAIL(VHD_OUT_OF_RANGE, VHD_DIFFERENCING_CHECK_RESOURCE_LIMIT);
    result.status = vhd_calc_bat_size(w->header.max_table_entries, &bs);
    if (result.status != VHD_OK) FAIL(result.status, VHD_DIFFERENCING_CHECK_BAT_COVERAGE);
    w->metadata[3] = (extent){ w->header.table_offset, bs.stored_bytes };
    if (w->metadata[3].start % 512 != 0 || !bounded(w->metadata[3], length))
        FAIL(VHD_INVALID_METADATA, VHD_DIFFERENCING_CHECK_METADATA_EXTENTS);
    for (size_t i = 0; i < 3; ++i)
        if (overlap(w->metadata[3], w->metadata[i]))
            FAIL(VHD_INVALID_METADATA, VHD_DIFFERENCING_CHECK_METADATA_EXTENTS);
    for (size_t i = 0; i < VHD_PARENT_LOCATOR_COUNT; ++i) {
        const vhd_parent_locator *p = &w->header.locators[i];
        if (zero_bytes(p->platform_code, sizeof(p->platform_code))) {
            if (p->data_length != 0 || p->reserved != 0)
                FAIL(VHD_NOT_SUPPORTED, VHD_DIFFERENCING_CHECK_LOCATOR);
            /* A None locator can retain a previous reservation without a payload. */
            continue;
        }
        int unicode_path = equal_bytes(p->platform_code, (const unsigned char *)"W2ku", 4) ||
                           equal_bytes(p->platform_code, (const unsigned char *)"W2ru", 4);
        if (!unicode_path &&
            !equal_bytes(p->platform_code, (const unsigned char *)"Wi2k", 4) &&
            !equal_bytes(p->platform_code, (const unsigned char *)"Wi2r", 4) &&
            !equal_bytes(p->platform_code, (const unsigned char *)"Mac ", 4) &&
            !equal_bytes(p->platform_code, (const unsigned char *)"MacX", 4))
            FAIL(VHD_NOT_SUPPORTED, VHD_DIFFERENCING_CHECK_LOCATOR);
        /* DF05's observed byte reservation is specific to W2ku/W2ru. Protect
         * the full specification-sized reservation for known opaque codes.
         * No resolver interprets those payloads or guesses their units. */
        uint64_t space = unicode_path ? p->data_space_raw : (uint64_t)p->data_space_raw * 512;
        if (p->reserved != 0 || space == 0 || space % 512 != 0 ||
            (unicode_path && p->data_length % 2 != 0) || p->data_length > space)
            FAIL(VHD_INVALID_METADATA, VHD_DIFFERENCING_CHECK_LOCATOR);
        extent e = { p->data_offset, space };
        if (!bounded(e, length)) FAIL(VHD_INVALID_METADATA, VHD_DIFFERENCING_CHECK_LOCATOR);
        for (size_t j = 0; j < metadata_count; ++j)
            if (overlap(e, w->metadata[j]))
                FAIL(VHD_INVALID_METADATA, VHD_DIFFERENCING_CHECK_METADATA_EXTENTS);
        w->metadata[metadata_count++] = e;
        ++locators;
        if (vhd_checked_add_u64(payload_bytes, p->data_length, &payload_bytes) != VHD_OK ||
            payload_bytes > o->max_locator_payload_bytes)
            FAIL(VHD_OUT_OF_RANGE, VHD_DIFFERENCING_CHECK_RESOURCE_LIMIT);
    }
    if (bs.raw_bytes > SIZE_MAX) FAIL(VHD_OUT_OF_RANGE, VHD_DIFFERENCING_CHECK_RESOURCE_LIMIT);
    bat_bytes = (size_t)bs.raw_bytes;
    LIMIT(bat_bytes);
    bat = o->allocator.allocate(o->allocator.context, bat_bytes);
    if (bat == NULL) FAIL(VHD_NO_MEMORY, VHD_DIFFERENCING_CHECK_ALLOCATION);
    for (uint64_t off = 0; off < bs.stored_bytes; off += 512) {
        result.status = vhd_sparse_record(s, w->metadata[3].start + off, w->raw, 512);
        if (result.status != VHD_OK) FAIL(result.status, VHD_DIFFERENCING_CHECK_BAT);
        for (size_t j = 0; j < 128 && off / 4 + j < required; ++j) {
            const unsigned char *p = w->raw + j * 4;
            uint32_t v = (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 |
                         (uint32_t)p[2] << 8 | p[3];
            bat[(size_t)(off / 4) + j] = v;
            if (v != UINT32_MAX) {
                if (allocated == o->max_allocated_extents)
                    FAIL(VHD_OUT_OF_RANGE, VHD_DIFFERENCING_CHECK_RESOURCE_LIMIT);
                ++allocated;
            }
        }
    }
    if (vhd_checked_add_u64(allocated, metadata_count, &extent_bytes) != VHD_OK ||
        extent_bytes > SIZE_MAX)
        FAIL(VHD_OUT_OF_RANGE, VHD_DIFFERENCING_CHECK_RESOURCE_LIMIT);
    extent_count = (size_t)extent_bytes;
    if (vhd_checked_mul_u64(extent_bytes, sizeof(*extents), &extent_bytes) != VHD_OK ||
        extent_bytes > SIZE_MAX)
        FAIL(VHD_OUT_OF_RANGE, VHD_DIFFERENCING_CHECK_RESOURCE_LIMIT);
    inventory_bytes = (size_t)extent_bytes;
    LIMIT(inventory_bytes);
    LIMIT(session_bytes);
    extents = o->allocator.allocate(o->allocator.context, inventory_bytes);
    if (extents == NULL) FAIL(VHD_NO_MEMORY, VHD_DIFFERENCING_CHECK_ALLOCATION);
    for (size_t i = 0; i < metadata_count; ++i) extents[i] = w->metadata[i];
    size_t a = metadata_count;
    for (size_t i = 0; i < (size_t)required; ++i) {
        if (bat[i] == UINT32_MAX) continue;
        extent e = { (uint64_t)bat[i] * 512, block.extent_bytes };
        if (!bounded(e, length)) FAIL(VHD_INVALID_METADATA, VHD_DIFFERENCING_CHECK_BLOCK_EXTENTS);
        extents[a++] = e;
    }
    sort_extents(extents, extent_count);
    for (size_t i = 1; i < extent_count; ++i)
        if (overlap(extents[i - 1], extents[i]))
            FAIL(VHD_INVALID_METADATA, VHD_DIFFERENCING_CHECK_BLOCK_EXTENTS);
    for (size_t i = 0; i < VHD_PARENT_LOCATOR_COUNT; ++i) {
        const vhd_parent_locator *p = &w->header.locators[i];
        for (uint64_t off = 0; off < p->data_length;) {
            size_t n = sizeof(w->raw);
            if (p->data_length - off < n) n = (size_t)(p->data_length - off);
            result.status = vhd_sparse_record(s, p->data_offset + off, w->raw, n);
            if (result.status != VHD_OK) FAIL(result.status, VHD_DIFFERENCING_CHECK_LOCATOR_PAYLOAD);
            off += n;
        }
    }
    out->work = w; out->bat = bat; out->extents = extents;
    out->info.footer = footer_info(&w->footer, length);
    out->info.table_offset = w->header.table_offset;
    out->info.block_size = w->header.block_size;
    out->info.bat_entries = w->header.max_table_entries;
    out->info.allocated_extents = allocated;
    out->locators = locators; out->payload_bytes = payload_bytes;
    out->bitmap_bytes = (size_t)block.bitmap_stored_bytes;
    out->bat_bytes = bat_bytes; out->peak_bytes = used;
    result.status = VHD_OK; result.check = VHD_DIFFERENCING_CHECK_NONE;
    return result;
done:
    if (extents != NULL) o->allocator.deallocate(o->allocator.context, extents);
    if (bat != NULL) o->allocator.deallocate(o->allocator.context, bat);
    if (w != NULL) o->allocator.deallocate(o->allocator.context, w);
    return result;
#undef FAIL
#undef LIMIT
}

vhd_differencing_open_result vhd_sparse_prepare(const vhd_storage *s,
    const vhd_fixed_info *parent, const vhd_differencing_options *o,
    size_t initial_bytes, size_t session_bytes, vhd_sparse_prepared *out)
{
    return prepare_impl(s, parent, o, initial_bytes, session_bytes, out);
}

vhd_differencing_open_result vhd_sparse_prepare_unbound(const vhd_storage *s,
    const vhd_differencing_options *o, size_t initial_bytes,
    size_t session_bytes, vhd_sparse_prepared *out)
{
    return prepare_impl(s, NULL, o, initial_bytes, session_bytes, out);
}

void vhd_sparse_dispose(const vhd_allocator *a, vhd_sparse_prepared *p)
{
    if (p->extents != NULL) a->deallocate(a->context, p->extents);
    if (p->bat != NULL) a->deallocate(a->context, p->bat);
    if (p->work != NULL) a->deallocate(a->context, p->work);
}

size_t vhd_sparse_presence_run(uint32_t entry, const unsigned char *bitmap,
                               size_t pos, size_t remaining, int *present)
{
    size_t sector = pos / 512;
    *present = entry != UINT32_MAX && (bitmap[sector / 8] & (0x80u >> (sector % 8))) != 0;
    size_t run = 512 - pos % 512;
    if (run > remaining) run = remaining;
    while (run < remaining) {
        size_t next = (pos + run) / 512;
        int next_present = entry != UINT32_MAX && (bitmap[next / 8] & (0x80u >> (next % 8))) != 0;
        if (next_present != *present) break;
        size_t more = remaining - run;
        if (more > 512) more = 512;
        run += more;
    }
    return run;
}
