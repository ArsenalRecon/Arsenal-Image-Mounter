#ifndef VHD_COMMON_CHAIN_READ_DETAIL_H
#define VHD_COMMON_CHAIN_READ_DETAIL_H
#include "vhd/chain.h"
/* Private optional observation for a borrowing sparse writer. No retained state,
 * extra I/O or new public CH semantics. Base reads are logical aggregate ranges;
 * overlay reads identify the checked physical callback and its initialized prefix. */
typedef struct vhd_chain_read_detail {
    size_t member_index;
    uint64_t offset;
    size_t length;
    vhd_io_result result;
    int logical_base, bitmap;
} vhd_chain_read_detail;
vhd_io_result vhd_chain_read_observed(vhd_chain_reader *, uint64_t, void *, size_t,
                                    vhd_chain_read_detail *);
#endif
