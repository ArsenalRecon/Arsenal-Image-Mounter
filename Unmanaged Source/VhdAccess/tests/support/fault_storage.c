#include "fault_storage.h"

#include <string.h>

static int should_fail(vhd_fault_storage *fault, vhd_fault_operation operation)
{
    if (fault->calls[operation] != UINT64_MAX) {
        ++fault->calls[operation];
    }
    if (fault->armed && fault->selected == operation &&
        fault->calls[operation] == fault->fail_at) {
        fault->armed = 0;
        return 1;
    }
    return 0;
}

static vhd_io_result fault_read(void *context, uint64_t offset, void *buffer,
                                size_t length)
{
    vhd_fault_storage *fault = (vhd_fault_storage *)context;
    vhd_io_result failure = { VHD_INJECTED_FAILURE, 0 };
    return should_fail(fault, VHD_FAULT_READ) ? failure :
        vhd_storage_read_at(fault->inner, offset, buffer, length);
}

static vhd_io_result fault_write(void *context, uint64_t offset,
                                 const void *buffer, size_t length)
{
    vhd_fault_storage *fault = (vhd_fault_storage *)context;
    vhd_io_result failure = { VHD_INJECTED_FAILURE, 0 };
    return should_fail(fault, VHD_FAULT_WRITE) ? failure :
        vhd_storage_write_at(fault->inner, offset, buffer, length);
}

static vhd_status fault_flush(void *context)
{
    vhd_fault_storage *fault = (vhd_fault_storage *)context;
    return should_fail(fault, VHD_FAULT_FLUSH) ? VHD_INJECTED_FAILURE :
        vhd_storage_flush(fault->inner);
}

static vhd_status fault_get_length(void *context, uint64_t *length)
{
    return vhd_storage_get_length(((vhd_fault_storage *)context)->inner, length);
}

static vhd_status fault_set_length(void *context, uint64_t length)
{
    vhd_fault_storage *fault = (vhd_fault_storage *)context;
    return should_fail(fault, VHD_FAULT_RESIZE) ? VHD_INJECTED_FAILURE :
        vhd_storage_set_length(fault->inner, length);
}

vhd_status vhd_fault_storage_init(vhd_fault_storage *fault,
                                 const vhd_storage *inner)
{
    vhd_status status;
    if (fault == NULL || inner == &fault->storage) {
        return VHD_INVALID_ARGUMENT;
    }
    status = vhd_storage_validate(inner);
    if (status != VHD_OK) {
        return status;
    }
    memset(fault, 0, sizeof(*fault));
    fault->inner = inner;
    fault->storage = *inner;
    fault->storage.struct_size = (uint32_t)sizeof(fault->storage);
    fault->storage.context = fault;
    fault->storage.read_at = fault_read;
    fault->storage.get_length = fault_get_length;
    fault->storage.write_at = inner->write_at == NULL ? NULL : fault_write;
    fault->storage.flush = inner->flush == NULL ? NULL : fault_flush;
    fault->storage.set_length = inner->set_length == NULL ? NULL : fault_set_length;
    return VHD_OK;
}

vhd_status vhd_fault_storage_arm(vhd_fault_storage *fault,
                                vhd_fault_operation operation, uint64_t nth)
{
    if (fault == NULL || operation < VHD_FAULT_READ ||
        operation >= VHD_FAULT_OPERATION_COUNT || nth == 0) {
        return VHD_INVALID_ARGUMENT;
    }
    if ((operation == VHD_FAULT_WRITE && fault->storage.write_at == NULL) ||
        (operation == VHD_FAULT_FLUSH && fault->storage.flush == NULL) ||
        (operation == VHD_FAULT_RESIZE && fault->storage.set_length == NULL)) {
        return VHD_NOT_SUPPORTED;
    }
    memset(fault->calls, 0, sizeof(fault->calls));
    fault->selected = operation;
    fault->fail_at = nth;
    fault->armed = 1;
    return VHD_OK;
}

void vhd_fault_storage_disarm(vhd_fault_storage *fault)
{
    if (fault != NULL) {
        fault->armed = 0;
    }
}
