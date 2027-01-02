#ifndef VHD_DYNAMIC_IMAGE_H
#define VHD_DYNAMIC_IMAGE_H
/* Private Windows-free type-3 profile. The owner retains the actual exclusive
 * backing object/identity and serializes every call, including close. */
#include "vhd/sparse_writer.h"
#include "image_limits.h"
#include "file_allocation_config.h"
#include "readonly_chain.h"
/* Private development/qualification switch. Production remains ordinary WRITE
 * until the opt-in HOST file profile is owner-qualified. RAM/children and
 * resizable storage are excluded even when enabled. Not a public setting. */
#ifndef VHD_DYNAMIC_IMAGE_ZERO_AWARE_FILE_WRITE
#define VHD_DYNAMIC_IMAGE_ZERO_AWARE_FILE_WRITE 0
#endif
#if VHD_DYNAMIC_IMAGE_ZERO_AWARE_FILE_WRITE != 0 && VHD_DYNAMIC_IMAGE_ZERO_AWARE_FILE_WRITE != 1
#error VHD_DYNAMIC_IMAGE_ZERO_AWARE_FILE_WRITE must be 0 or 1
#endif
#define VHD_DYNAMIC_IMAGE_MAX_REQUEST (1024u * 1024u)
#define VHD_DYNAMIC_IMAGE_MAX_APPEND (16u * 1024u * 1024u)
#define VHD_DYNAMIC_IMAGE_MAX_PHYSICAL VHD_IMAGE_MAX_PHYSICAL
typedef struct vhd_dynamic_image {
    vhd_sparse_writer *writer;
    vhd_sparse_writer_binding binding;
    vhd_fixed_info info;
    uint32_t block_size; /* Validated sparse geometry of the retained writer. */
    uint32_t zero_aware_write; /* Immutable admitted WRITE selection. */
} vhd_dynamic_image;
vhd_status vhd_dynamic_image_open(vhd_dynamic_image *, const vhd_storage *,
    const vhd_allocator *, uint64_t, const void *identity, const void *domain);
/* For the ordinary exclusive NTFS owner. Uses the same staged publication and
 * preserves the virtual EOF. Lower I/O and physical append limits still apply. */
vhd_status vhd_dynamic_image_open_initialized_host(vhd_dynamic_image *, const vhd_storage *,
    const vhd_allocator *, uint64_t, const void *identity, const void *domain);
vhd_status vhd_dynamic_image_open_volatile(vhd_dynamic_image *, const vhd_storage *,
    const vhd_allocator *, uint64_t, const void *identity, const void *domain, uint64_t physical_limit);
/* Explicit private RAM owner, with a validated same-object resizable descriptor.
 * Zero-aware WRITE runs only within the image's complete allocation blocks. */
vhd_status vhd_dynamic_image_open_resizable_ram(vhd_dynamic_image *, const vhd_storage *,
    const vhd_allocator *, uint64_t, const void *identity, const void *domain, uint64_t physical_limit);
/* Private type-4 leaf. Borrow the retained ancestry and charge its complete
 * BAT and extent counts against the existing mapping limits. */
vhd_status vhd_dynamic_image_open_child(vhd_dynamic_image *, const vhd_storage *,
    const vhd_allocator *, uint64_t, const void *identity, const void *domain,
    const vhd_ro_ancestry *, vhd_flush_scope, uint64_t physical_limit);
vhd_io_result vhd_dynamic_image_write(vhd_dynamic_image *, uint64_t, const void *, size_t);
vhd_io_result vhd_dynamic_image_zero_in_block(vhd_dynamic_image *, uint64_t, size_t);
#if VHD_KERNEL_ZERO_AWARE_ORDINARY_NTFS_WRITE
/* The owner must already have admitted the exclusive ordinary NTFS tail
 * descriptor on its retained backing. A short final block uses ordinary WRITE. */
vhd_status vhd_dynamic_image_open_ordinary_tail(vhd_dynamic_image *, const vhd_storage *,
    const vhd_allocator *, uint64_t, const void *identity, const void *domain);
#endif
vhd_io_result vhd_dynamic_image_write_retiring(vhd_dynamic_image *, uint64_t, const void *,
                                              size_t, int *mapping_retired);
void vhd_dynamic_image_close(vhd_dynamic_image *);
#endif
