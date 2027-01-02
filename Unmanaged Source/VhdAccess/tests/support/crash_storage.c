#include "crash_storage.h"

#include <stdlib.h>
#include <string.h>

static vhd_io_result crash_read(void *context, uint64_t offset, void *buffer,
                                size_t length)
{
    vhd_crash_storage *crash = (vhd_crash_storage *)context;
    vhd_io_result result = { VHD_OK, 0 };
    size_t available;
    if (offset >= (uint64_t)crash->working_length) {
        return result;
    }
    available = crash->working_length - (size_t)offset;
    result.transferred = length < available ? length : available;
    memcpy(buffer, crash->working_bytes + (size_t)offset, result.transferred);
    return result;
}

static vhd_io_result crash_write(void *context, uint64_t offset,
                                 const void *buffer, size_t length)
{
    vhd_crash_storage *crash = (vhd_crash_storage *)context;
    /* Overflow and empty requests were handled by the common entry point. */
    uint64_t end = offset + (uint64_t)length;
    vhd_io_result result = { VHD_OK, 0 };
    if (end > (uint64_t)crash->capacity) {
        result.status = VHD_OUT_OF_RANGE;
        return result;
    }
    memcpy(crash->working_bytes + (size_t)offset, buffer, length);
    if (end > (uint64_t)crash->working_length) {
        crash->working_length = (size_t)end;
    }
    result.transferred = length;
    return result;
}

static vhd_status crash_flush(void *context)
{
    vhd_crash_storage *crash = (vhd_crash_storage *)context;
    if (crash->capacity != 0) {
        memcpy(crash->durable_bytes, crash->working_bytes, crash->capacity);
    }
    crash->durable_length = crash->working_length;
    return VHD_OK;
}

static vhd_status crash_get_length(void *context, uint64_t *length)
{
    *length = (uint64_t)((vhd_crash_storage *)context)->working_length;
    return VHD_OK;
}

static vhd_status crash_set_length(void *context, uint64_t length)
{
    vhd_crash_storage *crash = (vhd_crash_storage *)context;
    if (length > (uint64_t)crash->capacity) {
        return VHD_OUT_OF_RANGE;
    }
    /* Length is independent of initialization and of modeled media contents. */
    crash->working_length = (size_t)length;
    return VHD_OK;
}

vhd_status vhd_crash_storage_init(vhd_crash_storage *crash, size_t capacity,
                                 const void *initial, size_t initial_length)
{
    vhd_crash_storage created = { 0 };
    if (crash == NULL || initial_length > capacity ||
        (initial == NULL && initial_length != 0)) {
        return VHD_INVALID_ARGUMENT;
    }
    if (capacity > SIZE_MAX / 2) {
        return VHD_OUT_OF_RANGE;
    }
    if (capacity != 0) {
        created.working_bytes = (unsigned char *)malloc(capacity);
        if (created.working_bytes == NULL) {
            return VHD_NO_MEMORY;
        }
        created.durable_bytes = (unsigned char *)malloc(capacity);
        if (created.durable_bytes == NULL) {
            free(created.working_bytes);
            return VHD_NO_MEMORY;
        }
        memset(created.working_bytes, 0xa5, capacity);
        if (initial_length != 0) {
            memcpy(created.working_bytes, initial, initial_length);
        }
        memcpy(created.durable_bytes, created.working_bytes, capacity);
    }
    created.capacity = capacity;
    created.working_length = initial_length;
    created.durable_length = initial_length;
    created.storage.struct_size = (uint32_t)sizeof(created.storage);
    created.storage.abi_version = VHD_STORAGE_ABI_VERSION;
    created.storage.flags = VHD_STORAGE_WRITABLE | VHD_STORAGE_RESIZABLE |
        VHD_STORAGE_FLUSHABLE;
    /* Both arrays are RAM; a real process/power loss loses them both. */
    created.storage.flush_scope = VHD_FLUSH_VOLATILE;
    created.storage.max_transfer = SIZE_MAX;
    created.storage.context = crash;
    created.storage.read_at = crash_read;
    created.storage.write_at = crash_write;
    created.storage.flush = crash_flush;
    created.storage.get_length = crash_get_length;
    created.storage.set_length = crash_set_length;
    *crash = created;
    return VHD_OK;
}

void vhd_crash_storage_destroy(vhd_crash_storage *crash)
{
    if (crash != NULL) {
        free(crash->working_bytes);
        free(crash->durable_bytes);
        memset(crash, 0, sizeof(*crash));
    }
}

static vhd_status validate_owner(const vhd_crash_storage *crash)
{
    return crash == NULL ? VHD_INVALID_ARGUMENT :
        vhd_storage_validate(&crash->storage);
}

vhd_status vhd_crash_storage_persist_range(vhd_crash_storage *crash,
                                          uint64_t offset, size_t length)
{
    vhd_status status = validate_owner(crash);
    if (status != VHD_OK) {
        return status;
    }
    if (offset > (uint64_t)crash->capacity ||
        length > crash->capacity - (size_t)offset) {
        return VHD_OUT_OF_RANGE;
    }
    if (length != 0) {
        memcpy(crash->durable_bytes + (size_t)offset,
               crash->working_bytes + (size_t)offset, length);
    }
    return VHD_OK;
}

vhd_status vhd_crash_storage_persist_length(vhd_crash_storage *crash)
{
    vhd_status status = validate_owner(crash);
    if (status == VHD_OK) {
        crash->durable_length = crash->working_length;
    }
    return status;
}

vhd_status vhd_crash_storage_crash(vhd_crash_storage *crash)
{
    vhd_status status = validate_owner(crash);
    if (status == VHD_OK) {
        if (crash->capacity != 0) {
            memcpy(crash->working_bytes, crash->durable_bytes, crash->capacity);
        }
        crash->working_length = crash->durable_length;
    }
    return status;
}
