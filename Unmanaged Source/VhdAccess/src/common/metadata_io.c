#include "metadata_io.h"
#include "layout.h"

static vhd_status read_record(const vhd_storage *storage, uint64_t offset,
                              unsigned char *bytes, size_t size)
{
    uint64_t end, length;
    vhd_io_result read;
    vhd_status status = vhd_storage_validate(storage);
    if (status != VHD_OK) return status;
    status = vhd_checked_add_u64(offset, (uint64_t)size, &end);
    if (status != VHD_OK) return status;
    status = vhd_storage_get_length(storage, &length);
    if (status != VHD_OK) return status;
    if (end > length) return VHD_TRUNCATED_METADATA;
    read = vhd_storage_read_exact(storage, offset, bytes, size);
    return read.status == VHD_END_OF_FILE ? VHD_TRUNCATED_METADATA : read.status;
}

vhd_status vhd_read_footer_at(const vhd_storage *storage, uint64_t offset,
                             vhd_footer *output)
{
    unsigned char bytes[VHD_FOOTER_SIZE];
    vhd_status status;
    if (output == NULL) return VHD_INVALID_ARGUMENT;
    status = read_record(storage, offset, bytes, sizeof(bytes));
    if (status != VHD_OK) return status;
    return vhd_decode_footer(bytes, sizeof(bytes), output);
}

vhd_status vhd_read_dynamic_header_at(const vhd_storage *storage, uint64_t offset,
                                     vhd_dynamic_header *output)
{
    unsigned char bytes[VHD_DYNAMIC_HEADER_SIZE];
    vhd_status status;
    if (output == NULL) return VHD_INVALID_ARGUMENT;
    status = read_record(storage, offset, bytes, sizeof(bytes));
    if (status != VHD_OK) return status;
    return vhd_decode_dynamic_header(bytes, sizeof(bytes), output);
}
