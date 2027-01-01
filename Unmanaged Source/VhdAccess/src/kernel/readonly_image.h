#ifndef VHD_KERNEL_READONLY_IMAGE_H
#define VHD_KERNEL_READONLY_IMAGE_H

/* Private Windows-free bridge. Admission and mapping stay in the common engine.
 * The adapter owns stable read-only storage and serializes every use. */
#include "vhd/vhd.h"
#include "vhd/dynamic.h"
#include "image_limits.h"

typedef struct vhd_ro_image {
    vhd_fixed_reader *fixed;
    vhd_dynamic_reader *dynamic;
    vhd_fixed_info info;
} vhd_ro_image;

vhd_status vhd_ro_image_open(vhd_ro_image *, const vhd_storage *,
                              const vhd_allocator *, uint64_t max_virtual_size);
vhd_io_result vhd_ro_image_read(vhd_ro_image *, uint64_t, void *, size_t);
void vhd_ro_image_close(vhd_ro_image *);

#endif
