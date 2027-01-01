#ifndef VHD_STORAGE_KERNEL_H
#define VHD_STORAGE_KERNEL_H
#include <ntifs.h>
#include "vhd/storage.h"
#include "file_allocation_config.h"

/* An unsupported information class may have a documented alternative.
 * I/O, authorization and malformed-response failures remain failures. */
static inline BOOLEAN vhd_kernel_metadata_unsupported(NTSTATUS status)
{
    return status == STATUS_INVALID_INFO_CLASS || status == STATUS_INVALID_DEVICE_REQUEST ||
        status == STATUS_INVALID_PARAMETER || status == STATUS_NOT_IMPLEMENTED || status == STATUS_NOT_SUPPORTED;
}

#define VHD_POOL_TAG 'rAhV'
/* Maximum individual engine/lower transfer, not an external read/write IRP. */
#define VHD_MAX_REQUEST (1024u * 1024u)

typedef struct vhd_kernel_storage {
    vhd_storage storage;
    HANDLE handle;
    PFILE_OBJECT object;
    NTSTATUS last_status;
    NTSTATUS *error_sink; /* Optional resolver-owned last native I/O status. */
    uint64_t write_limit; /* Captured/current confirmed EOF; no holes permitted. */
    uint64_t append_ceiling; /* Zero for fixed/read-only; explicit sparse target only. */
    uint64_t allocation_size; /* Last checked filesystem observation, not EOF savings. */
    NTSTATUS shrink_failure; /* Sticky native failure for the opt-in profile. */
    BOOLEAN exclusive_ntfs, shrink_enabled, allocation_valid, release_allocation;
    NTSTATUS remote_failure; /* Retained first failed remote I/O. */
    BOOLEAN remote;
    BOOLEAN plain_file; /* Complete open-time observations on a plain backing file. */
#if VHD_KERNEL_AUTOMATIC_HOST_RECLAIM
    BOOLEAN automatic_reclaim;
#endif
} vhd_kernel_storage;

/* Synchronous CREATE context only: preserve the current caller/impersonation
 * context, force ACL checks, request read-only access and exclude write/delete
 * sharing. Never call this in the system worker on behalf of a user. */
NTSTATUS vhd_kernel_storage_open(vhd_kernel_storage *, PUNICODE_STRING, ULONG share_access);
/* Resolver-only component acquisition. Root is a held directory; a directory
 * requests attributes/synchronization only and also denies write/delete share. */
NTSTATUS vhd_kernel_storage_open_at(vhd_kernel_storage *, HANDLE root,
    PUNICODE_STRING component, ULONG share_access, BOOLEAN directory);
/* Read-only SMB ancestor/directory acquisition on the originating CREATE thread. */
NTSTATUS vhd_kernel_storage_open_remote_at(vhd_kernel_storage *, HANDLE root,
    PUNICODE_STRING component, BOOLEAN directory);
/* Explicit writable profile only: caller-context ACL check, read/write data,
 * exclusive sharing, buffered byte I/O, HOST flush, no resize capability. */
NTSTATUS vhd_kernel_storage_open_write_at(vhd_kernel_storage *, HANDLE root,
    PUNICODE_STRING component);
/* Optional caller-context selection before writer admission, on the already
 * acquired ordinary exclusive handle. Rejection leaves its descriptor and
 * status intact. The caller must supply the recovery policy for any later trim. */
BOOLEAN vhd_kernel_storage_enable_ordinary_tail(vhd_kernel_storage *, uint64_t max_virtual_size);
#if VHD_KERNEL_AUTOMATIC_HOST_RECLAIM
/* Install the descriptor before writer admission, while length mutation
 * remains disabled. Undo only if no writer admitted this descriptor. */
BOOLEAN vhd_kernel_storage_prepare_host_reclaim(vhd_kernel_storage *);
void vhd_kernel_storage_cancel_host_reclaim(vhd_kernel_storage *);
#endif
#if VHD_KERNEL_DEFERRED_ORDINARY_NTFS_TAIL || VHD_KERNEL_AUTOMATIC_HOST_RECLAIM
/* On the serialized worker with the original file and object still held.
 * Success with eligible=FALSE excludes this pass. Failure leaves eligibility
 * unknown and confers no mutation authority. */
NTSTATUS vhd_kernel_storage_check_deferred_tail(vhd_kernel_storage *, BOOLEAN *eligible);
#endif
#define VHD_KERNEL_STORAGE_QUALIFIED_SHRINK_V1 1u
#define VHD_KERNEL_STORAGE_QUALIFIED_ALLOCATION_V2 2u
/* Separate opt-in opener on a zero-initialized empty slot, before writer
 * admission/descriptor capture. Requires
 * owner qualification of the actual local fixed NTFS HOST shrink contract;
 * the acknowledgement is not proof of runtime qualification. Reuses the same
 * caller-context ACL/exclusive/reparse/mapping checks, admits only standalone
 * type 3 with Saved State 0 and bounded existing DR metadata admission.
 * set_length only shortens, verifies EOF before updating write_limit, preserves
 * the append ceiling and freezes further I/O after uncertain mutation. The
 * caller owns protected-range/footer ordering; no compaction is invoked here.
 * Existing openers and all AWEAlloc descriptors remain nonresizable. */
/* V2 additionally requests allocation at the confirmed shortened EOF on the
 * same handle, only when the checked allocation exceeds that EOF. It requires
 * the separate build opt-in and plain (non-sparse/non-compressed) NTFS files.
 * Both native mutations must satisfy the retained-prefix contract, including
 * failures. An unchanged allocation observation is not a physical saving. */
NTSTATUS vhd_kernel_storage_open_dynamic_shrink_at(vhd_kernel_storage *, HANDLE root,
    PUNICODE_STRING component, uint64_t max_virtual_size, uint32_t qualified_shrink);
void vhd_kernel_storage_close(vhd_kernel_storage *);
NTSTATUS vhd_kernel_status(vhd_status, const vhd_kernel_storage *);
void *vhd_kernel_allocate(void *, size_t);
void vhd_kernel_deallocate(void *, void *);
#endif
