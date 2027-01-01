#include "writable_kernel.h"
#include "../common/sparse_writer_block_zero.h"

struct vhd_kernel_writable {
    vhd_kernel_storage *leaf;
    vhd_kernel_chain *backings;
    vhd_fixed_image image;
    vhd_dynamic_image dynamic;
    vhd_differencing_image differencing;
    PKTHREAD tail_worker;
    BOOLEAN tail_failed;
#if VHD_KERNEL_AUTOMATIC_HOST_RECLAIM
    uint32_t *zero_candidates;
    uint32_t zero_words, zero_cursor, zero_count;
    BOOLEAN compact_pending;
#endif
#if VHD_KERNEL_EXTENDED_ZERO && !VHD_KERNEL_MOUNTED_DISCARD
    BOOLEAN mounted_discard;
#endif
#if VHD_KERNEL_ORDINARY_NTFS_TAIL
    uint64_t ordinary_tail_floor;
#endif
};
_Static_assert(VHD_FIXED_IMAGE_MAX_REQUEST == VHD_MAX_REQUEST, "One bounded internal transfer limit");
_Static_assert(VHD_DYNAMIC_IMAGE_MAX_REQUEST == VHD_MAX_REQUEST, "One bounded dynamic transfer limit");
_Static_assert(sizeof(vhd_kernel_writable) + VHD_KERNEL_CHAIN_HOST_BYTES <= 65536,
               "Bound complete writable host inventory including temporary path walks");

