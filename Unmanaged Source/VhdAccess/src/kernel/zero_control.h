#ifndef VHD_ZERO_CONTROL_H
#define VHD_ZERO_CONTROL_H
/* Private, Windows-free adapter for FILE_ZERO_DATA_INFORMATION, not a new
 * format operation. No TRIM, reclamation or physical-offset forwarding. */
#include "fixed_image.h"
#include "dynamic_image.h"
#define VHD_ZERO_CONTROL_MAX_REQUEST VHD_FIXED_IMAGE_MAX_REQUEST
#define VHD_ZERO_CONTROL_SCRATCH 65536u
vhd_status vhd_zero_control_decode(const void *, size_t input_bytes,
    size_t output_bytes, size_t max_length, uint64_t *offset, size_t *length);
/* Exactly one admitted image is supplied. The owner serializes this call and
 * retains the backing inventory. transferred is INTERNAL logical progress;
 * the FSCTL has no output and must always complete with Information == 0. */
vhd_io_result vhd_zero_control_run(vhd_fixed_image *, vhd_dynamic_image *,
    const vhd_allocator *, uint64_t offset, size_t length);
#endif
