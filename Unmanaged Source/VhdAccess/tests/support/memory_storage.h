#ifndef VHD_TEST_MEMORY_STORAGE_H
#define VHD_TEST_MEMORY_STORAGE_H

#include "vhd/storage.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Test-only owner: initialize once, never copy/move while live, then destroy.
 * data is available for assertions, but must not alias an I/O buffer.
 * limit bounds allocation; newly exposed bytes are zero in this backend only.
 */
typedef struct vhd_memory_storage {
    vhd_storage storage;
    unsigned char *data;
    size_t length;
    size_t capacity;
    size_t limit;
} vhd_memory_storage;

vhd_status vhd_memory_storage_init(vhd_memory_storage *, size_t limit);
void vhd_memory_storage_destroy(vhd_memory_storage *);

#ifdef __cplusplus
}
#endif

#endif
