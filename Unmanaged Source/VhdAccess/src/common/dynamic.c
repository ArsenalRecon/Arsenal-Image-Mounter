#include "vhd/dynamic.h"
#include "format.h"
#include "layout.h"
#include "parent_view.h"

_Static_assert(sizeof(size_t) <= sizeof(uint64_t), "size_t must fit uint64_t");

typedef struct extent { uint64_t start, length; } extent;
struct vhd_dynamic_reader {
    const vhd_storage *storage;
    vhd_allocator allocator;
    vhd_dynamic_info info;
    vhd_parent_view parent_view;
    uint32_t *bat;
    size_t bitmap_bytes;
    unsigned char bitmap[1024];
};
typedef struct workspace {
    unsigned char front[512], raw[1024];
    vhd_footer footer, tail;
    vhd_dynamic_header header;
} workspace;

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
    /* Only called with already bounded, nonempty extents. */
    return a.start < b.start + b.length && b.start < a.start + a.length;
}
static vhd_status record(const vhd_storage *s, uint64_t offset, void *p, size_t n)
{
    vhd_status status = vhd_storage_read_exact(s, offset, p, n).status;
    return status == VHD_END_OF_FILE ? VHD_TRUNCATED_METADATA : status;
}
static int reserve(size_t *used, size_t bytes, size_t limit)
{
    if (*used > limit || bytes > limit - *used) return 0;
    *used += bytes;
    return 1;
}

/* Iterative in-place heapsort of physical starts. All blocks have the same
 * extent length. O(A log A) worst-case time, constant auxiliary stack, no CRT.
 * child arithmetic is guarded by root < count/2 before multiplication. */
