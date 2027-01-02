#ifndef VHD_TEST_FAULT_STORAGE_H
#define VHD_TEST_FAULT_STORAGE_H

#include "vhd/storage.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum vhd_fault_operation {
    VHD_FAULT_READ = 0,
    VHD_FAULT_WRITE,
    VHD_FAULT_FLUSH,
    VHD_FAULT_RESIZE,
    VHD_FAULT_OPERATION_COUNT
} vhd_fault_operation;

/* Borrows inner; both descriptors/contexts must remain alive and unmoved.
 * Injects one failure BEFORE the selected callback, with zero bytes changed.
 * This is not a torn-write or power-failure simulator.
 */
typedef struct vhd_fault_storage {
    vhd_storage storage;
    const vhd_storage *inner;
    uint64_t calls[VHD_FAULT_OPERATION_COUNT];
    uint64_t fail_at;
    vhd_fault_operation selected;
    int armed;
} vhd_fault_storage;

vhd_status vhd_fault_storage_init(vhd_fault_storage *, const vhd_storage *inner);
/* nth is one-based, counted per operation after arming; resets all counters.
 * Invalid/unsupported schedules leave the previous schedule unchanged.
 */
vhd_status vhd_fault_storage_arm(vhd_fault_storage *, vhd_fault_operation,
                                uint64_t nth);
void vhd_fault_storage_disarm(vhd_fault_storage *);

#ifdef __cplusplus
}
#endif

#endif
