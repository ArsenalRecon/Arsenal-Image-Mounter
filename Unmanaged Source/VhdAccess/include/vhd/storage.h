#ifndef VHD_STORAGE_H
#define VHD_STORAGE_H

#include <stdint.h>
#include "vhd/status.h"

#ifdef __cplusplus
extern "C" {
#endif

#define VHD_STORAGE_ABI_VERSION 1u
#define VHD_STORAGE_WRITABLE 0x01u
#define VHD_STORAGE_RESIZABLE 0x02u
#define VHD_STORAGE_FLUSHABLE 0x04u

typedef enum vhd_flush_scope {
    VHD_FLUSH_NONE = 0,
    VHD_FLUSH_VOLATILE, /* Ordering only; memory is lost with the process. */
    VHD_FLUSH_HOST      /* Host flush API; no atomic-write guarantee. */
} vhd_flush_scope;

/*
 * Borrowed, synchronous, byte-aligned storage. Serialize all uses of a context,
 * including wrapper controls and close. Descriptors must not change while in
 * use; owners and buffers outlive callbacks. No callback may retain a buffer.
 *
 * Use the functions below, not callbacks directly. A read at EOF returns OK/0;
 * short reads/writes report their exact prefix. Errors may report a prefix and
 * may have additional storage side effects. Neither growth nor a failed
 * operation promises initialization, rollback, or durability. See
 * docs/storage-abstraction.md for the complete contract.
 */
typedef struct vhd_storage {
    uint32_t struct_size;
    uint32_t abi_version;
    uint32_t flags;
    vhd_flush_scope flush_scope;
    size_t max_transfer; /* Maximum bytes per callback; must be nonzero. */
    void *context;
    vhd_io_result (*read_at)(void *, uint64_t, void *, size_t);
    vhd_io_result (*write_at)(void *, uint64_t, const void *, size_t);
    vhd_status (*flush)(void *);
    vhd_status (*get_length)(void *, uint64_t *);
    vhd_status (*set_length)(void *, uint64_t);
} vhd_storage;

vhd_status vhd_storage_validate(const vhd_storage *storage);
vhd_io_result vhd_storage_read_at(const vhd_storage *, uint64_t, void *, size_t);
vhd_io_result vhd_storage_write_at(const vhd_storage *, uint64_t,
                                   const void *, size_t);
vhd_status vhd_storage_flush(const vhd_storage *storage);
vhd_status vhd_storage_get_length(const vhd_storage *, uint64_t *length);
vhd_status vhd_storage_set_length(const vhd_storage *, uint64_t length);

/* Split at max_transfer, continue successful short transfers, stop on error.
 * A zero-progress read becomes END_OF_FILE; a write becomes NO_PROGRESS.
 * transferred includes every reported prefix, including the failing callback.
 */
vhd_io_result vhd_storage_read_exact(const vhd_storage *, uint64_t, void *, size_t);
vhd_io_result vhd_storage_write_exact(const vhd_storage *, uint64_t,
                                      const void *, size_t);

#ifdef __cplusplus
}
#endif

#endif
