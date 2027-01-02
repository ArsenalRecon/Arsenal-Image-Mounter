#include "memory_storage.h"

#include <stdlib.h>
#include <string.h>

static vhd_status reserve(vhd_memory_storage *memory, uint64_t length)
{
    unsigned char *data;
    if (length > (uint64_t)memory->limit) {
        return VHD_OUT_OF_RANGE;
    }
    if (length <= (uint64_t)memory->capacity) {
        return VHD_OK;
    }
    data = (unsigned char *)realloc(memory->data, (size_t)length);
    if (data == NULL) {
        return VHD_NO_MEMORY;
    }
    memory->data = data;
    memory->capacity = (size_t)length;
    return VHD_OK;
}

static vhd_io_result memory_read(void *context, uint64_t offset, void *buffer,
                                 size_t length)
{
    vhd_memory_storage *memory = (vhd_memory_storage *)context;
    vhd_io_result result = { VHD_OK, 0 };
    size_t available;
    if (offset >= (uint64_t)memory->length) {
        return result;
    }
    available = memory->length - (size_t)offset;
    result.transferred = length < available ? length : available;
    memcpy(buffer, memory->data + (size_t)offset, result.transferred);
    return result;
}

static vhd_io_result memory_write(void *context, uint64_t offset,
                                  const void *buffer, size_t length)
{
    vhd_memory_storage *memory = (vhd_memory_storage *)context;
    uint64_t end = offset + (uint64_t)length; /* Checked by common entry point. */
    vhd_io_result result = { VHD_OK, 0 };
    result.status = reserve(memory, end);
    if (result.status != VHD_OK) {
        return result;
    }
    if (offset > (uint64_t)memory->length) {
        memset(memory->data + memory->length, 0, (size_t)offset - memory->length);
    }
    memcpy(memory->data + (size_t)offset, buffer, length);
    if (end > (uint64_t)memory->length) {
        memory->length = (size_t)end;
    }
    result.transferred = length;
    return result;
}

static vhd_status memory_flush(void *context)
{
    (void)context;
    return VHD_OK; /* Volatile ordering only, explicitly not stable storage. */
}

static vhd_status memory_get_length(void *context, uint64_t *length)
{
    *length = (uint64_t)((vhd_memory_storage *)context)->length;
    return VHD_OK;
}

static vhd_status memory_set_length(void *context, uint64_t length)
{
    vhd_memory_storage *memory = (vhd_memory_storage *)context;
    vhd_status status = reserve(memory, length);
    if (status != VHD_OK) {
        return status;
    }
    if (length > (uint64_t)memory->length) {
        memset(memory->data + memory->length, 0, (size_t)length - memory->length);
    }
    memory->length = (size_t)length;
    return VHD_OK;
}

vhd_status vhd_memory_storage_init(vhd_memory_storage *memory, size_t limit)
{
    vhd_storage storage = { 0 };
    if (memory == NULL) {
        return VHD_INVALID_ARGUMENT;
    }
    memset(memory, 0, sizeof(*memory));
    storage.struct_size = (uint32_t)sizeof(storage);
    storage.abi_version = VHD_STORAGE_ABI_VERSION;
    storage.flags = VHD_STORAGE_WRITABLE | VHD_STORAGE_RESIZABLE |
        VHD_STORAGE_FLUSHABLE;
    storage.flush_scope = VHD_FLUSH_VOLATILE;
    storage.max_transfer = SIZE_MAX;
    storage.context = memory;
    storage.read_at = memory_read;
    storage.write_at = memory_write;
    storage.flush = memory_flush;
    storage.get_length = memory_get_length;
    storage.set_length = memory_set_length;
    memory->storage = storage;
    memory->limit = limit;
    return VHD_OK;
}

void vhd_memory_storage_destroy(vhd_memory_storage *memory)
{
    if (memory != NULL) {
        free(memory->data);
        memset(memory, 0, sizeof(*memory));
    }
}
