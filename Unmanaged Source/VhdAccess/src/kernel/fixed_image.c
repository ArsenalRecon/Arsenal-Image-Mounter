#include "fixed_image.h"

static vhd_status open_profile(vhd_fixed_image *image, const vhd_storage *storage,
                              const vhd_allocator *allocator, uint64_t limit, vhd_flush_scope scope)
{
    vhd_fixed_writer_options options = {0};
    vhd_status status;
    if (image == NULL || allocator == NULL || image->writer != NULL)
        return VHD_INVALID_ARGUMENT;
    options.max_virtual_size = limit;
    options.max_writer_bytes = 65536;
    options.max_request_bytes = VHD_FIXED_IMAGE_MAX_REQUEST;
    options.allocator = *allocator;
    options.accepted_flush_scope = scope;
    options.mutation_authorized = options.relationships_safe = 1;
    options.storage_contract = VHD_FIXED_WRITER_IN_PLACE_V1;
    status = vhd_fixed_writer_open(storage, &options, &image->writer).status;
    if (status == VHD_OK) status = vhd_fixed_writer_get_info(image->writer, &image->info);
    if (status != VHD_OK) vhd_fixed_image_close(image);
    return status;
}

vhd_status vhd_fixed_image_open(vhd_fixed_image *image, const vhd_storage *storage,
    const vhd_allocator *allocator, uint64_t limit)
{ return open_profile(image, storage, allocator, limit, VHD_FLUSH_HOST); }
vhd_status vhd_fixed_image_open_volatile(vhd_fixed_image *image, const vhd_storage *storage,
    const vhd_allocator *allocator, uint64_t limit)
{ return open_profile(image, storage, allocator, limit, VHD_FLUSH_VOLATILE); }

vhd_io_result vhd_fixed_image_write(vhd_fixed_image *image, uint64_t offset,
                                   const void *buffer, size_t length)
{
    vhd_io_result io;
    if (image == NULL) return (vhd_io_result){VHD_INVALID_ARGUMENT, 0};
    io = vhd_fixed_writer_write_at(image->writer, offset, buffer, length);
    if (io.status == VHD_OK && length != 0)
        io.status = vhd_fixed_writer_flush(image->writer);
    return io;
}

void vhd_fixed_image_close(vhd_fixed_image *image)
{
    if (image != NULL) {
        (void)vhd_fixed_writer_close(&image->writer);
        image->info = (vhd_fixed_info){0};
    }
}
