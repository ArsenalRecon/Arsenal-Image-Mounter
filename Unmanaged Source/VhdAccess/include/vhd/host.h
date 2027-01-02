#ifndef VHD_HOST_H
#define VHD_HOST_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Explicit host allocation; no common-library heap or OS dependency.
 * allocate returns a unique writable block of at least size bytes, aligned for
 * max_align_t, or NULL. Contents need not be initialized. deallocate releases
 * exactly that block and cannot fail. Callbacks are synchronous, do not throw
 * or reenter the reader, and retain no temporary arguments. The copied callback
 * descriptor and its context must remain usable until the reader is closed.
 */
typedef struct vhd_allocator {
    void *context;
    void *(*allocate)(void *context, size_t size);
    void (*deallocate)(void *context, void *allocation);
} vhd_allocator;

#ifdef __cplusplus
}
#endif

#endif
