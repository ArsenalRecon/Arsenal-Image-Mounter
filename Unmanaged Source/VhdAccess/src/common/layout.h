#ifndef VHD_COMMON_LAYOUT_H
#define VHD_COMMON_LAYOUT_H

#include <stdint.h>
#include "vhd/status.h"

#ifdef __cplusplus
extern "C" {
#endif

#define VHD_SECTOR_SIZE 512u

/* Arithmetic only: no allocation, media access or image admission policy.
 * All outputs remain unchanged on failure. NULL outputs and zero divisors or
 * alignments are INVALID_ARGUMENT; unrepresentable results are OUT_OF_RANGE.
 */
vhd_status vhd_checked_add_u64(uint64_t, uint64_t, uint64_t *);
vhd_status vhd_checked_mul_u64(uint64_t, uint64_t, uint64_t *);
vhd_status vhd_ceil_div_u64(uint64_t, uint64_t, uint64_t *);
vhd_status vhd_round_up_u64(uint64_t value, uint64_t alignment, uint64_t *);

typedef struct vhd_bat_size {
    uint64_t raw_bytes;
    uint64_t stored_bytes;
} vhd_bat_size;

typedef struct vhd_block_size {
    uint64_t sectors;
    uint64_t bitmap_raw_bytes;
    uint64_t bitmap_stored_bytes;
    uint64_t extent_bytes;
} vhd_block_size;

vhd_status vhd_calc_bat_size(uint32_t entries, vhd_bat_size *);

/* Reject a block size that is not a power-of-two count of 512-byte sectors
 * with INVALID_METADATA. No product-specific resource ceiling is imposed.
 */
vhd_status vhd_calc_block_size(uint32_t data_bytes, vhd_block_size *);

/* Mathematical coverage only, including zero and partial final blocks.
 * Does not approve virtual size alignment, BAT capacity or a disk-size limit.
 * The 64-bit result must be checked before storing in the 32-bit header field.
 */
vhd_status vhd_calc_required_bat_entries(uint64_t virtual_bytes,
                                       uint32_t block_data_bytes, uint64_t *);

#ifdef __cplusplus
}
#endif

#endif
