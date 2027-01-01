#ifndef VHD_DIFFERENCING_IMAGE_H
#define VHD_DIFFERENCING_IMAGE_H
/* Private Windows-free ownership bridge. Original CREATE caller acquires all
 * parents through the unchanged resolver host; every later call is serialized.
 * The target is borrowed, never closed/reopened. Only its common writer mutates. */
#include "readonly_chain.h"
#include "dynamic_image.h"
#define VHD_DIFFERENCING_IMAGE_BYTES VHD_IMAGE_CHAIN_BYTES
typedef struct vhd_differencing_image {
    vhd_dynamic_image target;
    vhd_ro_chain *parent;
    vhd_allocator underlying, allocator;
    size_t live, peak;
    int limit_hit;
} vhd_differencing_image;
vhd_status vhd_differencing_image_open(vhd_differencing_image *, const vhd_ro_member *,
    const vhd_ro_chain_host *, const vhd_allocator *, uint64_t, const void *domain);
/* Discovery keeps the protected source identity; only the mutable target uses
 * the per-instance RAM identity. Both bindings borrow the retained domain. */
vhd_status vhd_differencing_image_open_volatile(vhd_differencing_image *, const vhd_ro_member *,
    const vhd_ro_chain_host *, const vhd_allocator *, uint64_t, const void *domain,
    const void *target_identity, uint64_t physical_limit);
void vhd_differencing_image_close(vhd_differencing_image *);
#endif
