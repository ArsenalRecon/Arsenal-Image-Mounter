#ifndef VHD_AWEALLOC_KERNEL_H
#define VHD_AWEALLOC_KERNEL_H
#include "chain_kernel.h"
#include "ram_budget.h"
#include "ram_diagnostics.h"
typedef struct vhd_ram_manager {
    KSPIN_LOCK lock;
    vhd_ram_budget budget;
    uint64_t physical, configured, created, released, unconfirmed;
    NTSTATUS status;
    BOOLEAN has_override;
} vhd_ram_manager;
typedef struct vhd_ram_instance vhd_ram_instance;
void vhd_ram_initialize(vhd_ram_manager *, PUNICODE_STRING registry_path);
/* Source is a borrowed protected read-only NTFS descriptor, not a pathname. */
NTSTATUS vhd_ram_open(vhd_ram_manager *, vhd_kernel_storage *, vhd_kernel_storage *source,
                      BOOLEAN writing, uint64_t virtual_limit, vhd_ram_instance **);
/* CREATE-only, after preload and before binding the common writer. A fixed,
 * read-only or differencing preload keeps its ordinary nonresizable storage. */
BOOLEAN vhd_ram_enable_resize(vhd_ram_instance *);
NTSTATUS vhd_ram_begin(vhd_ram_instance *, uint64_t append);
NTSTATUS vhd_ram_end(vhd_ram_instance *, BOOLEAN success);
BOOLEAN vhd_ram_failed(const vhd_ram_instance *);
void vhd_ram_close(vhd_ram_instance **);
NTSTATUS vhd_ram_query(vhd_ram_manager *, vhd_ram_instance *, vhd_ram_report *);
#endif
