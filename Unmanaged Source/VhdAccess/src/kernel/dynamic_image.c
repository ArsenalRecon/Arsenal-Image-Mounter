#include "dynamic_image.h"
#include "../common/sparse_writer_block_zero.h"

typedef enum dynamic_write_profile {
    ORDINARY_WRITE, ORDINARY_NTFS_TAIL_WRITE, RESIZABLE_RAM_WRITE, INITIALIZED_HOST_WRITE
} dynamic_write_profile;

static vhd_status open_profile(vhd_dynamic_image *image, const vhd_storage *storage,
    const vhd_allocator *allocator, uint64_t limit, const void *identity, const void *domain,
    const vhd_ro_ancestry *parents,
    vhd_flush_scope scope, uint64_t physical_limit, dynamic_write_profile profile)
{
    vhd_sparse_writer_options o = {0};
    vhd_sparse_writer_info info = {0};
    vhd_status status;
    if (image == NULL || allocator == NULL || image->writer != NULL)
        return VHD_INVALID_ARGUMENT;
    const vhd_chain_binding *ancestry = parents == NULL ? NULL : parents->binding;
    if (parents != NULL && (ancestry == NULL || ancestry->parent_links >= VHD_RO_MAX_LINKS))
        return VHD_NOT_SUPPORTED;
    image->binding = (vhd_sparse_writer_binding){storage, identity, domain, ancestry, 1, VHD_BINDING_STABLE};
    o.disk_type = ancestry == NULL ? 3u : 4u;
    o.mutation_authorized = o.relationships_safe = 1;
    o.storage_contract = VHD_SPARSE_WRITER_ORDERED_APPEND_V1;
    o.barrier_contract = VHD_SPARSE_WRITER_ORDERED_REPLACEMENT_BARRIERS_V1;
    o.accepted_flush_scope = scope;
    o.initialize_write_blocks = profile == INITIALIZED_HOST_WRITE;
    o.max_virtual_size = limit;
    o.max_block_size = VHD_SPARSE_ZERO_MAX_BLOCK_SIZE;
    o.max_bat_entries = VHD_IMAGE_MAX_BAT_ENTRIES;
    o.max_allocated_extents = VHD_IMAGE_MAX_EXTENTS;
    if (parents != NULL) {
        if (parents->bat_entries >= o.max_bat_entries) return VHD_OUT_OF_RANGE;
        o.max_bat_entries -= parents->bat_entries;
        o.max_allocated_extents -= parents->allocated_extents;
        o.max_parent_links = VHD_RO_MAX_LINKS;
        o.max_locator_payload_bytes = VHD_RO_MAX_LOCATOR_BYTES;
        /* CH's totals exclude the base and the writable target. The sparse
         * writer's aggregate allocator counts the base once and carries the
         * ancestor CH reader and the writable leaf under one byte ceiling. */
        o.ancestors = (vhd_chain_options){VHD_RO_MAX_LINKS - 1, VHD_IMAGE_WRITER_BYTES, limit,
            o.max_block_size, VHD_IMAGE_MAX_BAT_ENTRIES, VHD_IMAGE_MAX_EXTENTS, VHD_RO_MAX_LOCATOR_BYTES,
            parents->overlay_bat_entries, parents->overlay_allocated_extents,
            VHD_RO_MAX_LOCATOR_BYTES * (VHD_RO_MAX_LINKS - 1), *allocator};
    }
    o.max_writer_bytes = o.max_total_bytes = VHD_IMAGE_WRITER_BYTES;
    o.max_request_bytes = VHD_DYNAMIC_IMAGE_MAX_REQUEST;
    o.max_request_blocks = VHD_DYNAMIC_IMAGE_MAX_REQUEST / 512 + 1;
    /* Full physical clear-sector verification, including the last block tail.
     * Bounded independently of virtual capacity; never repairs a rejected image. */
    o.max_target_scan_bytes = physical_limit;
    o.max_physical_length = physical_limit;
    o.max_request_append_bytes = VHD_DYNAMIC_IMAGE_MAX_APPEND;
    /* A private RAM session can repeatedly reclaim and regrow its live EOF.
     * P7 still checks cumulative accounting overflow on every reservation. */
    o.max_session_append_bytes = profile == RESIZABLE_RAM_WRITE ? UINT64_MAX : physical_limit;
    o.allocator = *allocator;
    status = vhd_sparse_writer_open(storage, &image->binding, &o, &image->writer).status;
    if (status == VHD_OK) {
        status = vhd_sparse_writer_get_info(image->writer, &info);
        if (status == VHD_OK) {
            image->info = info.target.footer;
            image->block_size = info.target.block_size;
            image->zero_aware_write = (uint32_t)(profile == RESIZABLE_RAM_WRITE);
#if VHD_DYNAMIC_IMAGE_ZERO_AWARE_FILE_WRITE
            /* Only the existing standalone HOST file opener can select this.
             * Never change a borrowed descriptor or select the shrink profile. */
            image->zero_aware_write |= (uint32_t)(ancestry == NULL && scope == VHD_FLUSH_HOST &&
                image->info.disk_type == 3 && info.target.block_size != 0 &&
                image->info.virtual_size % info.target.block_size == 0 && storage->set_length == NULL &&
                !(storage->flags & VHD_STORAGE_RESIZABLE));
#elif VHD_KERNEL_ZERO_AWARE_ORDINARY_NTFS_WRITE
            image->zero_aware_write |= (uint32_t)(profile == ORDINARY_NTFS_TAIL_WRITE && ancestry == NULL &&
                scope == VHD_FLUSH_HOST && image->info.disk_type == 3 && info.target.block_size != 0 &&
                image->info.virtual_size % info.target.block_size == 0 && storage->set_length != NULL &&
                (storage->flags & VHD_STORAGE_RESIZABLE));
#endif
        }
    }
    if (status != VHD_OK) vhd_dynamic_image_close(image);
    return status;
}

