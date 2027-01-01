#ifndef VHD_WRITABLE_KERNEL_H
#define VHD_WRITABLE_KERNEL_H
#include "chain_kernel.h"
#include "fixed_image.h"
#include "dynamic_image.h"
#include "differencing_image.h"
#include "zero_control.h"
#include "tail_qualification.h"

/* The ordinary build accepts large logical ZERO ranges. Keep the historical
 * experimental selections, including the separately enabled C2 composition. */
#define VHD_KERNEL_EXTENDED_ZERO (VHD_KERNEL_MOUNTED_DISCARD || \
    (!VHD_KERNEL_TAIL_MAINTENANCE && !VHD_DYNAMIC_IMAGE_ZERO_AWARE_FILE_WRITE))
#define VHD_KERNEL_PRIVATE_RAM_RECLAIM (VHD_KERNEL_EXTENDED_ZERO && !VHD_KERNEL_MOUNTED_DISCARD)

typedef struct vhd_kernel_writable vhd_kernel_writable;
NTSTATUS vhd_kernel_writable_open(vhd_kernel_storage *, PUNICODE_STRING,
    uint64_t limit, BOOLEAN explicit_writable, PKTHREAD worker,
    vhd_kernel_writable **, vhd_fixed_info *);
/* Dormant private profile, caller-context acquisition only, on an empty leaf.
 * worker is the existing retained device-worker thread, not a new thread. Its
 * owner must keep it alive through writable close and serialize all I/O/close.
 * No CREATE/IOCTL route selects this profile. Not runtime qualification. */
NTSTATUS vhd_kernel_writable_open_tail(vhd_kernel_storage *, PUNICODE_STRING,
    uint64_t limit, PKTHREAD worker, vhd_kernel_writable **, vhd_fixed_info *);
typedef struct vhd_kernel_tail_result {
    vhd_compaction_result engine;
    uint64_t eof_before, eof_after, allocation_before, allocation_after;
    uint64_t allocation_reduced_bytes;
    uint32_t eof_after_valid, allocation_before_valid, allocation_after_valid;
} vhd_kernel_tail_result;
/* Only the bound PASSIVE_LEVEL worker, while retaining normal rundown
 * ownership and excluding all I/O/close. Explicit recovery affirmation required.
 * No guest progress, retry, repair, relocation or automatic invocation. */
NTSTATUS vhd_kernel_writable_trim_tail(vhd_kernel_writable *, vhd_compaction_recovery,
    const vhd_compaction_range *, size_t, vhd_kernel_tail_result *);
#if VHD_KERNEL_TAIL_QUALIFICATION
/* CREATE-context fixture admission, before publishing any user owning handle. */
NTSTATUS vhd_kernel_writable_tail_fixture(vhd_kernel_writable *, const uint8_t [16]);
BOOLEAN vhd_kernel_writable_tail_healthy(vhd_kernel_writable *);
/* Bound worker only. Valid transport returns a fully initialized envelope even
 * when operation_status fails; no guest progress is manufactured. */
void vhd_kernel_writable_tail_qualification(vhd_kernel_writable *, const uint8_t [16],
    const vhd_tq_request *, vhd_tq_response *);
#endif
NTSTATUS vhd_kernel_writable_open_ram(vhd_kernel_storage *, uint64_t limit, uint64_t physical_limit,
    vhd_kernel_chain **source_owner, const vhd_ro_member *, const vhd_ro_chain_host *,
    vhd_kernel_writable **, vhd_fixed_info *);
BOOLEAN vhd_kernel_writable_sparse(const vhd_kernel_writable *);
vhd_io_result vhd_kernel_writable_read(vhd_kernel_writable *, uint64_t, void *, size_t);
/* Optional retirement result is true only for an admitted C1 chunk whose
 * committed retirement and final completion barrier both succeeded. */
vhd_io_result vhd_kernel_writable_write(vhd_kernel_writable *, uint64_t, const void *, size_t,
                                       BOOLEAN *mapping_retired);
vhd_io_result vhd_kernel_writable_zero(vhd_kernel_writable *, uint64_t, size_t,
                                      BOOLEAN *mapping_removed);
#if VHD_KERNEL_EXTENDED_ZERO
/* Admitted standalone VHD block size, or zero. The historical C2 profile
 * returns its qualified 1 MiB grid and never admits RAM. */
size_t vhd_kernel_writable_mounted_discard(const vhd_kernel_writable *);
#endif
#if VHD_KERNEL_ORDINARY_NTFS_TAIL
/* Only after a successful ZERO that reports a removed mapping, at the
 * request's cancellation boundary and on the retained device worker. */
NTSTATUS vhd_kernel_writable_trim_after_zero(vhd_kernel_writable *);
#endif
#if VHD_KERNEL_AUTOMATIC_HOST_RECLAIM
/* The initialized zero-aware WRITE route is independent of the maintenance
 * setting. The IRP owner uses this predicate to supply stable chunk bytes. */
BOOLEAN vhd_kernel_writable_initialized_host(const vhd_kernel_writable *);
BOOLEAN vhd_kernel_writable_host_reclaim(const vhd_kernel_writable *);
#endif
#if VHD_KERNEL_DEFERRED_ORDINARY_NTFS_TAIL || VHD_KERNEL_AUTOMATIC_HOST_RECLAIM
typedef enum vhd_kernel_deferred_tail_outcome {
    VHD_KERNEL_DEFERRED_TAIL_NO_BENEFIT = 0,
    VHD_KERNEL_DEFERRED_TAIL_REDUCED,
    VHD_KERNEL_DEFERRED_TAIL_LIMIT,
    VHD_KERNEL_DEFERRED_TAIL_RETRYABLE,
    VHD_KERNEL_DEFERRED_TAIL_FAILED
} vhd_kernel_deferred_tail_outcome;
typedef struct vhd_kernel_deferred_tail_result {
    vhd_kernel_deferred_tail_outcome outcome;
    NTSTATUS status;
    vhd_compaction_check check;
    vhd_compaction_condition condition;
    BOOLEAN effect_attempted;
#if VHD_KERNEL_AUTOMATIC_HOST_RECLAIM
    BOOLEAN more_work;
    size_t moved;
#endif
    uint64_t eof_reduced_bytes, allocation_reduced_bytes;
} vhd_kernel_deferred_tail_result;
/* After an admitted ordinary retirement, on the bound worker with live rundown.
 * Only confirmed allocation decrease is REDUCED. An EOF reduction alone can
 * accompany NO_BENEFIT. RETRYABLE is reserved for a pre-effect arena allocation
 * failure. No retries happen inside this synchronous call. */
vhd_kernel_deferred_tail_result vhd_kernel_writable_deferred_tail(vhd_kernel_writable *);
#endif
NTSTATUS vhd_kernel_writable_flush(vhd_kernel_writable *);
NTSTATUS vhd_kernel_writable_status(vhd_kernel_writable *, vhd_status);
void vhd_kernel_writable_close(vhd_kernel_writable **);
#endif
