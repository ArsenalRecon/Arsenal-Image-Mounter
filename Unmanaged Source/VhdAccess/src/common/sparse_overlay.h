#ifndef VHD_COMMON_SPARSE_OVERLAY_H
#define VHD_COMMON_SPARSE_OVERLAY_H
#include "vhd/differencing.h"
#include "format.h"
#include "layout.h"

typedef struct extent { uint64_t start, length; } extent;
typedef struct workspace {
    unsigned char front[512], raw[1024];
    vhd_footer footer, tail;
    vhd_dynamic_header header;
    extent metadata[12];
} workspace;

/* Private preparation, not a published/borrowable reader. The original DF
 * allocation order and workspace/session sizes remain unchanged. Success owns
 * workspace, BAT and extent inventory until the caller transfers the BAT and
 * disposes the scratch after allocating its retained session. */
typedef struct vhd_sparse_prepared {
    workspace *work;
    uint32_t *bat;
    extent *extents;
    vhd_dynamic_info info;
    uint32_t locators;
    uint64_t payload_bytes;
    size_t bitmap_bytes, bat_bytes, peak_bytes;
} vhd_sparse_prepared;

int vhd_sparse_reserve(size_t *, size_t, size_t);
vhd_differencing_open_result vhd_sparse_prepare(const vhd_storage *,
    const vhd_fixed_info *, const vhd_differencing_options *, size_t initial_bytes,
    size_t session_bytes, vhd_sparse_prepared *);
/* Resolver-only preparation. Performs type-4 structural admission and defers
 * parent UUID and capacity checks until a concrete candidate has been acquired.
 * This is private common code, not a type-4 public reader or parent factory. */
vhd_differencing_open_result vhd_sparse_prepare_unbound(const vhd_storage *,
    const vhd_differencing_options *, size_t initial_bytes, size_t session_bytes,
    vhd_sparse_prepared *);
void vhd_sparse_dispose(const vhd_allocator *, vhd_sparse_prepared *);
vhd_status vhd_sparse_record(const vhd_storage *, uint64_t, void *, size_t);
/* All arguments describe an admitted block, and remaining is positive and
 * contained in that block. The complete bitmap was acquired before this call. */
size_t vhd_sparse_presence_run(uint32_t, const unsigned char *, size_t pos,
                               size_t remaining, int *present);
#endif
