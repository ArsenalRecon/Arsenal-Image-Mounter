#include "tail_maintenance.h"
#include "../common/sparse_writer_block_zero.h"

/* The native owner has already excluded all other worker/close activity. These
 * nonrecursive gates implement P8's nested callback/control protocol within
 * that one serialized call, including infallible failure-bookkeeping access.
 * The context is never published and storage cannot reenter this owner. */
static int enter(void *context, vhd_compaction_gate gate, uint32_t completion)
{
    unsigned *held = context;
    unsigned bit = 1u << (unsigned)gate;
    (void)completion;
    if (*held & bit) return 0;
    *held |= bit;
    return 1;
}
static void leave(void *context, vhd_compaction_gate gate)
{
    unsigned *held = context;
    *held &= ~(1u << (unsigned)gate);
}

#if VHD_KERNEL_AUTOMATIC_HOST_RECLAIM
vhd_compaction_result vhd_host_compact_image(vhd_dynamic_image *image, const vhd_allocator *allocator)
{
    vhd_sparse_writer_info info = {0};
    vhd_compaction_options options = {0};
    vhd_compaction *context = NULL;
    unsigned held = 0;
    vhd_compaction_result r = {0};
    r.status = vhd_sparse_writer_get_info(image->writer, &info);
    if (r.status != VHD_OK) return r;

    options.compaction_authorized = 1;
    options.storage_contract = VHD_COMPACTION_QUALIFIED_SHRINK_V1;
    options.accepted_flush_scope = VHD_FLUSH_HOST;
    /* The private P8 admission checks the standalone recovery contract on
     * the admitted writer and rechecks the retained metadata on this object. */
    options.recovery = VHD_COMPACTION_NONE_AFFIRMED;
    options.coordination = (vhd_compaction_coordination){&held, enter, leave};
    options.allocator = *allocator;
    options.max_owned_bytes = 40u * 1024u * 1024u;
    options.max_total_bytes = VHD_IMAGE_CHAIN_BYTES;
    options.max_scan_bytes = 2048;
    options.max_work = UINT64_C(550000000);
    options.max_copy_bytes = (uint64_t)info.target.block_size + 1024;
    options.max_pin_read_bytes = 512;
    options.max_bat_entries = VHD_HOST_RECLAIM_MAX_BAT;
    options.max_active_extents = info.target.allocated_extents > VHD_HOST_RECLAIM_MAX_EXTENTS ?
        VHD_HOST_RECLAIM_MAX_EXTENTS :
        info.target.allocated_extents ? info.target.allocated_extents : 1;
    options.max_inventory = options.max_active_extents + 16;
    options.max_pins = options.max_pin_mappings = options.max_moves = options.max_deferred = 1;
    r = vhd_compaction_open_serialized_host(image->writer, &options, &context);
    if (r.status == VHD_OK) {
        r = vhd_compaction_run(context);
        /* No pins or external coordination can outlive this worker pass. */
        (void)vhd_compaction_close(&context);
        if (r.status == VHD_OK && r.establishment_valid)
            image->info.backing_length = r.established_length;
    }
    return r;
}
#endif

vhd_status vhd_ram_compact_image(vhd_dynamic_image *image, const vhd_allocator *allocator)
{
    vhd_sparse_writer_info info = {0};
    vhd_compaction_options options = {0};
    vhd_compaction *context = NULL;
    unsigned held = 0;
    if (image == NULL || !image->zero_aware_write || !allocator || !image->binding.target ||
        image->binding.target->flush_scope != VHD_FLUSH_VOLATILE ||
        !image->binding.target->set_length || image->binding.ancestors)
        return VHD_NOT_SUPPORTED;
    vhd_status status = vhd_sparse_writer_get_info(image->writer, &info);
    if (status != VHD_OK) return status;
    if (info.target.footer.disk_type != 3 || info.parent_links || info.target.footer.saved_state)
        return VHD_NOT_SUPPORTED;

    /* Bound the synchronous pass. One tail-to-hole move plus a final trim
     * suffices for an isolated retirement. A batch can leave other holes.
     * The input template remains a separate, immutable NTFS object. */
    if (info.target.bat_entries > 262144 || info.target.allocated_extents > 65536)
        return VHD_OK;
    options.compaction_authorized = 1;
    options.storage_contract = VHD_COMPACTION_QUALIFIED_SHRINK_V1;
    options.accepted_flush_scope = VHD_FLUSH_VOLATILE;
    options.recovery = VHD_COMPACTION_NONE_AFFIRMED;
    options.coordination = (vhd_compaction_coordination){&held, enter, leave};
    options.allocator = *allocator;
    options.max_owned_bytes = 16u * 1024u * 1024u;
    options.max_total_bytes = VHD_IMAGE_CHAIN_BYTES;
    options.max_scan_bytes = 2048 + (uint64_t)info.target.bat_entries * 4;
    options.max_work = UINT64_C(160000000000); /* P8 reserves a quadratic upper bound. */
    options.max_copy_bytes = (uint64_t)info.target.block_size + 1024; /* bitmap for up to 4 MiB */
    options.max_pin_read_bytes = 512;
    options.max_bat_entries = info.target.bat_entries;
    options.max_active_extents = info.target.allocated_extents ? info.target.allocated_extents : 1;
    options.max_inventory = options.max_active_extents + 16;
    options.max_pins = options.max_pin_mappings = options.max_moves = options.max_deferred = 1;
    vhd_compaction_result r = vhd_compaction_open(image->writer, &options, &context);
    if (r.status != VHD_OK) {
        if (!r.effect_attempted && (r.check == VHD_COMPACTION_CHECK_RESOURCE_LIMIT ||
            r.check == VHD_COMPACTION_CHECK_ALLOCATION)) return VHD_OK;
        return r.status;
    }
    r = vhd_compaction_run(context);
    if (r.status == VHD_OK && r.condition == VHD_COMPACTION_BATCH_LIMIT)
        r = vhd_compaction_trim_tail(context);
    status = r.status;
    if (status == VHD_OK && r.establishment_valid)
        image->info.backing_length = r.established_length;
    /* No queued borrower or packet can retain this transient context. */
    vhd_status closed = vhd_compaction_close(&context).status;
    return status == VHD_OK ? closed : status;
}