static NTSTATUS open_writable(vhd_kernel_storage *leaf, PUNICODE_STRING name,
    uint64_t limit, PKTHREAD worker, BOOLEAN qualification,
    vhd_kernel_writable **owner, vhd_fixed_info *info)
{
    vhd_allocator allocator = {NULL, vhd_kernel_allocate, vhd_kernel_deallocate};
    vhd_ro_member member = {0};
    vhd_ro_chain_host host;
    vhd_kernel_writable *s;
    NTSTATUS status;
    s = ExAllocatePoolZero(PagedPool, sizeof(*s), VHD_POOL_TAG);
    if (s == NULL) return STATUS_INSUFFICIENT_RESOURCES;
    s->leaf = leaf;
    s->tail_worker = qualification ? worker : NULL;
    status = qualification ?
        vhd_kernel_chain_acquire_tail(leaf, name, limit, &s->backings, &member, &host) :
        vhd_kernel_chain_acquire_write(leaf, name, &s->backings, &member, &host);
    if (!NT_SUCCESS(status)) goto failed;
    {
        vhd_status opened = qualification ? VHD_NOT_SUPPORTED :
            vhd_fixed_image_open(&s->image, &leaf->storage, &allocator, limit);
        if (opened == VHD_NOT_SUPPORTED) {
            /* Same already-authorized exclusive object, never reopen/upgrade.
             * Sparse admission is performed by the unchanged common engine.
             * No metadata or length capability is exposed to virtual callers. */
            leaf->append_ceiling = VHD_DYNAMIC_IMAGE_MAX_PHYSICAL;
#if VHD_KERNEL_ORDINARY_NTFS_TAIL
            BOOLEAN ordinary_tail = worker != NULL && !qualification &&
                vhd_kernel_storage_enable_ordinary_tail(leaf, limit);
#endif
#if VHD_KERNEL_ZERO_AWARE_ORDINARY_NTFS_WRITE
            if (ordinary_tail)
                opened = vhd_dynamic_image_open_ordinary_tail(&s->dynamic, &leaf->storage, &allocator,
                                                              limit, member.identity, s->backings);
            else
#elif !VHD_KERNEL_TAIL_MAINTENANCE && !VHD_DYNAMIC_IMAGE_ZERO_AWARE_FILE_WRITE
            if (leaf->exclusive_ntfs) {
#if VHD_KERNEL_AUTOMATIC_HOST_RECLAIM
                BOOLEAN reclaim = worker != NULL && !qualification &&
                    vhd_kernel_storage_prepare_host_reclaim(leaf);
#endif
                opened = vhd_dynamic_image_open_initialized_host(&s->dynamic, &leaf->storage, &allocator,
                                                                 limit, member.identity, s->backings);
#if VHD_KERNEL_AUTOMATIC_HOST_RECLAIM
                if (reclaim && opened != VHD_OK)
                    vhd_kernel_storage_cancel_host_reclaim(leaf);
                if (reclaim && opened == VHD_OK) {
                    vhd_sparse_writer_info admitted = {0};
                    if (vhd_sparse_writer_get_info(s->dynamic.writer, &admitted) == VHD_OK &&
                        admitted.target.bat_entries <= VHD_HOST_RECLAIM_MAX_BAT &&
                        admitted.target.footer.features == 2 && admitted.target.footer.data_offset == 512 &&
                        admitted.target.table_offset == 1536) {
                        s->tail_worker = worker;
                        s->compact_pending = TRUE;
                        s->zero_words = (admitted.target.bat_entries + 31) / 32;
                        s->zero_candidates = vhd_kernel_allocate(NULL, s->zero_words * sizeof(uint32_t));
                    }
                }
#endif
            } else
#endif
                opened = vhd_dynamic_image_open(&s->dynamic, &leaf->storage, &allocator,
                                                limit, member.identity, s->backings);
#if VHD_KERNEL_ORDINARY_NTFS_TAIL
            if (opened == VHD_OK && ordinary_tail) {
                s->tail_worker = worker;
                s->ordinary_tail_floor = leaf->write_limit;
            }
#elif VHD_KERNEL_EXTENDED_ZERO
            /* Both writable namespaces use the same exclusive type-3 writer.
             * A child is admitted separately below. */
            s->mounted_discard = (BOOLEAN)(opened == VHD_OK && !qualification &&
                leaf->plain_file && s->dynamic.info.backing_length == leaf->write_limit);
#endif
            /* Both writable namespaces share the protected differencing leaf
             * profile. Tail maintenance is restricted to standalone images. */
            if (opened == VHD_NOT_SUPPORTED && !qualification && !leaf->shrink_enabled)
                opened = vhd_differencing_image_open(&s->differencing, &member, &host,
                                                     &allocator, limit, s->backings);
        }
        status = vhd_kernel_chain_status(s->backings, opened);
    }
    if (!NT_SUCCESS(status)) goto failed;
    if (qualification) {
        vhd_sparse_writer_info admitted = {0};
        vhd_status checked = vhd_sparse_writer_get_info(s->dynamic.writer, &admitted);
        status = vhd_kernel_writable_status(s, checked);
        if (!NT_SUCCESS(status)) goto failed;
        if (!leaf->shrink_enabled || !leaf->exclusive_ntfs || !leaf->handle || !leaf->object ||
            admitted.target.footer.disk_type != 3 || admitted.target.footer.saved_state ||
            admitted.parent_links || !admitted.target.block_size ||
            admitted.target.footer.virtual_size % admitted.target.block_size ||
            admitted.target.bat_entries > VHD_TAIL_MAX_BAT_ENTRIES ||
            admitted.target.allocated_extents > VHD_TAIL_MAX_ACTIVE_EXTENTS) {
            status = STATUS_NOT_SUPPORTED; goto failed;
        }
    }
    *info = s->differencing.target.writer != NULL ? s->differencing.target.info :
            s->dynamic.writer != NULL ? s->dynamic.info : s->image.info;
    *owner = s;
    return STATUS_SUCCESS;
failed:
    vhd_kernel_writable_close(&s);
    return status;
}
NTSTATUS vhd_kernel_writable_open(vhd_kernel_storage *leaf, PUNICODE_STRING name,
    uint64_t limit, BOOLEAN explicit_writable, PKTHREAD worker,
    vhd_kernel_writable **owner, vhd_fixed_info *info)
{
    return open_writable(leaf, name, limit, explicit_writable ? NULL : worker, FALSE, owner, info);
}
NTSTATUS vhd_kernel_writable_open_tail(vhd_kernel_storage *leaf, PUNICODE_STRING name,
    uint64_t limit, PKTHREAD worker, vhd_kernel_writable **owner, vhd_fixed_info *info)
{
#if VHD_KERNEL_TAIL_MAINTENANCE
    if (leaf == NULL || name == NULL || !limit || worker == NULL || owner == NULL ||
        *owner != NULL || info == NULL || leaf->handle != NULL || leaf->object != NULL ||
        leaf->storage.struct_size != 0 || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_PARAMETER;
    return open_writable(leaf, name, limit, worker, TRUE, owner, info);
#else
    UNREFERENCED_PARAMETER(leaf); UNREFERENCED_PARAMETER(name); UNREFERENCED_PARAMETER(limit);
    UNREFERENCED_PARAMETER(worker); UNREFERENCED_PARAMETER(owner); UNREFERENCED_PARAMETER(info);
    return STATUS_NOT_SUPPORTED;
#endif
}
static BOOLEAN tail_blocked(const vhd_kernel_writable *s)
{
    if (s->tail_failed) return TRUE;
#if VHD_KERNEL_TAIL_MAINTENANCE
    return (BOOLEAN)(s->tail_worker != NULL &&
        (KeGetCurrentThread() != s->tail_worker || KeGetCurrentIrql() != PASSIVE_LEVEL));
#else
    UNREFERENCED_PARAMETER(s);
    return FALSE;
#endif
}
#if VHD_KERNEL_PRIVATE_RAM_RECLAIM
/* The normal device worker owns the complete write/ZERO and its rundown
 * reference until this returns. No reader or control handle borrows P8. */
static vhd_io_result reclaim_ram(vhd_kernel_writable *s, vhd_io_result io)
{
    vhd_allocator allocator = {NULL, vhd_kernel_allocate, vhd_kernel_deallocate};
    io.status = vhd_ram_compact_image(&s->dynamic, &allocator);
    if (io.status != VHD_OK) s->tail_failed = TRUE;
    return io;
}
#endif

NTSTATUS vhd_kernel_writable_status(vhd_kernel_writable *s, vhd_status status)
{
    if (status == VHD_INVALID_ARGUMENT) {
        if (tail_blocked(s)) return STATUS_FILE_INVALID;
        if (s->dynamic.writer != NULL) {
            vhd_sparse_writer_diagnostics d;
            if (vhd_sparse_writer_get_diagnostics(s->dynamic.writer, &d) == VHD_OK &&
                d.state == VHD_SPARSE_WRITER_FAILED) return STATUS_FILE_INVALID;
        }
        if (s->differencing.target.writer != NULL) {
            vhd_sparse_writer_diagnostics d;
            if (vhd_sparse_writer_get_diagnostics(s->differencing.target.writer, &d) == VHD_OK &&
                d.state == VHD_SPARSE_WRITER_FAILED) return STATUS_FILE_INVALID;
        }
        vhd_fixed_writer_diagnostics d;
        if (vhd_fixed_writer_get_diagnostics(s->image.writer, &d) == VHD_OK &&
            d.last_operation.check == VHD_FIXED_WRITER_CHECK_SESSION_FAILED)
            return STATUS_FILE_INVALID;
    }
    return s->backings != NULL ? vhd_kernel_chain_status(s->backings, status) : vhd_kernel_status(status, s->leaf);
}
vhd_io_result vhd_kernel_writable_read(vhd_kernel_writable *s, uint64_t offset, void *buffer, size_t length)
{
    if (tail_blocked(s)) return (vhd_io_result){VHD_INVALID_ARGUMENT, 0};
    if (s->backings != NULL) vhd_kernel_chain_reset(s->backings);
    else s->leaf->last_status = STATUS_SUCCESS;
    return s->differencing.target.writer != NULL ?
        vhd_sparse_writer_read_at(s->differencing.target.writer, offset, buffer, length) :
        s->dynamic.writer != NULL ?
        vhd_sparse_writer_read_at(s->dynamic.writer, offset, buffer, length) :
        vhd_fixed_writer_read_at(s->image.writer, offset, buffer, length);
}
#if VHD_KERNEL_AUTOMATIC_HOST_RECLAIM
BOOLEAN vhd_kernel_writable_initialized_host(const vhd_kernel_writable *s)
{
    return (BOOLEAN)(s != NULL && s->dynamic.writer != NULL && s->leaf->exclusive_ntfs);
}

BOOLEAN vhd_kernel_writable_host_reclaim(const vhd_kernel_writable *s)
{
    return (BOOLEAN)(s != NULL && s->tail_worker != NULL && s->leaf->automatic_reclaim);
}

static void note_host_zero(void *context, uint32_t block)
{
    vhd_kernel_writable *s = context;
    if (s->zero_candidates == NULL) return;
    uint32_t *word = &s->zero_candidates[block / 32];
    uint32_t bit = UINT32_C(1) << (block % 32);
    if (!(*word & bit)) {
        *word |= bit;
        ++s->zero_count;
    }
}

static uint32_t take_host_zero(vhd_kernel_writable *s)
{
    uint32_t index = s->zero_cursor / 32;
    unsigned bit = s->zero_cursor % 32;
    while (!(s->zero_candidates[index] & (UINT32_MAX << bit))) {
        bit = 0;
        if (++index == s->zero_words) index = 0;
    }
    uint32_t *word = &s->zero_candidates[index];
    while (!(*word & (UINT32_C(1) << bit))) ++bit;
    *word &= ~(UINT32_C(1) << bit);
    --s->zero_count;
    uint32_t block = index * 32 + bit;
    s->zero_cursor = block + 1 == s->zero_words * 32 ? 0 : block + 1;
    return block;
}

static BOOLEAN host_work_pending(const vhd_kernel_writable *s)
{
    return (BOOLEAN)(s->compact_pending || s->zero_count != 0);
}
#endif
vhd_io_result vhd_kernel_writable_write(vhd_kernel_writable *s, uint64_t offset, const void *buffer,
                                       size_t length, BOOLEAN *mapping_retired)
{
    if (mapping_retired != NULL) *mapping_retired = FALSE;
    if (tail_blocked(s)) return (vhd_io_result){VHD_INVALID_ARGUMENT, 0};
    if (s->backings != NULL) vhd_kernel_chain_reset(s->backings);
    else s->leaf->last_status = STATUS_SUCCESS;
#if VHD_KERNEL_AUTOMATIC_HOST_RECLAIM
    if (vhd_kernel_writable_initialized_host(s)) {
        BOOLEAN reclaim = vhd_kernel_writable_host_reclaim(s);
        uint64_t before = vhd_sparse_writer_retired_units(s->dynamic.writer);
        vhd_io_result io = vhd_sparse_writer_write_initialized_at(s->dynamic.writer, offset,
            buffer, length, reclaim ? note_host_zero : NULL, s);
        if (io.status == VHD_OK && io.transferred != 0)
            io.status = vhd_sparse_writer_flush(s->dynamic.writer);
        if (reclaim && io.status == VHD_OK && io.transferred == length) {
            if (vhd_sparse_writer_retired_units(s->dynamic.writer) != before)
                s->compact_pending = TRUE;
            if (mapping_retired != NULL) *mapping_retired = host_work_pending(s);
        }
        return io;
    }
#endif
#if VHD_KERNEL_ZERO_AWARE_ORDINARY_NTFS_WRITE
    if (s->ordinary_tail_floor != 0 && mapping_retired != NULL) {
        int retired;
        vhd_io_result io = vhd_dynamic_image_write_retiring(&s->dynamic, offset, buffer, length, &retired);
        *mapping_retired = (BOOLEAN)retired;
        return io;
    }
#endif
#if VHD_KERNEL_PRIVATE_RAM_RECLAIM
    if (s->dynamic.zero_aware_write) {
        int retired;
        vhd_io_result io = vhd_dynamic_image_write_retiring(&s->dynamic, offset, buffer, length, &retired);
        if (retired && io.status == VHD_OK && io.transferred == length) io = reclaim_ram(s, io);
        return io;
    }
#endif
    return s->differencing.target.writer != NULL ?
        vhd_dynamic_image_write(&s->differencing.target, offset, buffer, length) :
        s->dynamic.writer != NULL ? vhd_dynamic_image_write(&s->dynamic, offset, buffer, length) :
        vhd_fixed_image_write(&s->image, offset, buffer, length);
}
NTSTATUS vhd_kernel_writable_flush(vhd_kernel_writable *s)
{
    if (tail_blocked(s)) return STATUS_FILE_INVALID;
    if (s->backings != NULL) vhd_kernel_chain_reset(s->backings);
    else s->leaf->last_status = STATUS_SUCCESS;
    return vhd_kernel_writable_status(s, s->differencing.target.writer != NULL ?
        vhd_sparse_writer_flush(s->differencing.target.writer) : s->dynamic.writer != NULL ?
        vhd_sparse_writer_flush(s->dynamic.writer) : vhd_fixed_writer_flush(s->image.writer));
}
vhd_io_result vhd_kernel_writable_zero(vhd_kernel_writable *s, uint64_t offset, size_t length,
                                      BOOLEAN *mapping_removed)
{
    vhd_allocator allocator = {NULL, vhd_kernel_allocate, vhd_kernel_deallocate};
    vhd_dynamic_image *sparse = s->differencing.target.writer != NULL ?
        &s->differencing.target : s->dynamic.writer != NULL ? &s->dynamic : NULL;
    if (mapping_removed != NULL) *mapping_removed = FALSE;
    if (tail_blocked(s)) return (vhd_io_result){VHD_INVALID_ARGUMENT, 0};
    if (s->backings != NULL) vhd_kernel_chain_reset(s->backings);
    else s->leaf->last_status = STATUS_SUCCESS;
#if VHD_KERNEL_ORDINARY_NTFS_TAIL
    vhd_sparse_writer_info observed;
    uint32_t live_before = 0;
    if (mapping_removed != NULL && s->ordinary_tail_floor != 0 && length != 0 &&
        vhd_sparse_writer_get_info(s->dynamic.writer, &observed) == VHD_OK)
        live_before = observed.target.allocated_extents;
#endif
#if VHD_KERNEL_AUTOMATIC_HOST_RECLAIM
    BOOLEAN reclaim = vhd_kernel_writable_host_reclaim(s);
    uint64_t retired_before = reclaim ? vhd_sparse_writer_retired_units(s->dynamic.writer) : 0;
#endif
#if VHD_KERNEL_PRIVATE_RAM_RECLAIM
    vhd_sparse_writer_diagnostics diagnostics;
    uint64_t before = 0;
    if (s->dynamic.zero_aware_write &&
        vhd_sparse_writer_get_diagnostics(s->dynamic.writer, &diagnostics) == VHD_OK)
        before = diagnostics.accounting.retired_units;
#endif
    vhd_io_result io;
#if VHD_KERNEL_EXTENDED_ZERO && !VHD_KERNEL_MOUNTED_DISCARD
    if (s->mounted_discard && length > VHD_MAX_REQUEST)
        io = vhd_dynamic_image_zero_in_block(&s->dynamic, offset, length);
    else
#endif
        io = vhd_zero_control_run(sparse == NULL ? &s->image : NULL, sparse, &allocator, offset, length);
#if VHD_KERNEL_ORDINARY_NTFS_TAIL
    /* Replacements also retire old extents. A decline in live BAT mappings
     * proves this successful standalone ZERO actually removed a mapping. */
    if (live_before != 0 && io.status == VHD_OK && io.transferred == length &&
        vhd_sparse_writer_get_info(s->dynamic.writer, &observed) == VHD_OK)
        *mapping_removed = observed.target.allocated_extents < live_before;
#endif
#if VHD_KERNEL_AUTOMATIC_HOST_RECLAIM
    if (reclaim && length && io.status == VHD_OK && io.transferred == length) {
        if (vhd_sparse_writer_retired_units(s->dynamic.writer) != retired_before) {
            size_t block = s->dynamic.block_size;
            uint64_t end = offset + length;
            s->compact_pending = TRUE;
            if (offset % block) note_host_zero(s, (uint32_t)(offset / block));
            if (end % block)
                note_host_zero(s, (uint32_t)(end / block));
        }
        if (mapping_removed != NULL) *mapping_removed = host_work_pending(s);
    }
#endif
#if VHD_KERNEL_PRIVATE_RAM_RECLAIM
    if (s->dynamic.zero_aware_write && io.status == VHD_OK && io.transferred == length &&
        vhd_sparse_writer_get_diagnostics(s->dynamic.writer, &diagnostics) == VHD_OK &&
        diagnostics.accounting.retired_units > before)
        io = reclaim_ram(s, io);
#endif
    return io;
}
#if VHD_KERNEL_EXTENDED_ZERO
size_t vhd_kernel_writable_mounted_discard(const vhd_kernel_writable *s)
{
#if VHD_KERNEL_MOUNTED_DISCARD
    return s->ordinary_tail_floor != 0 ? VHD_MAX_REQUEST : 0;
#else
    return s->mounted_discard ? s->dynamic.block_size : 0;
#endif
}
#endif
#if VHD_KERNEL_ORDINARY_NTFS_TAIL
NTSTATUS vhd_kernel_writable_trim_after_zero(vhd_kernel_writable *s)
{
    if (s->ordinary_tail_floor == 0) return STATUS_SUCCESS;
    if (tail_blocked(s)) return STATUS_FILE_INVALID;
    /* Never reclaim the pre-open prefix, including unknown abandoned bytes.
     * Only the suffix appended under this serialized writer is disposable.
     * P8 also protects all live mappings and writes a new retained footer. */
    if (s->leaf->write_limit <= s->ordinary_tail_floor + 512) return STATUS_SUCCESS;
    vhd_compaction_range prefix = {0, s->ordinary_tail_floor};
    vhd_kernel_tail_result result;
    NTSTATUS status = vhd_kernel_writable_trim_tail(s, VHD_COMPACTION_RANGES_AFFIRMED,
                                                    &prefix, 1, &result);
    /* A bounded maintenance budget may defer reclaim without undoing ZERO.
     * Uncertain effects and native observation failures keep their status. */
    if (!result.engine.effect_attempted &&
        (result.engine.check == VHD_COMPACTION_CHECK_RESOURCE_LIMIT ||
         result.engine.check == VHD_COMPACTION_CHECK_ALLOCATION))
        return STATUS_SUCCESS;
    if (!NT_SUCCESS(status)) s->tail_failed = TRUE;
    return status;
}
#endif
#if VHD_KERNEL_AUTOMATIC_HOST_RECLAIM
static vhd_kernel_deferred_tail_result run_host_reclaim(vhd_kernel_writable *s)
{
    vhd_kernel_deferred_tail_result report = {0};
    vhd_allocator allocator = {NULL, vhd_kernel_allocate, vhd_kernel_deallocate};
    vhd_sparse_writer_info info;
    vhd_status health = vhd_sparse_writer_get_info(s->dynamic.writer, &info);
    if (health != VHD_OK) {
        report.check = VHD_COMPACTION_CHECK_SESSION_FAILED;
        report.status = vhd_kernel_writable_status(s, health);
        goto failed;
    }
    BOOLEAN eligible;
    report.check = VHD_COMPACTION_CHECK_STORAGE;
    report.status = vhd_kernel_storage_check_deferred_tail(s->leaf, &eligible);
    if (report.status != STATUS_SUCCESS || !eligible) {
        if (!NT_SUCCESS(s->leaf->shrink_failure)) goto failed;
        report.outcome = VHD_KERNEL_DEFERRED_TAIL_LIMIT;
        return report;
    }
    vhd_kernel_chain_reset(s->backings);
    if (s->zero_count) {
        vhd_sparse_writer_retire_zero_result zero =
            vhd_sparse_writer_retire_host_zero_block(s->dynamic.writer, take_host_zero(s));
        if (zero.status != VHD_OK) {
            report.status = vhd_kernel_writable_status(s, zero.status);
            report.check = VHD_COMPACTION_CHECK_SOURCE_READ;
            if (vhd_sparse_writer_get_info(s->dynamic.writer, &info) != VHD_OK) goto failed;
            report.outcome = VHD_KERNEL_DEFERRED_TAIL_LIMIT;
            report.more_work = host_work_pending(s);
            return report;
        }
        if (zero.retired) s->compact_pending = TRUE;
    }
    report.more_work = host_work_pending(s);
    if (!s->compact_pending) return report;

    uint64_t length;
    vhd_status observed = vhd_storage_get_length(&s->leaf->storage, &length);
    if (observed != VHD_OK) {
        report.status = vhd_kernel_writable_status(s, observed);
        goto failed;
    }
    uint64_t before = s->leaf->allocation_size;
    vhd_compaction_result result = vhd_host_compact_image(&s->dynamic, &allocator);
    report.status = vhd_kernel_writable_status(s, result.status);
    report.check = result.check;
    report.condition = result.condition;
    report.effect_attempted = (BOOLEAN)(result.effect_attempted != 0);
    report.moved = result.completed_units;
    if (result.status == VHD_OK) {
        s->compact_pending = (BOOLEAN)(result.more_work && result.completed_units != 0);
        if (result.establishment_valid && s->leaf->allocation_valid &&
            s->leaf->allocation_size < before)
            report.allocation_reduced_bytes = before - s->leaf->allocation_size;
        report.eof_reduced_bytes = result.file_length_reduced_bytes;
        if (report.allocation_reduced_bytes) report.outcome = VHD_KERNEL_DEFERRED_TAIL_REDUCED;
    } else if (result.state_after == VHD_SPARSE_WRITER_FAILED || result.effect_attempted ||
               !NT_SUCCESS(s->leaf->shrink_failure) ||
               result.check == VHD_COMPACTION_CHECK_SESSION_FAILED) {
        goto failed;
    } else if (result.status == VHD_NO_MEMORY && result.check == VHD_COMPACTION_CHECK_ALLOCATION) {
        report.outcome = VHD_KERNEL_DEFERRED_TAIL_RETRYABLE;
        report.more_work = FALSE;
        return report;
    } else {
        s->compact_pending = FALSE;
        report.outcome = VHD_KERNEL_DEFERRED_TAIL_LIMIT;
    }
    report.more_work = host_work_pending(s);
    return report;
failed:
    report.outcome = VHD_KERNEL_DEFERRED_TAIL_FAILED;
    report.more_work = FALSE;
    s->tail_failed = TRUE;
    if (!NT_SUCCESS(s->leaf->shrink_failure)) report.status = s->leaf->shrink_failure;
    else if (NT_SUCCESS(report.status)) report.status = STATUS_FILE_INVALID;
    return report;
}

vhd_kernel_deferred_tail_result vhd_kernel_writable_deferred_tail(vhd_kernel_writable *s)
{
    if (!vhd_kernel_writable_host_reclaim(s) || s->tail_failed ||
        KeGetCurrentThread() != s->tail_worker || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return (vhd_kernel_deferred_tail_result){.outcome = VHD_KERNEL_DEFERRED_TAIL_FAILED,
            .status = STATUS_FILE_INVALID, .check = VHD_COMPACTION_CHECK_SESSION_FAILED};
    /* The descriptor is immutable after admission. Its mutation authority is
     * enabled only for this exclusive worker pass, never for foreground I/O. */
    s->leaf->shrink_enabled = TRUE;
    vhd_kernel_deferred_tail_result result = run_host_reclaim(s);
    s->leaf->shrink_enabled = FALSE;
    return result;
}
#elif VHD_KERNEL_DEFERRED_ORDINARY_NTFS_TAIL
vhd_kernel_deferred_tail_result vhd_kernel_writable_deferred_tail(vhd_kernel_writable *s)
{
    vhd_kernel_deferred_tail_result report = {0};
    vhd_kernel_tail_result result;
    BOOLEAN eligible;
    if (!s->ordinary_tail_floor || tail_blocked(s)) {
        report.outcome = VHD_KERNEL_DEFERRED_TAIL_FAILED;
        report.status = STATUS_FILE_INVALID;
        report.check = VHD_COMPACTION_CHECK_SESSION_FAILED;
        return report;
    }
    /* Same complete prefix protection and bounded P8 trim as the inline path.
     * A footer immediately after the protected prefix leaves no shorter tail. */
    if (s->leaf->write_limit <= s->ordinary_tail_floor + 512) return report;
    report.check = VHD_COMPACTION_CHECK_STORAGE;
    report.status = vhd_kernel_storage_check_deferred_tail(s->leaf, &eligible);
    if (report.status != STATUS_SUCCESS) {
        report.outcome = VHD_KERNEL_DEFERRED_TAIL_FAILED;
        s->tail_failed = TRUE;
        return report;
    }
    if (!eligible) {
        report.outcome = VHD_KERNEL_DEFERRED_TAIL_LIMIT;
        report.status = STATUS_NOT_SUPPORTED;
        return report;
    }
    vhd_compaction_range prefix = {0, s->ordinary_tail_floor};
    report.status = vhd_kernel_writable_trim_tail(s, VHD_COMPACTION_RANGES_AFFIRMED, &prefix, 1, &result);
    report.check = result.engine.check;
    report.condition = result.engine.condition;
    report.effect_attempted = (BOOLEAN)(result.engine.effect_attempted != 0);
    if (NT_SUCCESS(report.status) &&
        (report.condition == VHD_COMPACTION_COMPLETE ||
         report.condition == VHD_COMPACTION_RECOVERY_PINNED)) {
        report.eof_reduced_bytes = result.engine.file_length_reduced_bytes;
        report.allocation_reduced_bytes = result.allocation_reduced_bytes;
        if (report.allocation_reduced_bytes)
            report.outcome = VHD_KERNEL_DEFERRED_TAIL_REDUCED;
        else if (report.condition == VHD_COMPACTION_RECOVERY_PINNED && !report.eof_reduced_bytes)
            report.outcome = VHD_KERNEL_DEFERRED_TAIL_LIMIT;
        return report;
    }
    if (!report.effect_attempted && result.engine.status == VHD_OUT_OF_RANGE &&
        report.check == VHD_COMPACTION_CHECK_RESOURCE_LIMIT) {
        report.outcome = VHD_KERNEL_DEFERRED_TAIL_LIMIT;
        return report;
    }
    if (!report.effect_attempted && result.engine.status == VHD_NO_MEMORY &&
        report.check == VHD_COMPACTION_CHECK_ALLOCATION &&
        result.engine.field == VHD_COMPACTION_FIELD_MAX_OWNED_BYTES &&
        result.engine.phase == VHD_COMPACTION_ADMISSION) {
        report.outcome = VHD_KERNEL_DEFERRED_TAIL_RETRYABLE;
        return report;
    }
    report.outcome = VHD_KERNEL_DEFERRED_TAIL_FAILED;
    if (!NT_SUCCESS(s->leaf->shrink_failure)) report.status = s->leaf->shrink_failure;
    else if (NT_SUCCESS(report.status)) report.status = STATUS_FILE_INVALID;
    s->tail_failed = TRUE;
    return report;
}
#endif
NTSTATUS vhd_kernel_writable_trim_tail(vhd_kernel_writable *s, vhd_compaction_recovery recovery,
    const vhd_compaction_range *ranges, size_t count, vhd_kernel_tail_result *out)
{
#if VHD_KERNEL_TAIL_MAINTENANCE
    vhd_allocator allocator = {NULL, vhd_kernel_allocate, vhd_kernel_deallocate};
    vhd_status status;
    vhd_sparse_writer_info validated = {0};
    uint64_t length = 0;
    if (s == NULL || out == NULL) return STATUS_INVALID_PARAMETER;
    *out = (vhd_kernel_tail_result){0};
    out->engine.status = VHD_NOT_SUPPORTED;
    if (s->tail_worker == NULL || s->dynamic.writer == NULL || s->backings == NULL ||
        s->differencing.target.writer != NULL || !s->leaf->shrink_enabled ||
        !s->leaf->exclusive_ntfs || s->leaf->handle == NULL || s->leaf->object == NULL ||
        s->dynamic.binding.target != &s->leaf->storage ||
        s->leaf->storage.context != s->leaf || s->leaf->storage.flush_scope != VHD_FLUSH_HOST ||
        s->leaf->storage.set_length == NULL)
        return STATUS_NOT_SUPPORTED;
    if (tail_blocked(s)) {
        out->engine.status = VHD_INVALID_ARGUMENT;
        return STATUS_FILE_INVALID;
    }
    /* Reject unknown/inconsistent recovery input without even a native query. */
    if ((recovery != VHD_COMPACTION_NONE_AFFIRMED && recovery != VHD_COMPACTION_RANGES_AFFIRMED) ||
        (recovery == VHD_COMPACTION_NONE_AFFIRMED && (ranges != NULL || count != 0)) ||
        (recovery == VHD_COMPACTION_RANGES_AFFIRMED && (ranges == NULL || count == 0)) ||
        count > VHD_TAIL_MAX_RECOVERY_RANGES)
        return STATUS_NOT_SUPPORTED;
    status = vhd_sparse_writer_get_info(s->dynamic.writer, &validated);
    if (status != VHD_OK) {
        out->engine.status = status;
        return vhd_kernel_writable_status(s, status);
    }
    vhd_kernel_chain_reset(s->backings);
    status = vhd_storage_get_length(&s->leaf->storage, &length);
    if (status != VHD_OK) {
        NTSTATUS failed = vhd_kernel_writable_status(s, status);
        s->tail_failed = TRUE; /* Admission observation itself can freeze the adapter. */
        out->engine.status = status;
        return failed;
    }
    out->eof_before = length;
    out->allocation_before = s->leaf->allocation_size;
    out->allocation_before_valid = (uint32_t)s->leaf->allocation_valid;
    out->engine = vhd_tail_maintenance_trim(&s->dynamic, &allocator, recovery, ranges, count);
    status = out->engine.status;
    if (status == VHD_OK) {
        out->eof_after = s->leaf->write_limit;
        out->eof_after_valid = 1;
        out->allocation_after = s->leaf->allocation_size;
        out->allocation_after_valid = (uint32_t)s->leaf->allocation_valid;
        if (out->allocation_before_valid && out->allocation_after_valid &&
            out->allocation_before > out->allocation_after)
            out->allocation_reduced_bytes = out->allocation_before - out->allocation_after;
    }
    /* Never query, repair or retry after an error. P8 retains its terminal
     * writer cause; the native adapter independently freezes uncertain I/O. */
    return vhd_kernel_writable_status(s, status);
#else
    UNREFERENCED_PARAMETER(s); UNREFERENCED_PARAMETER(recovery); UNREFERENCED_PARAMETER(ranges);
    UNREFERENCED_PARAMETER(count); UNREFERENCED_PARAMETER(out);
    return STATUS_NOT_SUPPORTED;
#endif
}
void vhd_kernel_writable_close(vhd_kernel_writable **owner)
{
    vhd_kernel_writable *s;
    if (owner == NULL || *owner == NULL) return;
    s = *owner;
#if VHD_KERNEL_AUTOMATIC_HOST_RECLAIM
    if (s->zero_candidates != NULL) vhd_kernel_deallocate(NULL, s->zero_candidates);
#endif
    vhd_fixed_image_close(&s->image); /* Never flush/retry a failed session. */
    vhd_dynamic_image_close(&s->dynamic);
    vhd_differencing_image_close(&s->differencing);
    vhd_kernel_chain_close(&s->backings);
    ExFreePoolWithTag(s, VHD_POOL_TAG);
    *owner = NULL;
}

NTSTATUS vhd_kernel_writable_open_ram(vhd_kernel_storage *leaf, uint64_t limit, uint64_t physical_limit,
    vhd_kernel_chain **source_owner, const vhd_ro_member *member, const vhd_ro_chain_host *host,
    vhd_kernel_writable **owner, vhd_fixed_info *info)
{
    vhd_allocator allocator = {NULL, vhd_kernel_allocate, vhd_kernel_deallocate};
    vhd_kernel_writable *s;
    vhd_status status;
    NTSTATUS result;
    if (leaf == NULL || source_owner == NULL || *source_owner == NULL || member == NULL ||
        member->storage != &leaf->storage || host == NULL || host->context != *source_owner ||
        owner == NULL || *owner != NULL || info == NULL) return STATUS_INVALID_PARAMETER;
    s = ExAllocatePoolZero(PagedPool, sizeof(*s), VHD_POOL_TAG);
    if (s == NULL) return STATUS_INSUFFICIENT_RESOURCES;
    s->leaf = leaf;
#if VHD_KERNEL_PRIVATE_RAM_RECLAIM
    if (leaf->storage.set_length != NULL) {
        status = vhd_dynamic_image_open_resizable_ram(&s->dynamic, &leaf->storage, &allocator,
            limit, s, s, physical_limit);
    } else
#endif
    {
        status = vhd_fixed_image_open_volatile(&s->image, &leaf->storage, &allocator, limit);
        if (status == VHD_NOT_SUPPORTED)
            status = vhd_dynamic_image_open_volatile(&s->dynamic, &leaf->storage, &allocator,
                limit, s, s, physical_limit);
        if (status == VHD_NOT_SUPPORTED)
            status = vhd_differencing_image_open_volatile(&s->differencing, member, host,
                &allocator, limit, *source_owner, s, physical_limit);
    }
    result = vhd_kernel_chain_status(*source_owner, status);
    if (!NT_SUCCESS(result)) { vhd_kernel_writable_close(&s); return result; }
#if VHD_KERNEL_EXTENDED_ZERO && !VHD_KERNEL_MOUNTED_DISCARD
    s->mounted_discard = (BOOLEAN)(s->dynamic.writer != NULL);
#endif
    *info = s->differencing.target.writer != NULL ? s->differencing.target.info :
            s->dynamic.writer != NULL ? s->dynamic.info : s->image.info;
    if (s->differencing.target.writer != NULL) {
        s->backings = *source_owner; *source_owner = NULL; /* One owning pointer after publication. */
    } else vhd_kernel_chain_close(source_owner); /* Standalone preload pins need not survive. */
    *owner = s; return STATUS_SUCCESS;
}
BOOLEAN vhd_kernel_writable_sparse(const vhd_kernel_writable *s)
{ return s->dynamic.writer != NULL || s->differencing.target.writer != NULL; }

#if VHD_KERNEL_TAIL_QUALIFICATION
#include "tail_qualification_impl.h"
#endif
