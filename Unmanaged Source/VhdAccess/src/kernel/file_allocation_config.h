#ifndef VHD_KERNEL_FILE_ALLOCATION_CONFIG_H
#define VHD_KERNEL_FILE_ALLOCATION_CONFIG_H
#ifndef VHD_KERNEL_AUTOMATIC_HOST_RECLAIM
#define VHD_KERNEL_AUTOMATIC_HOST_RECLAIM 0
#endif
/* Explicit development profile; never selected by an ordinary open. */
#ifndef VHD_KERNEL_NTFS_ALLOCATION_RELEASE
#define VHD_KERNEL_NTFS_ALLOCATION_RELEASE 0
#endif
#if VHD_KERNEL_NTFS_ALLOCATION_RELEASE != 0 && VHD_KERNEL_NTFS_ALLOCATION_RELEASE != 1
#error VHD_KERNEL_NTFS_ALLOCATION_RELEASE must be 0 or 1
#endif
#if VHD_KERNEL_NTFS_ALLOCATION_RELEASE
#if !defined(VHD_KERNEL_TAIL_MAINTENANCE) || !defined(VHD_KERNEL_TAIL_QUALIFICATION)
#error NTFS allocation release requires tail maintenance and qualification
#elif VHD_KERNEL_TAIL_MAINTENANCE != 1 || VHD_KERNEL_TAIL_QUALIFICATION != 1
#error NTFS allocation release requires tail maintenance and qualification
#endif
#endif

/* Separate development profile for ordinary writable CREATE. */
#ifndef VHD_KERNEL_ORDINARY_NTFS_TAIL
#define VHD_KERNEL_ORDINARY_NTFS_TAIL 0
#endif
#if VHD_KERNEL_ORDINARY_NTFS_TAIL != 0 && VHD_KERNEL_ORDINARY_NTFS_TAIL != 1
#error VHD_KERNEL_ORDINARY_NTFS_TAIL must be 0 or 1
#endif
#if VHD_KERNEL_ORDINARY_NTFS_TAIL
#if !defined(VHD_KERNEL_TAIL_MAINTENANCE) || VHD_KERNEL_TAIL_MAINTENANCE != 1
#error Ordinary NTFS tail reclamation requires tail maintenance
#endif
#if (defined(VHD_KERNEL_TAIL_QUALIFICATION) && VHD_KERNEL_TAIL_QUALIFICATION != 0) || \
    VHD_KERNEL_NTFS_ALLOCATION_RELEASE || \
    (defined(VHD_DYNAMIC_IMAGE_ZERO_AWARE_FILE_WRITE) && VHD_DYNAMIC_IMAGE_ZERO_AWARE_FILE_WRITE != 0)
#error Ordinary NTFS tail reclamation conflicts with private qualification, private allocation release and zero-aware WRITE
#endif
#endif

#ifndef VHD_KERNEL_DEFERRED_ORDINARY_NTFS_TAIL
#define VHD_KERNEL_DEFERRED_ORDINARY_NTFS_TAIL 0
#endif
#if VHD_KERNEL_DEFERRED_ORDINARY_NTFS_TAIL != 0 && VHD_KERNEL_DEFERRED_ORDINARY_NTFS_TAIL != 1
#error VHD_KERNEL_DEFERRED_ORDINARY_NTFS_TAIL must be 0 or 1
#endif
#if VHD_KERNEL_DEFERRED_ORDINARY_NTFS_TAIL && !VHD_KERNEL_ORDINARY_NTFS_TAIL
#error Deferred ordinary NTFS tail reclamation requires the ordinary NTFS tail profile
#endif

/* Separate experimental composition of ordinary WRITE and deferred tail maintenance. */
#ifndef VHD_KERNEL_ZERO_AWARE_ORDINARY_NTFS_WRITE
#define VHD_KERNEL_ZERO_AWARE_ORDINARY_NTFS_WRITE 0
#endif
#if VHD_KERNEL_ZERO_AWARE_ORDINARY_NTFS_WRITE != 0 && VHD_KERNEL_ZERO_AWARE_ORDINARY_NTFS_WRITE != 1
#error VHD_KERNEL_ZERO_AWARE_ORDINARY_NTFS_WRITE must be 0 or 1
#endif
#if VHD_KERNEL_ZERO_AWARE_ORDINARY_NTFS_WRITE && !VHD_KERNEL_DEFERRED_ORDINARY_NTFS_TAIL
#error Zero-aware ordinary NTFS WRITE requires the deferred ordinary NTFS tail profile
#endif

/* Separate experimental extension of the ordinary logical ZERO route. */
#ifndef VHD_KERNEL_MOUNTED_DISCARD
#define VHD_KERNEL_MOUNTED_DISCARD 0
#endif
#if VHD_KERNEL_MOUNTED_DISCARD != 0 && VHD_KERNEL_MOUNTED_DISCARD != 1
#error VHD_KERNEL_MOUNTED_DISCARD must be 0 or 1
#endif
#if VHD_KERNEL_MOUNTED_DISCARD && !VHD_KERNEL_DEFERRED_ORDINARY_NTFS_TAIL
#error Mounted discard requires the deferred ordinary NTFS tail profile
#endif
#define VHD_KERNEL_DEFERRED_MAINTENANCE \
    (VHD_KERNEL_DEFERRED_ORDINARY_NTFS_TAIL || VHD_KERNEL_AUTOMATIC_HOST_RECLAIM)
#endif
