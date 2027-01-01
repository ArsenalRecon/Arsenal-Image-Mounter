#ifndef VHD_DYNAMIC_H
#define VHD_DYNAMIC_H

#include "vhd/vhd.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct vhd_dynamic_reader vhd_dynamic_reader;

typedef struct vhd_dynamic_options {
    uint64_t max_virtual_size;   /* Required byte budget; zero admits no image. */
    uint32_t max_block_size;     /* Required byte budget, also capped at 4 MiB. */
    uint32_t max_bat_entries;    /* Required iteration/allocation budget. */
    uint32_t max_allocated_extents; /* Zero permits only absent blocks. */
    size_t max_metadata_bytes;  /* Peak requested host bytes, including scratch. */
    vhd_allocator allocator;
} vhd_dynamic_options;

typedef enum vhd_dynamic_check {
    VHD_DYNAMIC_CHECK_NONE = 0,
    VHD_DYNAMIC_CHECK_ARGUMENT,
    VHD_DYNAMIC_CHECK_STORAGE,
    VHD_DYNAMIC_CHECK_LENGTH,
    VHD_DYNAMIC_CHECK_FOOTERS,
    VHD_DYNAMIC_CHECK_RECOVERY,
    VHD_DYNAMIC_CHECK_DISAGREEMENT,
    VHD_DYNAMIC_CHECK_TYPE,
    VHD_DYNAMIC_CHECK_FOOTER_FIELDS,
    VHD_DYNAMIC_CHECK_CAPACITY,
    VHD_DYNAMIC_CHECK_HEADER,
    VHD_DYNAMIC_CHECK_SENTINEL,
    VHD_DYNAMIC_CHECK_PARENT_FIELDS,
    VHD_DYNAMIC_CHECK_BLOCK_SIZE,
    VHD_DYNAMIC_CHECK_BAT_COVERAGE,
    VHD_DYNAMIC_CHECK_METADATA_EXTENTS,
    VHD_DYNAMIC_CHECK_BAT,
    VHD_DYNAMIC_CHECK_BLOCK_EXTENTS,
    VHD_DYNAMIC_CHECK_RESOURCE_LIMIT,
    VHD_DYNAMIC_CHECK_ALLOCATION
} vhd_dynamic_check;

typedef struct vhd_dynamic_open_result {
    vhd_status status;
    vhd_dynamic_check check;
} vhd_dynamic_open_result;

typedef struct vhd_dynamic_info {
    /* Same informational footer representation as fixed info. This does not
     * mean a fixed reader is involved; footer.virtual_size is logical capacity. */
    vhd_fixed_info footer;
    uint64_t table_offset;
    uint32_t block_size;
    uint32_t bat_entries;
    uint32_t allocated_extents;
} vhd_dynamic_info;

/* Approved DR01-DR16 only. Borrow stable storage and allocator context through
 * close; owner serializes operations and prevents outside changes/reentrancy.
 * Buffers and outputs must not overlap storage, reader or one another.
 * Open publishes output only on success. No write/flush/resize/storage-close,
 * parent discovery, footer repair or recovery. See docs/dynamic-reader.md.
 * Resource budgets count requested allocations (not host allocator overhead).
 */
vhd_dynamic_open_result vhd_dynamic_reader_open(const vhd_storage *,
    const vhd_dynamic_options *, vhd_dynamic_reader **output);
/* No allocation or I/O; unchanged output on argument failure. */
vhd_status vhd_dynamic_reader_get_info(const vhd_dynamic_reader *, vhd_dynamic_info *);
/* Fixed-reader EOF/initialized-prefix semantics. Uses session bitmap scratch;
 * even reads must be serialized. Failed bitmap acquisition supplies no bytes
 * from that bitmap region. Clear bits supply zeros without payload reads. */
vhd_io_result vhd_dynamic_reader_read_at(vhd_dynamic_reader *, uint64_t offset,
                                        void *buffer, size_t length);
/* Free owned metadata only, set *reader to NULL; NULL *reader is harmless. */
vhd_status vhd_dynamic_reader_close(vhd_dynamic_reader **reader);

#ifdef __cplusplus
}
#endif
#endif