vhd_compaction_result vhd_tail_maintenance_trim(vhd_dynamic_image *image,
    const vhd_allocator *allocator, vhd_compaction_recovery recovery,
    const vhd_compaction_range *ranges, size_t count)
{
    vhd_compaction_result result = {0};
    result.status = VHD_NOT_SUPPORTED;
    result.check = VHD_COMPACTION_CHECK_STORAGE_CONTRACT;
#if VHD_KERNEL_TAIL_MAINTENANCE
    vhd_sparse_writer_info info = {0};
    vhd_compaction_options options = {0};
    vhd_compaction *context = NULL;
    unsigned held = 0;
    if (image == NULL || allocator == NULL || image->writer == NULL) {
        result.status = VHD_INVALID_ARGUMENT;
        result.check = VHD_COMPACTION_CHECK_ARGUMENT;
        return result;
    }
    result.status = vhd_sparse_writer_get_info(image->writer, &info);
    if (result.status != VHD_OK) return result;
    result.status = VHD_NOT_SUPPORTED;
    if (info.target.footer.disk_type != 3 || info.parent_links ||
        info.target.footer.saved_state || info.target.block_size == 0 ||
        info.target.footer.virtual_size % info.target.block_size ||
        image->binding.ancestors != NULL || image->binding.target == NULL ||
        image->binding.target->flush_scope != VHD_FLUSH_HOST ||
        image->binding.target->set_length == NULL)
        return result;
    options.compaction_authorized = 1;
    options.storage_contract = VHD_COMPACTION_QUALIFIED_SHRINK_V1;
    options.accepted_flush_scope = VHD_FLUSH_HOST;
    options.recovery = recovery;
    options.recovery_ranges = ranges;
    options.recovery_count = count;
    options.coordination = (vhd_compaction_coordination){&held, enter, leave};
    options.allocator = *allocator;
    options.max_owned_bytes = 8u * 1024u * 1024u;
    options.max_total_bytes = VHD_IMAGE_CHAIN_BYTES;
    options.max_scan_bytes = 2u * 1024u * 1024u;
    options.max_work = UINT64_C(268435456);
    options.max_copy_bytes = 1; /* No relocation is ever invoked. */
    options.max_pin_read_bytes = 512;
    options.max_bat_entries = VHD_TAIL_MAX_BAT_ENTRIES;
    options.max_active_extents = VHD_TAIL_MAX_ACTIVE_EXTENTS;
    options.max_recovery_ranges = VHD_TAIL_MAX_RECOVERY_RANGES;
    options.max_inventory = 288;
    options.max_pins = options.max_pin_mappings = options.max_moves = 1;
    result = vhd_compaction_open(image->writer, &options, &context);
    if (result.status == VHD_OK) {
        result = vhd_compaction_trim_tail(context);
        /* No pins, external users or denied coordination can exist in this
         * private synchronous context. trim_tail clears busy even on failure;
         * close cannot retain the borrower and never performs storage I/O. */
        (void)vhd_compaction_close(&context);
        if (result.status == VHD_OK && result.establishment_valid)
            image->info.backing_length = result.established_length;
    }
#else
    (void)image; (void)allocator; (void)recovery; (void)ranges; (void)count;
#endif
    return result;
}
