#include "readonly_image.h"

vhd_status vhd_ro_image_open(vhd_ro_image *image, const vhd_storage *storage,
                              const vhd_allocator *allocator, uint64_t limit)
{
    vhd_fixed_options options;
    vhd_fixed_open_result fixed;
    vhd_status status;
    if (image == NULL || storage == NULL || allocator == NULL ||
        image->fixed != NULL || image->dynamic != NULL)
        return VHD_INVALID_ARGUMENT;
    options.max_virtual_size = limit;
    options.allocator = *allocator;
    fixed = vhd_fixed_reader_open(storage, &options, &image->fixed);
    status = fixed.status;
    if (status == VHD_OK) status = vhd_fixed_reader_get_info(image->fixed, &image->info);
    else if (fixed.check == VHD_FIXED_CHECK_TYPE) {
        vhd_dynamic_options dynamic = {limit, 4194304, VHD_IMAGE_MAX_BAT_ENTRIES, VHD_IMAGE_MAX_EXTENTS,
                                        VHD_IMAGE_READER_BYTES, *allocator};
        status = vhd_dynamic_reader_open(storage, &dynamic, &image->dynamic).status;
        if (status == VHD_OK) {
            vhd_dynamic_info info;
            status = vhd_dynamic_reader_get_info(image->dynamic, &info);
            if (status == VHD_OK) image->info = info.footer;
        }
    }
    if (status != VHD_OK) vhd_ro_image_close(image);
    return status;
}

vhd_io_result vhd_ro_image_read(vhd_ro_image *image, uint64_t offset, void *buffer, size_t length)
{
    if (image == NULL) return (vhd_io_result){VHD_INVALID_ARGUMENT, 0};
    if (image->fixed != NULL) return vhd_fixed_reader_read_at(image->fixed, offset, buffer, length);
    if (image->dynamic != NULL) return vhd_dynamic_reader_read_at(image->dynamic, offset, buffer, length);
    return (vhd_io_result){VHD_INVALID_ARGUMENT, 0};
}

void vhd_ro_image_close(vhd_ro_image *image)
{
    if (image != NULL) {
        (void)vhd_fixed_reader_close(&image->fixed);
        (void)vhd_dynamic_reader_close(&image->dynamic);
        image->info = (vhd_fixed_info){0};
    }
}
