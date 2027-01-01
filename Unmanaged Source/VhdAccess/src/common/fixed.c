#include "vhd/vhd.h"
#include "metadata_io.h"
#include "layout.h"
#include "parent_view.h"
#include "fixed_admission.h"

_Static_assert(sizeof(size_t) <= sizeof(uint64_t), "size_t must fit uint64_t");

struct vhd_fixed_reader {
    const vhd_storage *storage;
    vhd_allocator allocator;
    vhd_fixed_info info;
    vhd_parent_view parent_view;
};

static vhd_fixed_open_result open_result(vhd_status status, vhd_fixed_check check)
{
    vhd_fixed_open_result value = { status, check };
    return value;
}

static vhd_fixed_info image_info(const vhd_footer *footer, uint64_t length)
{
    vhd_fixed_info info = { 0 };
    info.virtual_size = footer->current_size;
    info.backing_length = length;
    info.original_size = footer->original_size;
    info.data_offset = footer->data_offset;
    info.features = footer->features;
    info.format_version = footer->format_version;
    info.timestamp = footer->timestamp;
    info.creator_version = footer->creator_version;
    info.disk_type = footer->disk_type;
    info.checksum = footer->checksum;
    info.cylinders = footer->cylinders;
    info.heads = footer->heads;
    info.sectors_per_track = footer->sectors_per_track;
    info.saved_state = footer->saved_state;
    for (size_t i = 0; i < 4; ++i) {
        info.creator_application[i] = footer->creator_application[i];
        info.creator_host_os[i] = footer->creator_host_os[i];
    }
    for (size_t i = 0; i < 16; ++i) info.unique_id[i] = footer->unique_id[i];
    return info;
}

vhd_fixed_open_result vhd_fixed_admit(const vhd_storage *storage,
    uint64_t limit, vhd_fixed_info *info)
{
    uint64_t length, expected_length;
    vhd_footer footer;
    vhd_status status;
    status = vhd_storage_validate(storage);
    if (status != VHD_OK) return open_result(status, VHD_FIXED_CHECK_STORAGE);
    status = vhd_storage_get_length(storage, &length);
    if (status != VHD_OK) return open_result(status, VHD_FIXED_CHECK_LENGTH);
    if (length < VHD_FOOTER_SIZE) {
        return open_result(VHD_TRUNCATED_METADATA, VHD_FIXED_CHECK_LENGTH);
    }
    if (length % VHD_SECTOR_SIZE != 0) {
        return open_result(VHD_NOT_SUPPORTED, VHD_FIXED_CHECK_BACKING_ALIGNMENT);
    }
    status = vhd_read_footer_at(storage, length - VHD_FOOTER_SIZE, &footer);
    if (status != VHD_OK) return open_result(status, VHD_FIXED_CHECK_FOOTER);
    if (footer.disk_type != 2) {
        return open_result(VHD_NOT_SUPPORTED, VHD_FIXED_CHECK_TYPE);
    }
    if (footer.data_offset != UINT64_MAX) {
        return open_result(VHD_NOT_SUPPORTED, VHD_FIXED_CHECK_DATA_OFFSET);
    }
    if (footer.features != 2 && footer.features != 3) {
        return open_result(VHD_NOT_SUPPORTED, VHD_FIXED_CHECK_FEATURES);
    }
    if (footer.saved_state > 1) {
        return open_result(VHD_NOT_SUPPORTED, VHD_FIXED_CHECK_SAVED_STATE);
    }
    for (size_t i = 0; i < sizeof(footer.reserved); ++i) {
        if (footer.reserved[i] != 0) {
            return open_result(VHD_NOT_SUPPORTED, VHD_FIXED_CHECK_RESERVED);
        }
    }
    if (footer.current_size == 0 || footer.current_size % VHD_SECTOR_SIZE != 0) {
        return open_result(VHD_NOT_SUPPORTED, VHD_FIXED_CHECK_CAPACITY);
    }
    status = vhd_checked_add_u64(footer.current_size, VHD_FOOTER_SIZE, &expected_length);
    if (status != VHD_OK || expected_length != length) {
        return open_result(VHD_INVALID_METADATA, VHD_FIXED_CHECK_EXTENT);
    }
    *info = image_info(&footer, length);
    if (footer.current_size > limit) {
        return open_result(VHD_OUT_OF_RANGE, VHD_FIXED_CHECK_CAPACITY_LIMIT);
    }
    return open_result(VHD_OK, VHD_FIXED_CHECK_NONE);
}

vhd_fixed_open_result vhd_fixed_reader_open(const vhd_storage *storage,
    const vhd_fixed_options *options, vhd_fixed_reader **output)
{
    vhd_fixed_info info;
    vhd_fixed_open_result admitted;
    vhd_fixed_reader *reader;
    if (output == NULL || options == NULL || storage == NULL ||
        options->allocator.allocate == NULL || options->allocator.deallocate == NULL) {
        return open_result(VHD_INVALID_ARGUMENT, VHD_FIXED_CHECK_ARGUMENT);
    }
    admitted = vhd_fixed_admit(storage, options->max_virtual_size, &info);
    if (admitted.status != VHD_OK) return admitted;
    reader = (vhd_fixed_reader *)options->allocator.allocate(
        options->allocator.context, sizeof(*reader));
    if (reader == NULL) return open_result(VHD_NO_MEMORY, VHD_FIXED_CHECK_ALLOCATION);
    reader->storage = storage;
    reader->allocator = options->allocator;
    reader->info = info;
    reader->parent_view.kind = PARENT_FIXED;
    reader->parent_view.reader.fixed = reader;
    reader->parent_view.storage = storage;
    reader->parent_view.committed_bytes = sizeof(*reader);
    *output = reader;
    return open_result(VHD_OK, VHD_FIXED_CHECK_NONE);
}

vhd_status vhd_parent_view_from_fixed(const vhd_fixed_reader *r,
                                     const vhd_parent_view **out)
{
    if (r == NULL || out == NULL) return VHD_INVALID_ARGUMENT;
    *out = &r->parent_view;
    return VHD_OK;
}

vhd_status vhd_fixed_reader_get_info(const vhd_fixed_reader *reader,
                                    vhd_fixed_info *output)
{
    if (reader == NULL || output == NULL) return VHD_INVALID_ARGUMENT;
    *output = reader->info;
    return VHD_OK;
}

vhd_io_result vhd_fixed_reader_read_at(const vhd_fixed_reader *reader,
    uint64_t offset, void *buffer, size_t length)
{
    vhd_io_result result = { VHD_INVALID_ARGUMENT, 0 };
    if (reader == NULL || (length != 0 && buffer == NULL)) return result;
    result.status = vhd_storage_validate(reader->storage);
    if (result.status != VHD_OK) return result;
    if ((uint64_t)length > UINT64_MAX - offset) {
        result.status = VHD_OUT_OF_RANGE;
        return result;
    }
    if (length == 0 || offset >= reader->info.virtual_size) return result;
    if ((uint64_t)length > reader->info.virtual_size - offset) {
        /* The remainder is smaller than length and therefore fits size_t. */
        length = (size_t)(reader->info.virtual_size - offset);
    }
    return vhd_storage_read_exact(reader->storage, offset, buffer, length);
}

vhd_status vhd_fixed_reader_close(vhd_fixed_reader **reader)
{
    vhd_fixed_reader *value;
    vhd_allocator allocator;
    if (reader == NULL) return VHD_INVALID_ARGUMENT;
    value = *reader;
    if (value == NULL) return VHD_OK;
    allocator = value->allocator;
    *reader = NULL;
    allocator.deallocate(allocator.context, value);
    return VHD_OK;
}
