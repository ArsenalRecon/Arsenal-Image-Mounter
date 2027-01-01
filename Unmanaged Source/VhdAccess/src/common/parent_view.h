#ifndef VHD_COMMON_PARENT_VIEW_H
#define VHD_COMMON_PARENT_VIEW_H
#include "vhd/differencing.h"

/* Private representation: stored only in admitted fixed/dynamic sessions. */
typedef enum parent_kind { PARENT_FIXED = 2, PARENT_DYNAMIC = 3 } parent_kind;
struct vhd_parent_view {
    parent_kind kind;
    union {
        const vhd_fixed_reader *fixed;
        vhd_dynamic_reader *dynamic;
    } reader;
    const vhd_storage *storage;
    size_t committed_bytes;
};
vhd_io_result vhd_parent_read(const vhd_parent_view *, uint64_t, void *, size_t);
#endif
