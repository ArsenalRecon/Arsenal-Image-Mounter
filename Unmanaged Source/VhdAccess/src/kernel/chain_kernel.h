#ifndef VHD_CHAIN_KERNEL_H
#define VHD_CHAIN_KERNEL_H
#include "storage_kernel.h"
#include "readonly_chain.h"
#include "tail_maintenance.h"

typedef struct vhd_kernel_chain vhd_kernel_chain;
#define VHD_KERNEL_MAX_DIRECTORIES 32u
#define VHD_KERNEL_CHAIN_HOST_BYTES (60u * 1024u)
NTSTATUS vhd_kernel_chain_open(vhd_kernel_storage *leaf, PUNICODE_STRING name,
    ULONG share_access, uint64_t limit, vhd_kernel_chain **owner, vhd_fixed_info *info);
/* Local probe or anchored UNC read-only open in the original CREATE context. */
NTSTATUS vhd_kernel_open_readonly(vhd_kernel_storage *, PUNICODE_STRING, ULONG, uint64_t,
    vhd_kernel_chain **, vhd_ro_image *);
/* Caller-context authoritative exclusive leaf open. Reuse the same anchored
 * parent host/intern inventory, but never perform the read-only close/reopen. */
NTSTATUS vhd_kernel_chain_acquire_write(vhd_kernel_storage *, PUNICODE_STRING,
    vhd_kernel_chain **, vhd_ro_member *, vhd_ro_chain_host *);
/* Same anchored, single-acquisition ownership; explicitly choose shrink before
 * any engine captures the descriptor. No upgrade/reopen of a live writer. */
NTSTATUS vhd_kernel_chain_acquire_tail(vhd_kernel_storage *, PUNICODE_STRING, uint64_t,
    vhd_kernel_chain **, vhd_ro_member *, vhd_ro_chain_host *);
/* Own one caller-authorized, read-only template and its anchor at stable
 * addresses. The RAM leaf is borrowed; member initially describes the source.
 * After copying, replace only member.storage with the RAM storage descriptor. */
NTSTATUS vhd_kernel_chain_acquire_source(vhd_kernel_storage *ram_leaf, PUNICODE_STRING,
    vhd_kernel_chain **, vhd_kernel_storage **source, vhd_ro_member *, vhd_ro_chain_host *);
NTSTATUS vhd_kernel_chain_bind_read(vhd_kernel_chain *, const vhd_ro_member *,
    uint64_t limit, vhd_fixed_info *);
void vhd_kernel_chain_reset(vhd_kernel_chain *);
vhd_io_result vhd_kernel_chain_read(vhd_kernel_chain *, uint64_t, void *, size_t);
NTSTATUS vhd_kernel_chain_status(vhd_kernel_chain *, vhd_status);
void vhd_kernel_chain_close(vhd_kernel_chain **);
#endif
