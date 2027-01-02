/* Kernel bridge for ZERO ranges that exceed the public transfer budget but
 * fit in one allocation block. Reuse the ordinary ZERO planner, writer-owned
 * scratch, and the same replacement and BAT publication transactions. */
#include "sparse_writer_block_zero.h"

vhd_sparse_writer_zero_result vhd_sparse_writer_zero_in_block(vhd_sparse_writer *w,
                                                             uint64_t off, size_t n)
{
    vhd_sparse_writer_zero_result out = {VHD_INVALID_ARGUMENT, 0, SW(RECLAMATION_UNSUPPORTED), 0, 0};
    vhd_sparse_writer_record r;
    size_t count;
    if (w == NULL) return out;
    begin(w, &r, SW(ZERO));
    if (gate(w, &r)) { out.status = r.status; return out; }
    r.offset = off; r.length = n;
    if (!live(w, &r)) goto done;
    if (w->options.disk_type != 3) {
        reject(&r, VHD_NOT_SUPPORTED, SW(CHECK_ARGUMENT), SW(FIELD_DISK_TYPE)); goto done;
    }
    if (w->compaction_owner != NULL ||
        (w->admitted.set_length != NULL && w->admitted.flush_scope != VHD_FLUSH_VOLATILE &&
         !w->options.initialize_write_blocks)) {
        reject(&r, VHD_NOT_SUPPORTED, SW(CHECK_ARGUMENT), SW(FIELD_BINDING)); goto done;
    }
    if (n == 0) { reject(&r, VHD_INVALID_ARGUMENT, SW(CHECK_ARGUMENT), SW(FIELD_MAX_REQUEST_BYTES)); goto done; }
    if (off > w->info.footer.virtual_size || n > w->info.footer.virtual_size - off) {
        reject(&r, VHD_OUT_OF_RANGE, SW(CHECK_RANGE), SW(FIELD_NONE)); r.reason = SW(REASON_EOF); goto done;
    }
    if (!limit(&r, w->info.block_size, VHD_SPARSE_ZERO_MAX_BLOCK_SIZE, SW(FIELD_MAX_BLOCK_SIZE)) ||
        !limit(&r, n, w->info.block_size - off % w->info.block_size, SW(FIELD_MAX_REQUEST_BYTES)) ||
        !zero_plan(w, &r, off, n, &count)) goto done;
    const plan_unit *p = &w->plan[0];
    unit(w, &r, p);
    if (p->zero_mode == SW(UNIT_REPLACE)) {
        (void)replace(w, &r, p, NULL);
    } else {
        /* zero_plan checked retirement accounting before any storage effects. */
        if (p->zero_mode == SW(UNIT_REMOVE) &&
            !retire_zero_mapping(w, &r, p->block, w->diagnostics.accounting.retired_units + 1)) goto done;
        r.phase = SW(EXPOSE); r.logical_transferred = n; r.completed_units = 1;
    }
done:
    out.status = finish(w, &r); out.logical_transferred = r.logical_transferred;
    return out;
}
