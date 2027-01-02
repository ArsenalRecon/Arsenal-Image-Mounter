#include "layout.h"

vhd_status vhd_checked_add_u64(uint64_t a, uint64_t b, uint64_t *out)
{
    if (out == NULL) {
        return VHD_INVALID_ARGUMENT;
    }
    if (b > UINT64_MAX - a) {
        return VHD_OUT_OF_RANGE;
    }
    *out = a + b;
    return VHD_OK;
}

vhd_status vhd_checked_mul_u64(uint64_t a, uint64_t b, uint64_t *out)
{
    if (out == NULL) {
        return VHD_INVALID_ARGUMENT;
    }
    if (a != 0 && b > UINT64_MAX / a) {
        return VHD_OUT_OF_RANGE;
    }
    *out = a * b;
    return VHD_OK;
}

vhd_status vhd_ceil_div_u64(uint64_t a, uint64_t b, uint64_t *out)
{
    if (out == NULL || b == 0) {
        return VHD_INVALID_ARGUMENT;
    }
    /* If there is a remainder then b > 1, so the quotient can be incremented. */
    *out = a / b + (uint64_t)(a % b != 0);
    return VHD_OK;
}

vhd_status vhd_round_up_u64(uint64_t value, uint64_t alignment, uint64_t *out)
{
    uint64_t remainder;
    if (out == NULL || alignment == 0) {
        return VHD_INVALID_ARGUMENT;
    }
    remainder = value % alignment;
    return vhd_checked_add_u64(value, remainder == 0 ? 0 : alignment - remainder,
                               out);
}

vhd_status vhd_calc_bat_size(uint32_t entries, vhd_bat_size *out)
{
    vhd_bat_size value;
    vhd_status status;
    if (out == NULL) {
        return VHD_INVALID_ARGUMENT;
    }
    /* Widen before multiplying. UINT32_MAX * 4 and rounding fit in uint64_t. */
    value.raw_bytes = (uint64_t)entries * 4;
    status = vhd_round_up_u64(value.raw_bytes, VHD_SECTOR_SIZE, &value.stored_bytes);
    if (status != VHD_OK) {
        return status;
    }
    *out = value;
    return VHD_OK;
}

vhd_status vhd_calc_block_size(uint32_t data_bytes, vhd_block_size *out)
{
    vhd_block_size value;
    vhd_status status;
    if (out == NULL) {
        return VHD_INVALID_ARGUMENT;
    }
    if (data_bytes < VHD_SECTOR_SIZE || data_bytes % VHD_SECTOR_SIZE != 0) {
        return VHD_INVALID_METADATA;
    }
    value.sectors = data_bytes / VHD_SECTOR_SIZE;
    if ((value.sectors & (value.sectors - 1)) != 0) {
        return VHD_INVALID_METADATA;
    }
    status = vhd_ceil_div_u64(value.sectors, 8, &value.bitmap_raw_bytes);
    if (status != VHD_OK) {
        return status;
    }
    status = vhd_round_up_u64(value.bitmap_raw_bytes, VHD_SECTOR_SIZE,
                              &value.bitmap_stored_bytes);
    if (status != VHD_OK) {
        return status;
    }
    status = vhd_checked_add_u64(value.bitmap_stored_bytes, data_bytes,
                                 &value.extent_bytes);
    if (status != VHD_OK) {
        return status;
    }
    *out = value;
    return VHD_OK;
}

vhd_status vhd_calc_required_bat_entries(uint64_t virtual_bytes,
                                       uint32_t block_data_bytes, uint64_t *out)
{
    vhd_block_size block;
    vhd_status status;
    if (out == NULL) {
        return VHD_INVALID_ARGUMENT;
    }
    status = vhd_calc_block_size(block_data_bytes, &block);
    if (status != VHD_OK) {
        return status;
    }
    return vhd_ceil_div_u64(virtual_bytes, block_data_bytes, out);
}