vhd_status vhd_dynamic_image_open(vhd_dynamic_image *image, const vhd_storage *storage,
    const vhd_allocator *allocator, uint64_t limit, const void *identity, const void *domain)
{
    return open_profile(image, storage, allocator, limit, identity, domain, NULL,
                        VHD_FLUSH_HOST, VHD_DYNAMIC_IMAGE_MAX_PHYSICAL, ORDINARY_WRITE);
}

vhd_status vhd_dynamic_image_open_initialized_host(vhd_dynamic_image *image, const vhd_storage *storage,
    const vhd_allocator *allocator, uint64_t limit, const void *identity, const void *domain)
{
    return open_profile(image, storage, allocator, limit, identity, domain, NULL,
                        VHD_FLUSH_HOST, VHD_DYNAMIC_IMAGE_MAX_PHYSICAL, INITIALIZED_HOST_WRITE);
}

#if VHD_KERNEL_ZERO_AWARE_ORDINARY_NTFS_WRITE
vhd_status vhd_dynamic_image_open_ordinary_tail(vhd_dynamic_image *image, const vhd_storage *storage,
    const vhd_allocator *allocator, uint64_t limit, const void *identity, const void *domain)
{
    return open_profile(image, storage, allocator, limit, identity, domain, NULL,
                        VHD_FLUSH_HOST, VHD_DYNAMIC_IMAGE_MAX_PHYSICAL, ORDINARY_NTFS_TAIL_WRITE);
}
#endif
vhd_status vhd_dynamic_image_open_volatile(vhd_dynamic_image *image, const vhd_storage *storage,
    const vhd_allocator *allocator, uint64_t limit, const void *identity, const void *domain, uint64_t physical_limit)
{
    if (physical_limit > VHD_DYNAMIC_IMAGE_MAX_PHYSICAL) physical_limit = VHD_DYNAMIC_IMAGE_MAX_PHYSICAL;
    return open_profile(image, storage, allocator, limit, identity, domain, NULL,
                        VHD_FLUSH_VOLATILE, physical_limit, ORDINARY_WRITE);
}
vhd_status vhd_dynamic_image_open_resizable_ram(vhd_dynamic_image *image, const vhd_storage *storage,
    const vhd_allocator *allocator, uint64_t limit, const void *identity, const void *domain, uint64_t physical_limit)
{
    vhd_status status = vhd_storage_validate(storage);
    if (status != VHD_OK) return status;
    if (storage->flush_scope != VHD_FLUSH_VOLATILE ||
        storage->flags != (VHD_STORAGE_WRITABLE | VHD_STORAGE_FLUSHABLE | VHD_STORAGE_RESIZABLE))
        return VHD_NOT_SUPPORTED;
    if (physical_limit > VHD_DYNAMIC_IMAGE_MAX_PHYSICAL) physical_limit = VHD_DYNAMIC_IMAGE_MAX_PHYSICAL;
    return open_profile(image, storage, allocator, limit, identity, domain, NULL,
                        VHD_FLUSH_VOLATILE, physical_limit, RESIZABLE_RAM_WRITE);
}
vhd_status vhd_dynamic_image_open_child(vhd_dynamic_image *image, const vhd_storage *storage,
    const vhd_allocator *allocator, uint64_t limit, const void *identity, const void *domain,
    const vhd_ro_ancestry *parents, vhd_flush_scope scope, uint64_t physical_limit)
{
    if (parents == NULL) return VHD_NOT_SUPPORTED;
    if (physical_limit > VHD_DYNAMIC_IMAGE_MAX_PHYSICAL) physical_limit = VHD_DYNAMIC_IMAGE_MAX_PHYSICAL;
    return open_profile(image, storage, allocator, limit, identity, domain, parents, scope, physical_limit,
                        ORDINARY_WRITE);
}

