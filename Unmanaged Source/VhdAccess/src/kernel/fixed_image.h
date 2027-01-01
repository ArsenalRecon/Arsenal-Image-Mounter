#ifndef VHD_FIXED_IMAGE_H
#define VHD_FIXED_IMAGE_H
/* Private, Windows-free writable profile. The explicit Writable namespace
 * supplies owner authority/relationship acknowledgement; the host owns an
 * exclusive, stable backend and serializes every operation through close. */
#include "vhd/fixed_writer.h"

#define VHD_FIXED_IMAGE_MAX_REQUEST (1024u * 1024u)
typedef struct vhd_fixed_image {
    vhd_fixed_writer *writer;
    vhd_fixed_info info;
} vhd_fixed_image;

vhd_status vhd_fixed_image_open(vhd_fixed_image *, const vhd_storage *,
                              const vhd_allocator *, uint64_t max_virtual_size);
vhd_status vhd_fixed_image_open_volatile(vhd_fixed_image *, const vhd_storage *,
                              const vhd_allocator *, uint64_t max_virtual_size);
/* Adapter completion policy: nonempty data success must also pass a HOST
 * barrier. A flush error retains the confirmed data prefix and terminal state. */
vhd_io_result vhd_fixed_image_write(vhd_fixed_image *, uint64_t, const void *, size_t);
void vhd_fixed_image_close(vhd_fixed_image *);
#endif
