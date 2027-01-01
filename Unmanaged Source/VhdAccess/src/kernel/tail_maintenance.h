#ifndef VHD_KERNEL_TAIL_MAINTENANCE_H
#define VHD_KERNEL_TAIL_MAINTENANCE_H
#include "dynamic_image.h"
#include "vhd/compaction.h"
/* Private development build capability, never an automatic WRITE action. */
#ifndef VHD_KERNEL_TAIL_MAINTENANCE
#define VHD_KERNEL_TAIL_MAINTENANCE 0
#endif
#if VHD_KERNEL_TAIL_MAINTENANCE != 0 && VHD_KERNEL_TAIL_MAINTENANCE != 1
#error VHD_KERNEL_TAIL_MAINTENANCE must be 0 or 1
#endif
#define VHD_TAIL_MAX_BAT_ENTRIES 262144u
#define VHD_TAIL_MAX_ACTIVE_EXTENTS 256u
#define VHD_TAIL_MAX_RECOVERY_RANGES 8u
/* Windows-free implementation behind the native exclusive-file owner. The
 * caller excludes EVERY writer/binding/backing user for this entire call. No
 * context or pin escapes; existing compaction borrowers are rejected. Recovery
 * must be explicitly affirmed; never infer that retired bytes are disposable.
 * Admission allocates one bounded P8 arena, execution never allocates. */
vhd_compaction_result vhd_tail_maintenance_trim(vhd_dynamic_image *, const vhd_allocator *,
    vhd_compaction_recovery, const vhd_compaction_range *, size_t);
/* Serialized private type-3 VOLATILE writer with an owned resize callback. */
vhd_status vhd_ram_compact_image(vhd_dynamic_image *, const vhd_allocator *);
#if VHD_KERNEL_AUTOMATIC_HOST_RECLAIM
#define VHD_HOST_RECLAIM_MAX_BAT 2097152u
#define VHD_HOST_RECLAIM_MAX_EXTENTS 1048576u
/* One relocation and one verified tail reduction on the retained HOST object. */
vhd_compaction_result vhd_host_compact_image(vhd_dynamic_image *, const vhd_allocator *);
#endif
#endif