vhd_io_result vhd_dynamic_image_zero_in_block(vhd_dynamic_image *image, uint64_t offset, size_t length)
{
    vhd_sparse_writer_zero_result z = vhd_sparse_writer_zero_in_block(image->writer, offset, length);
    return (vhd_io_result){z.status, z.logical_transferred};
}

vhd_io_result vhd_dynamic_image_write(vhd_dynamic_image *image, uint64_t offset,
                                     const void *buffer, size_t length)
{
    vhd_io_result io;
    if (image == NULL) return (vhd_io_result){VHD_INVALID_ARGUMENT, 0};
    /* The zero-aware planner only accepts complete physical blocks in the
     * image. Keep a request touching the short final block entirely on the
     * ordinary writer, before either operation can have effects. */
    uint64_t complete_end = image->zero_aware_write ?
        image->info.virtual_size - image->info.virtual_size % image->block_size : 0;
    if (image->zero_aware_write && offset <= complete_end && length <= complete_end - offset)
        io = vhd_sparse_writer_write_zero_aware_at(image->writer, offset, buffer, length);
    else
        io = vhd_sparse_writer_write_at(image->writer, offset, buffer, length);
    /* Retain the same completion guarantee for in-place and replacement writes.
     * A failed final barrier preserves the confirmed prefix and disables
     * the common session. Replacement has already passed its internal barriers. */
    if (io.status == VHD_OK && length != 0)
        io.status = vhd_sparse_writer_flush(image->writer);
    return io;
}

vhd_io_result vhd_dynamic_image_write_retiring(vhd_dynamic_image *image, uint64_t offset,
    const void *buffer, size_t length, int *mapping_retired)
{
    vhd_sparse_writer_diagnostics diagnostics;
    if (mapping_retired != NULL) *mapping_retired = 0;
    if (mapping_retired == NULL || image == NULL || !image->zero_aware_write || length == 0 ||
        vhd_sparse_writer_get_diagnostics(image->writer, &diagnostics) != VHD_OK)
        return vhd_dynamic_image_write(image, offset, buffer, length);

    /* Counts only committed BAT retirements, including replacement of an old
     * extent. Allocating another mapping cannot hide a retirement. The final
     * flush may overwrite the operation record, but not this accounting. */
    uint64_t before = diagnostics.accounting.retired_units;
    vhd_io_result io = vhd_dynamic_image_write(image, offset, buffer, length);
    if (io.status == VHD_OK && io.transferred == length &&
        vhd_sparse_writer_get_diagnostics(image->writer, &diagnostics) == VHD_OK)
        *mapping_retired = diagnostics.accounting.retired_units > before;
    return io;
}

void vhd_dynamic_image_close(vhd_dynamic_image *image)
{
    if (image != NULL) {
        (void)vhd_sparse_writer_close(&image->writer);
        image->binding.state = VHD_BINDING_REVOKED;
        image->info = (vhd_fixed_info){0};
        image->block_size = 0;
        image->zero_aware_write = 0;
    }
}