static void sift(uint64_t *a, size_t root, size_t count)
{
    while (root < count / 2) {
        size_t child = root * 2 + 1;
        if (child + 1 < count && a[child] < a[child + 1]) ++child;
        if (a[root] >= a[child]) break;
        uint64_t tmp = a[root]; a[root] = a[child]; a[child] = tmp;
        root = child;
    }
}
static void sort_starts(uint64_t *a, size_t count)
{
    for (size_t i = count / 2; i != 0; --i) sift(a, i - 1, count);
    for (size_t n = count; n > 1; --n) {
        uint64_t tmp = a[0]; a[0] = a[n - 1]; a[n - 1] = tmp;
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

vhd_dynamic_open_result vhd_dynamic_reader_open(const vhd_storage *s,
    const vhd_dynamic_options *o, vhd_dynamic_reader **output)
{
    vhd_dynamic_open_result result = { VHD_INVALID_ARGUMENT, VHD_DYNAMIC_CHECK_ARGUMENT };
    workspace *w = NULL;
    vhd_dynamic_reader *r = NULL;
    uint32_t *bat = NULL;
    uint64_t *starts = NULL, length, required;
    size_t used = 0, bat_bytes, start_bytes;
    uint32_t allocated = 0;
    vhd_bat_size bs;
    vhd_block_size block;
    extent metadata[4];
    vhd_status front_status, tail_status;
#define FAIL(st, ck) do { result.status = (st); result.check = (ck); goto done; } while (0)
#define LIMIT(bytes) do { if (!reserve(&used, (bytes), o->max_metadata_bytes)) \
    FAIL(VHD_OUT_OF_RANGE, VHD_DYNAMIC_CHECK_RESOURCE_LIMIT); } while (0)
    if (s == NULL || o == NULL || output == NULL ||
        o->allocator.allocate == NULL || o->allocator.deallocate == NULL) return result;
    result.status = vhd_storage_validate(s);
    if (result.status != VHD_OK) FAIL(result.status, VHD_DYNAMIC_CHECK_STORAGE);
    result.status = vhd_storage_get_length(s, &length);
    if (result.status != VHD_OK) FAIL(result.status, VHD_DYNAMIC_CHECK_LENGTH);
    if (length < 1024) FAIL(VHD_TRUNCATED_METADATA, VHD_DYNAMIC_CHECK_LENGTH);
    if (length % 512 != 0) FAIL(VHD_NOT_SUPPORTED, VHD_DYNAMIC_CHECK_LENGTH);
    LIMIT(sizeof(*w));
    w = o->allocator.allocate(o->allocator.context, sizeof(*w));
    if (w == NULL) FAIL(VHD_NO_MEMORY, VHD_DYNAMIC_CHECK_ALLOCATION);
    result.status = record(s, 0, w->front, 512);
    if (result.status != VHD_OK) FAIL(result.status, VHD_DYNAMIC_CHECK_FOOTERS);
    result.status = record(s, length - 512, w->raw, 512);
    if (result.status != VHD_OK) FAIL(result.status, VHD_DYNAMIC_CHECK_FOOTERS);
    front_status = vhd_decode_footer(w->front, 512, &w->footer);
    tail_status = vhd_decode_footer(w->raw, 512, &w->tail);
    if (front_status != VHD_OK && tail_status != VHD_OK)
        FAIL(VHD_INVALID_METADATA, VHD_DYNAMIC_CHECK_FOOTERS);
    if (front_status != VHD_OK || tail_status != VHD_OK)
        FAIL(VHD_NOT_SUPPORTED, VHD_DYNAMIC_CHECK_RECOVERY);
    if (w->footer.disk_type != 3 || w->tail.disk_type != 3)
        FAIL(VHD_NOT_SUPPORTED, VHD_DYNAMIC_CHECK_TYPE);
    if (!equal_bytes(w->front, w->raw, 512))
        FAIL(VHD_NOT_SUPPORTED, VHD_DYNAMIC_CHECK_DISAGREEMENT);
    if ((w->footer.features != 2 && w->footer.features != 3) ||
        w->footer.saved_state > 1 || !zero_bytes(w->footer.reserved, sizeof(w->footer.reserved)))
        FAIL(VHD_NOT_SUPPORTED, VHD_DYNAMIC_CHECK_FOOTER_FIELDS);
    if (w->footer.current_size == 0 || w->footer.current_size % 512 != 0)
        FAIL(VHD_INVALID_METADATA, VHD_DYNAMIC_CHECK_CAPACITY);
    if (w->footer.current_size > VHD_CLASSIC_MAX_VIRTUAL)
        FAIL(VHD_NOT_SUPPORTED, VHD_DYNAMIC_CHECK_CAPACITY);
    if (w->footer.current_size > o->max_virtual_size)
        FAIL(VHD_OUT_OF_RANGE, VHD_DYNAMIC_CHECK_RESOURCE_LIMIT);
    metadata[0] = (extent){ 0, 512 };
    metadata[1] = (extent){ length - 512, 512 };
    metadata[2] = (extent){ w->footer.data_offset, 1024 };
    if (metadata[2].start % 512 != 0 || !bounded(metadata[2], length) ||
        overlap(metadata[2], metadata[0]) || overlap(metadata[2], metadata[1]))
        FAIL(VHD_INVALID_METADATA, VHD_DYNAMIC_CHECK_METADATA_EXTENTS);
    result.status = record(s, metadata[2].start, w->raw, 1024);
    if (result.status == VHD_OK) result.status = vhd_decode_dynamic_header(w->raw, 1024, &w->header);
    if (result.status != VHD_OK) FAIL(result.status, VHD_DYNAMIC_CHECK_HEADER);
    if (w->header.data_offset != UINT64_MAX)
        FAIL(VHD_NOT_SUPPORTED, VHD_DYNAMIC_CHECK_SENTINEL);
    /* Everything after the checksum is parent metadata or reserved bytes. */
    if (!zero_bytes(w->raw + 40, 984))
        FAIL(VHD_NOT_SUPPORTED, VHD_DYNAMIC_CHECK_PARENT_FIELDS);
    if (vhd_calc_block_size(w->header.block_size, &block) != VHD_OK)
        FAIL(VHD_INVALID_METADATA, VHD_DYNAMIC_CHECK_BLOCK_SIZE);
    if (w->header.block_size > 4194304)
        FAIL(VHD_NOT_SUPPORTED, VHD_DYNAMIC_CHECK_BLOCK_SIZE);
    if (w->header.block_size > o->max_block_size)
        FAIL(VHD_OUT_OF_RANGE, VHD_DYNAMIC_CHECK_RESOURCE_LIMIT);
    result.status = vhd_calc_required_bat_entries(w->footer.current_size, w->header.block_size, &required);
    if (result.status != VHD_OK) FAIL(result.status, VHD_DYNAMIC_CHECK_BAT_COVERAGE);
    if (w->header.max_table_entries < required)
        FAIL(VHD_INVALID_METADATA, VHD_DYNAMIC_CHECK_BAT_COVERAGE);
    if (w->header.max_table_entries > required)
        FAIL(VHD_NOT_SUPPORTED, VHD_DYNAMIC_CHECK_BAT_COVERAGE);
    if (required > o->max_bat_entries)
        FAIL(VHD_OUT_OF_RANGE, VHD_DYNAMIC_CHECK_RESOURCE_LIMIT);
    result.status = vhd_calc_bat_size(w->header.max_table_entries, &bs);
    if (result.status != VHD_OK) FAIL(result.status, VHD_DYNAMIC_CHECK_BAT_COVERAGE);
    metadata[3] = (extent){ w->header.table_offset, bs.stored_bytes };
    if (metadata[3].start % 512 != 0 || !bounded(metadata[3], length))
        FAIL(VHD_INVALID_METADATA, VHD_DYNAMIC_CHECK_METADATA_EXTENTS);
    for (size_t i = 0; i < 3; ++i)
        if (overlap(metadata[3], metadata[i]))
            FAIL(VHD_INVALID_METADATA, VHD_DYNAMIC_CHECK_METADATA_EXTENTS);
    if (bs.raw_bytes > SIZE_MAX) FAIL(VHD_OUT_OF_RANGE, VHD_DYNAMIC_CHECK_RESOURCE_LIMIT);
    bat_bytes = (size_t)bs.raw_bytes;
    LIMIT(bat_bytes);
    bat = o->allocator.allocate(o->allocator.context, bat_bytes);
    if (bat == NULL) FAIL(VHD_NO_MEMORY, VHD_DYNAMIC_CHECK_ALLOCATION);
    /* Acquire the complete rounded BAT, including padding, in bounded chunks.
     * Decode in place into the separate logical-index inventory. */
    for (uint64_t off = 0; off < bs.stored_bytes; off += 512) {
        result.status = record(s, metadata[3].start + off, w->raw, 512);
        if (result.status != VHD_OK) FAIL(result.status, VHD_DYNAMIC_CHECK_BAT);
        for (size_t j = 0; j < 128 && off / 4 + j < required; ++j) {
            const unsigned char *p = w->raw + j * 4;
            uint32_t v = (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 |
                         (uint32_t)p[2] << 8 | p[3];
            bat[(size_t)(off / 4) + j] = v;
            if (v != UINT32_MAX) {
                if (allocated == o->max_allocated_extents)
                    FAIL(VHD_OUT_OF_RANGE, VHD_DYNAMIC_CHECK_RESOURCE_LIMIT);
                ++allocated;
            }
        }
    }
    if ((uint64_t)allocated * sizeof(*starts) > SIZE_MAX)
        FAIL(VHD_OUT_OF_RANGE, VHD_DYNAMIC_CHECK_RESOURCE_LIMIT);
    start_bytes = (size_t)allocated * sizeof(*starts);
    LIMIT(start_bytes);
    LIMIT(sizeof(*r));
    if (allocated != 0) {
        starts = o->allocator.allocate(o->allocator.context, start_bytes);
        if (starts == NULL) FAIL(VHD_NO_MEMORY, VHD_DYNAMIC_CHECK_ALLOCATION);
    }
    size_t a = 0;
    for (size_t i = 0; i < (size_t)required; ++i) {
        if (bat[i] == UINT32_MAX) continue;
        extent e = { (uint64_t)bat[i] * 512, block.extent_bytes };
        if (!bounded(e, length)) FAIL(VHD_INVALID_METADATA, VHD_DYNAMIC_CHECK_BLOCK_EXTENTS);
        for (size_t j = 0; j < 4; ++j)
            if (overlap(e, metadata[j])) FAIL(VHD_INVALID_METADATA, VHD_DYNAMIC_CHECK_BLOCK_EXTENTS);
        starts[a++] = e.start;
    }
    sort_starts(starts, allocated);
    for (size_t i = 1; i < allocated; ++i)
        if (starts[i] - starts[i - 1] < block.extent_bytes)
            FAIL(VHD_INVALID_METADATA, VHD_DYNAMIC_CHECK_BLOCK_EXTENTS);
    r = o->allocator.allocate(o->allocator.context, sizeof(*r));
    if (r == NULL) FAIL(VHD_NO_MEMORY, VHD_DYNAMIC_CHECK_ALLOCATION);
    r->storage = s; r->allocator = o->allocator; r->bat = bat;
    r->bitmap_bytes = (size_t)block.bitmap_stored_bytes;
    r->info.footer = footer_info(&w->footer, length);
    r->info.table_offset = w->header.table_offset;
    r->info.block_size = w->header.block_size;
    r->info.bat_entries = w->header.max_table_entries;
    r->info.allocated_extents = allocated;
    r->parent_view.kind = PARENT_DYNAMIC;
    r->parent_view.reader.dynamic = r;
    r->parent_view.storage = s;
    /* Both terms already reserved against the checked open peak. */
    r->parent_view.committed_bytes = sizeof(*r) + bat_bytes;
    *output = r;
    bat = NULL;
    result.status = VHD_OK; result.check = VHD_DYNAMIC_CHECK_NONE;
done:
    if (starts != NULL) o->allocator.deallocate(o->allocator.context, starts);
    if (bat != NULL) o->allocator.deallocate(o->allocator.context, bat);
    if (w != NULL) o->allocator.deallocate(o->allocator.context, w);
    return result;
#undef FAIL
#undef LIMIT
}

vhd_status vhd_dynamic_reader_get_info(const vhd_dynamic_reader *r, vhd_dynamic_info *out)
{
    if (r == NULL || out == NULL) return VHD_INVALID_ARGUMENT;
    *out = r->info;
    return VHD_OK;
}

vhd_status vhd_parent_view_from_dynamic(vhd_dynamic_reader *r,
                                       const vhd_parent_view **out)
{
    if (r == NULL || out == NULL) return VHD_INVALID_ARGUMENT;
    *out = &r->parent_view;
    return VHD_OK;
}
vhd_io_result vhd_dynamic_reader_read_at(vhd_dynamic_reader *r, uint64_t off,
                                        void *buffer, size_t length)
{
    vhd_io_result result = { VHD_INVALID_ARGUMENT, 0 };
    if (r == NULL || (length != 0 && buffer == NULL)) return result;
    result.status = vhd_storage_validate(r->storage);
    if (result.status != VHD_OK) return result;
    if ((uint64_t)length > UINT64_MAX - off) { result.status = VHD_OUT_OF_RANGE; return result; }
    if (length == 0 || off >= r->info.footer.virtual_size) return result;
    if ((uint64_t)length > r->info.footer.virtual_size - off)
        length = (size_t)(r->info.footer.virtual_size - off);
    while (result.transferred < length) {
        size_t within = (size_t)(off % r->info.block_size);
        size_t chunk = r->info.block_size - within;
        uint32_t entry = r->bat[(size_t)(off / r->info.block_size)];
        if (chunk > length - result.transferred) chunk = length - result.transferred;
        if (entry != UINT32_MAX) {
            result.status = record(r->storage, (uint64_t)entry * 512, r->bitmap, r->bitmap_bytes);
            if (result.status != VHD_OK) return result;
        }
        size_t done = 0;
        while (done < chunk) {
            size_t pos = within + done, sector = pos / 512;
            int present = entry != UINT32_MAX && (r->bitmap[sector / 8] & (0x80u >> (sector % 8))) != 0;
            size_t run = 512 - pos % 512;
            if (run > chunk - done) run = chunk - done;
            /* Coalesce sectors of equal presence, without reading payload holes. */
            while (run < chunk - done) {
                size_t next = (pos + run) / 512;
                int next_present = entry != UINT32_MAX && (r->bitmap[next / 8] & (0x80u >> (next % 8))) != 0;
                if (next_present != present) break;
                size_t more = chunk - done - run;
                if (more > 512) more = 512;
                run += more;
            }
            unsigned char *target = (unsigned char *)buffer + result.transferred;
            if (present) {
                vhd_io_result io = vhd_storage_read_exact(r->storage,
                    (uint64_t)entry * 512 + r->bitmap_bytes + pos, target, run);
                result.transferred += io.transferred;
                if (io.status != VHD_OK) { result.status = io.status; return result; }
            } else {
                for (size_t j = 0; j < run; ++j) target[j] = 0;
                result.transferred += run;
            }
            done += run;
        }
        off += chunk;
    }
    return result;
}
vhd_status vhd_dynamic_reader_close(vhd_dynamic_reader **owner)
{
    if (owner == NULL) return VHD_INVALID_ARGUMENT;
    vhd_dynamic_reader *r = *owner;
    if (r == NULL) return VHD_OK;
    vhd_allocator a = r->allocator;
    *owner = NULL;
    a.deallocate(a.context, r->bat);
    a.deallocate(a.context, r);
    return VHD_OK;
}
