#include "parent_view.h"

vhd_status vhd_parent_view_get_info(const vhd_parent_view *p, vhd_parent_info *out)
{
    vhd_parent_info info;
    vhd_status status;
    if (p == NULL || out == NULL) return VHD_INVALID_ARGUMENT;
    if (p->kind == PARENT_FIXED) {
        status = vhd_fixed_reader_get_info(p->reader.fixed, &info.footer);
    } else if (p->kind == PARENT_DYNAMIC) {
        vhd_dynamic_info dynamic;
        status = vhd_dynamic_reader_get_info(p->reader.dynamic, &dynamic);
        if (status == VHD_OK) info.footer = dynamic.footer;
    } else return VHD_NOT_SUPPORTED;
    if (status != VHD_OK) return status;
    info.committed_metadata_bytes = p->committed_bytes;
    *out = info;
    return VHD_OK;
}

vhd_io_result vhd_parent_read(const vhd_parent_view *p, uint64_t off, void *b, size_t n)
{
    if (p->kind == PARENT_FIXED)
        return vhd_fixed_reader_read_at(p->reader.fixed, off, b, n);
    /* No arbitrary callback: dispatch only to the admitted type-3 session. */
    return vhd_dynamic_reader_read_at(p->reader.dynamic, off, b, n);
}
