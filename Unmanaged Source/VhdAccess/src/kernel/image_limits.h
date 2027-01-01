#ifndef VHD_KERNEL_IMAGE_LIMITS_H
#define VHD_KERNEL_IMAGE_LIMITS_H
#include "../common/format.h"

/* Count fields retain their format widths. Actual checked metadata-byte
 * budgets, not an unrelated entry count, bound allocation before it occurs.
 * A standard 2040-GiB / 512-KiB BAT is 16 MiB; its all-mapped inventory is
 * another 32 MiB (DR) or 64 MiB (DF). Empty images retain only their real BAT. */
#define VHD_IMAGE_MAX_BAT_ENTRIES UINT32_MAX
#define VHD_IMAGE_MAX_EXTENTS UINT32_MAX
#define VHD_IMAGE_READER_BYTES (64u * 1024u * 1024u)
#define VHD_IMAGE_WRITER_BYTES (128u * 1024u * 1024u)
#define VHD_IMAGE_CHAIN_BYTES (256u * 1024u * 1024u)
/* A BAT start sector cannot use the all-ones sentinel. The last sector may
 * hold the footer. This is a physical-addressability bound, not a RAM grant. */
#define VHD_IMAGE_MAX_PHYSICAL (UINT64_C(0xffffffff) * 512)
#endif
