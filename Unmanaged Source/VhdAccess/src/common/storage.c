#include "vhd/storage.h"

_Static_assert(sizeof(size_t) <= sizeof(uint64_t), "size_t must fit uint64_t");

static vhd_io_result result(vhd_status status, size_t transferred)
{
    vhd_io_result value;
    value.status = status;
    value.transferred = transferred;
    return value;
}

vhd_status vhd_storage_validate(const vhd_storage *storage)
{
    const uint32_t known_flags = VHD_STORAGE_WRITABLE |
        VHD_STORAGE_RESIZABLE | VHD_STORAGE_FLUSHABLE;
    if (storage == NULL) {
        return VHD_INVALID_ARGUMENT;
    }
    if (storage->struct_size < sizeof(*storage) ||
        storage->abi_version != VHD_STORAGE_ABI_VERSION ||
        (storage->flags & ~known_flags) != 0 || storage->max_transfer == 0 ||
        storage->read_at == NULL || storage->get_length == NULL) {
        return VHD_INVALID_BACKEND;
    }
    if (((storage->flags & VHD_STORAGE_WRITABLE) != 0) !=
            (storage->write_at != NULL) ||
        ((storage->flags & VHD_STORAGE_RESIZABLE) != 0) !=
            (storage->set_length != NULL) ||
        ((storage->flags & VHD_STORAGE_FLUSHABLE) != 0) !=
            (storage->flush != NULL) ||
        ((storage->flags & VHD_STORAGE_RESIZABLE) != 0 &&
         (storage->flags & VHD_STORAGE_WRITABLE) == 0)) {
        return VHD_INVALID_BACKEND;
    }
    if (storage->flush == NULL) {
        if (storage->flush_scope != VHD_FLUSH_NONE) {
            return VHD_INVALID_BACKEND;
        }
    } else if (storage->flush_scope != VHD_FLUSH_VOLATILE &&
               storage->flush_scope != VHD_FLUSH_HOST) {
        return VHD_INVALID_BACKEND;
    }
    return VHD_OK;
}

static vhd_status check_request(const vhd_storage *storage, uint64_t offset,
                                const void *buffer, size_t length, int writing)
{
    vhd_status status = vhd_storage_validate(storage);
    if (status != VHD_OK) {
        return status;
    }
    if (length != 0 && buffer == NULL) {
        return VHD_INVALID_ARGUMENT;
    }
    if ((uint64_t)length > UINT64_MAX - offset) {
        return VHD_OUT_OF_RANGE;
    }
    if (writing && (storage->flags & VHD_STORAGE_WRITABLE) == 0) {
        return VHD_READ_ONLY;
    }
    return VHD_OK;
}

static vhd_status check_status(vhd_status status)
{
    return status < VHD_OK || status > VHD_INJECTED_FAILURE ?
        VHD_INVALID_BACKEND : status;
}

static vhd_io_result check_result(vhd_io_result value, size_t requested)
{
    if (value.transferred > requested || check_status(value.status) != value.status) {
        /* Do not trust any byte count from a broken callback. */
        return result(VHD_INVALID_BACKEND, 0);
    }
    return value;
}

vhd_io_result vhd_storage_read_at(const vhd_storage *storage, uint64_t offset,
                                 void *buffer, size_t length)
{
    vhd_status status = check_request(storage, offset, buffer, length, 0);
    if (status != VHD_OK || length == 0) {
        return result(status, 0);
    }
    if (length > storage->max_transfer) {
        return result(VHD_OUT_OF_RANGE, 0);
    }
    return check_result(storage->read_at(storage->context, offset, buffer, length),
                        length);
}

vhd_io_result vhd_storage_write_at(const vhd_storage *storage, uint64_t offset,
                                  const void *buffer, size_t length)
{
    vhd_status status = check_request(storage, offset, buffer, length, 1);
    if (status != VHD_OK || length == 0) {
        return result(status, 0);
    }
    if (length > storage->max_transfer) {
        return result(VHD_OUT_OF_RANGE, 0);
    }
    return check_result(storage->write_at(storage->context, offset, buffer, length),
                        length);
}

vhd_status vhd_storage_flush(const vhd_storage *storage)
{
    vhd_status status = vhd_storage_validate(storage);
    if (status != VHD_OK) {
        return status;
    }
    return storage->flush == NULL ? VHD_NOT_SUPPORTED :
        check_status(storage->flush(storage->context));
}

vhd_status vhd_storage_get_length(const vhd_storage *storage, uint64_t *length)
{
    uint64_t value = 0;
    vhd_status status = vhd_storage_validate(storage);
    if (status != VHD_OK) {
        return status;
    }
    if (length == NULL) {
        return VHD_INVALID_ARGUMENT;
    }
    status = check_status(storage->get_length(storage->context, &value));
    if (status == VHD_OK) {
        *length = value;
    }
    return status;
}

vhd_status vhd_storage_set_length(const vhd_storage *storage, uint64_t length)
{
    vhd_status status = vhd_storage_validate(storage);
    if (status != VHD_OK) {
        return status;
    }
    if ((storage->flags & VHD_STORAGE_WRITABLE) == 0) {
        return VHD_READ_ONLY;
    }
    return storage->set_length == NULL ? VHD_NOT_SUPPORTED :
        check_status(storage->set_length(storage->context, length));
}

vhd_io_result vhd_storage_read_exact(const vhd_storage *storage, uint64_t offset,
                                    void *buffer, size_t length)
{
    size_t done = 0;
    unsigned char *bytes = (unsigned char *)buffer;
    vhd_status status = check_request(storage, offset, buffer, length, 0);
    if (status != VHD_OK) {
        return result(status, 0);
    }
    while (done < length) {
        size_t chunk = length - done;
        vhd_io_result step;
        if (chunk > storage->max_transfer) {
            chunk = storage->max_transfer;
        }
        step = vhd_storage_read_at(storage, offset + (uint64_t)done,
                                   bytes + done, chunk);
        done += step.transferred;
        if (step.status != VHD_OK) {
            return result(step.status, done);
        }
        if (step.transferred == 0) {
            return result(VHD_END_OF_FILE, done);
        }
    }
    return result(VHD_OK, done);
}

vhd_io_result vhd_storage_write_exact(const vhd_storage *storage, uint64_t offset,
                                     const void *buffer, size_t length)
{
    size_t done = 0;
    const unsigned char *bytes = (const unsigned char *)buffer;
    vhd_status status = check_request(storage, offset, buffer, length, 1);
    if (status != VHD_OK) {
        return result(status, 0);
    }
    while (done < length) {
        size_t chunk = length - done;
        vhd_io_result step;
        if (chunk > storage->max_transfer) {
            chunk = storage->max_transfer;
        }
        step = vhd_storage_write_at(storage, offset + (uint64_t)done,
                                    bytes + done, chunk);
        done += step.transferred;
        if (step.status != VHD_OK) {
            return result(step.status, done);
        }
        if (step.transferred == 0) {
            return result(VHD_NO_PROGRESS, done);
        }
    }
    return result(VHD_OK, done);
}
