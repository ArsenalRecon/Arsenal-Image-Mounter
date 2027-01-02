#include "format.h"

static uint16_t read_be16(const unsigned char *p)
{
    return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}

static uint32_t read_be32(const unsigned char *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static uint64_t read_be64(const unsigned char *p)
{
    return ((uint64_t)read_be32(p) << 32) | read_be32(p + 4);
}

static void copy_bytes(unsigned char *to, const unsigned char *from, size_t count)
{
    for (size_t i = 0; i < count; ++i) {
        to[i] = from[i];
    }
}

static vhd_status checksum(const void *buffer, size_t length, size_t record_size,
                           size_t checksum_offset, uint32_t *out)
{
    const unsigned char *bytes = (const unsigned char *)buffer;
    uint32_t sum = 0;
    if (buffer == NULL || out == NULL) {
        return VHD_INVALID_ARGUMENT;
    }
    if (length < record_size) {
        return VHD_TRUNCATED_METADATA;
    }
    for (size_t i = 0; i < record_size; ++i) {
        if (i < checksum_offset || i >= checksum_offset + 4) {
            sum += bytes[i];
        }
    }
    *out = ~sum;
    return VHD_OK;
}

vhd_status vhd_footer_checksum(const void *buffer, size_t length, uint32_t *out)
{
    return checksum(buffer, length, VHD_FOOTER_SIZE, 64, out);
}

vhd_status vhd_dynamic_header_checksum(const void *buffer, size_t length,
                                       uint32_t *out)
{
    return checksum(buffer, length, VHD_DYNAMIC_HEADER_SIZE, 36, out);
}

static vhd_status check_record(const unsigned char *bytes, const char *cookie,
                               uint32_t expected_checksum, size_t checksum_offset,
                               size_t version_offset)
{
    for (size_t i = 0; i < 8; ++i) {
        if (bytes[i] != (unsigned char)cookie[i]) {
            return VHD_INVALID_METADATA;
        }
    }
    if (read_be32(bytes + checksum_offset) != expected_checksum) {
        return VHD_INVALID_METADATA;
    }
    if (read_be32(bytes + version_offset) != VHD_FORMAT_VERSION) {
        return VHD_NOT_SUPPORTED;
    }
    return VHD_OK;
}

vhd_status vhd_decode_footer(const void *buffer, size_t length, vhd_footer *out)
{
    const unsigned char *p = (const unsigned char *)buffer;
    vhd_footer value;
    uint32_t sum;
    vhd_status status;
    if (out == NULL) {
        return VHD_INVALID_ARGUMENT;
    }
    status = vhd_footer_checksum(buffer, length, &sum);
    if (status != VHD_OK) {
        return status;
    }
    status = check_record(p, "conectix", sum, 64, 12);
    if (status != VHD_OK) {
        return status;
    }

    value.features = read_be32(p + 8);
    value.format_version = read_be32(p + 12);
    value.data_offset = read_be64(p + 16);
    value.timestamp = read_be32(p + 24);
    copy_bytes(value.creator_application, p + 28, 4);
    value.creator_version = read_be32(p + 32);
    copy_bytes(value.creator_host_os, p + 36, 4);
    value.original_size = read_be64(p + 40);
    value.current_size = read_be64(p + 48);
    value.cylinders = read_be16(p + 56);
    value.heads = p[58];
    value.sectors_per_track = p[59];
    value.disk_type = read_be32(p + 60);
    value.checksum = sum;
    copy_bytes(value.unique_id, p + 68, 16);
    value.saved_state = p[84];
    copy_bytes(value.reserved, p + 85, 427);
    *out = value;
    return VHD_OK;
}

vhd_status vhd_decode_dynamic_header(const void *buffer, size_t length,
                                      vhd_dynamic_header *out)
{
    const unsigned char *p = (const unsigned char *)buffer;
    vhd_dynamic_header value;
    uint32_t sum;
    vhd_status status;
    if (out == NULL) {
        return VHD_INVALID_ARGUMENT;
    }
    status = vhd_dynamic_header_checksum(buffer, length, &sum);
    if (status != VHD_OK) {
        return status;
    }
    status = check_record(p, "cxsparse", sum, 36, 24);
    if (status != VHD_OK) {
        return status;
    }

    value.data_offset = read_be64(p + 8);
    value.table_offset = read_be64(p + 16);
    value.header_version = read_be32(p + 24);
    value.max_table_entries = read_be32(p + 28);
    value.block_size = read_be32(p + 32);
    value.checksum = sum;
    copy_bytes(value.parent_unique_id, p + 40, 16);
    value.parent_timestamp = read_be32(p + 56);
    value.reserved = read_be32(p + 60);
    copy_bytes(value.parent_name_raw, p + 64, 512);
    for (size_t i = 0; i < VHD_PARENT_LOCATOR_COUNT; ++i) {
        const unsigned char *entry = p + 576 + 24 * i;
        copy_bytes(value.locators[i].platform_code, entry, 4);
        value.locators[i].data_space_raw = read_be32(entry + 4);
        value.locators[i].data_length = read_be32(entry + 8);
        value.locators[i].reserved = read_be32(entry + 12);
        value.locators[i].data_offset = read_be64(entry + 16);
    }
    copy_bytes(value.reserved_tail, p + 768, 256);
    *out = value;
    return VHD_OK;
}
