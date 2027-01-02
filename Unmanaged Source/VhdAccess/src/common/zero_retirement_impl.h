/* Private writer extension: shares the admitted BAT, scratch and ZERO publication
 * helpers. Included by the writer's existing maintenance implementation. */
/* Caller supplies a complete standalone block whose zero result is established
 * by a logical ZERO request or by inspection, and a checked next retirement
 * count. Preserve caller guest progress; expose cache/count changes
 * only after the same two barriers and one-attempt BAT publication as ZERO. */
static int retire_zero_mapping(vhd_sparse_writer *w, vhd_sparse_writer_record *r,
                               uint64_t block_index, uint64_t retired)
{
    r->old_extent = (uint64_t)r->old_bat * 512;
    r->bat_offset = w->info.table_offset + block_index * 4;
    r->new_bat = UINT32_MAX; r->mapping = SW(OLD_MAPPING_RETAINED);
    if (!flush(w, r, SW(BASELINE_FLUSH), 0) || !publish(w, r)) {
        if (r->publication_issued) r->retirement = SW(RETIREMENT_UNCERTAIN);
        return 0;
    }
    w->bat[block_index] = UINT32_MAX;
    --w->info.allocated_extents;
    w->diagnostics.accounting.retired_units = retired;
    r->retirement = SW(RETIREMENT_COMPLETED);
    return 1;
}
static vhd_sparse_writer_retire_zero_result inspect_zero_block(
    vhd_sparse_writer *w, uint64_t block_index, int initialized_host)
{
    vhd_sparse_writer_retire_zero_result out = {VHD_INVALID_ARGUMENT, 0, 0};
    vhd_sparse_writer_record r;
    uint64_t offset, retired;
    uint32_t entry;
    if (w == NULL) return out;
    begin(w, &r, SW(RETIRE_ZERO_BLOCK));
    if (gate(w, &r)) { out.status = r.status; return out; }
    r.phase = SW(ARGUMENT);
    if (!live(w, &r)) goto done;
    if (w->compaction_owner != NULL) {
        reject(&r, VHD_INVALID_ARGUMENT, SW(CHECK_ARGUMENT), SW(FIELD_BINDING));
        goto done;
    }
    if (w->options.disk_type != 3 || (initialized_host && !w->options.initialize_write_blocks)) {
        reject(&r, VHD_NOT_SUPPORTED, SW(CHECK_ARGUMENT), SW(FIELD_DISK_TYPE));
        goto done;
    }
    if (block_index >= w->info.bat_entries ||
        !multiply(&r, block_index, w->info.block_size, &offset, SW(FIELD_BAT_ADDRESS))) {
        if (r.status == VHD_OK) reject(&r, VHD_OUT_OF_RANGE, SW(CHECK_RANGE), SW(FIELD_BAT_ADDRESS));
        goto done;
    }
    r.block_index = (size_t)block_index;
    r.offset = offset;
    if (offset >= w->info.footer.virtual_size) {
        reject(&r, VHD_OUT_OF_RANGE, SW(CHECK_RANGE), SW(FIELD_NONE));
        r.reason = SW(REASON_EOF); goto done;
    }
    uint64_t visible = w->info.footer.virtual_size - offset;
    size_t inspected = w->info.block_size;
    /* The native HOST owner may inspect a short last block. Retain its
     * mapping if even the physical tail outside guest EOF has nonzero data. */
    if (!initialized_host && inspected > visible) {
        reject(&r, VHD_NOT_SUPPORTED, SW(CHECK_RANGE), SW(FIELD_NONE));
        r.reason = SW(REASON_EOF); goto done;
    }
    entry = w->bat[block_index];
    r.old_bat = entry;
    r.mapping = SW(NO_NEW_CHANGE);
    if (entry == UINT32_MAX) goto done;
    r.phase = SW(TARGET_SCAN);
    for (size_t pos = 0; pos < inspected;) {
        size_t n = inspected - pos;
        if (n > 65536) n = 65536;
        r.sector_index = pos / 512;
        vhd_io_result read = io(w, &r, (uint64_t)entry * 512 + w->bitmap_bytes + pos,
                                w->data, NULL, n, SW(CHECK_SOURCE_READ));
        out.inspected_bytes += read.transferred;
        if (read.status != VHD_OK) goto done;
        for (size_t j = 0; j < n; ++j) if (w->data[j] != 0) goto done;
        pos += n;
    }
    /* Same one-attempt BAT publication and two barriers as whole-block ZERO.
     * No request-sized ZERO call: admitted writes may be smaller than a block. */
    if (!add(&r, w->diagnostics.accounting.retired_units, 1, &retired, SW(FIELD_RETIRED_UNITS))) goto done;
    r.unit_offset = offset; r.unit_length = visible < inspected ? (size_t)visible : inspected;
    if (!retire_zero_mapping(w, &r, block_index, retired)) goto done;
    r.completed_units = 1;
    out.retired = 1;
done:
    out.status = finish(w, &r);
    return out;
}
vhd_sparse_writer_retire_zero_result vhd_sparse_writer_retire_zero_block(
    vhd_sparse_writer *w, uint64_t block_index)
{
    return inspect_zero_block(w, block_index, 0);
}
vhd_sparse_writer_retire_zero_result vhd_sparse_writer_retire_host_zero_block(
    vhd_sparse_writer *w, uint32_t block_index)
{
    return inspect_zero_block(w, block_index, 1);
}
