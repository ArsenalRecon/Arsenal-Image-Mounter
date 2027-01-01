#ifndef VHD_DIFFERENCING_H
#define VHD_DIFFERENCING_H

#include "vhd/dynamic.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Borrowed, immutable view embedded in an admitted type-2/type-3 session.
 * Only these factories create views. No callback-based or type-4 constructor.
 * The session, its storage and allocator outlive every use of the view.
 * Invalid/expired pointers and casts between opaque handle types are outside
 * the C API contract. Factories allocate nothing and preserve output on error. */
typedef struct vhd_parent_view vhd_parent_view;
vhd_status vhd_parent_view_from_fixed(const vhd_fixed_reader *, const vhd_parent_view **);
vhd_status vhd_parent_view_from_dynamic(vhd_dynamic_reader *, const vhd_parent_view **);

typedef struct vhd_parent_info {
    vhd_fixed_info footer;
    size_t committed_metadata_bytes; /* Actual retained requested host bytes. */
} vhd_parent_info;
vhd_status vhd_parent_view_get_info(const vhd_parent_view *, vhd_parent_info *);

typedef enum vhd_binding_state {
    VHD_BINDING_UNCONFIRMED = 0,
    VHD_BINDING_STABLE,
    VHD_BINDING_REVOKED
} vhd_binding_state;

/* Owner-held DF08 guarantee for these exact objects, separate from format UUIDs.
 * Tokens are non-NULL interned identities in one non-NULL owner domain; token
 * pointer equality means the same backing object (including different wrappers
 * or path aliases). Their numeric values/content are never interpreted.
 * The owner establishes identity and excludes external changes; setting STABLE
 * alone cannot establish those host facts. No host time is supplied or used.
 * Keep this record alive until child close. Serialize all operations, including
 * changes/revocation of this record. Any field change invalidates the child;
 * advance generation when replacing/reacquiring a binding, never reuse that
 * generation while a child can still refer to the old binding. A revoked child
 * may be closed safely. Do not free its parent, storage or binding before close.
 */
typedef struct vhd_parent_binding {
    const vhd_storage *child_storage;
    const vhd_parent_view *parent;
    const void *identity_domain;
    const void *child_identity;
    const void *parent_identity;
    uint64_t generation;
    vhd_binding_state state;
} vhd_parent_binding;

typedef struct vhd_differencing_reader vhd_differencing_reader;
typedef struct vhd_differencing_options {
    uint64_t max_virtual_size;
    uint32_t max_block_size;
    uint32_t max_bat_entries;
    uint32_t max_allocated_extents; /* Zero allows an absent child BAT. */
    uint64_t max_locator_payload_bytes; /* Total declared opaque payload bytes. */
    size_t max_metadata_bytes; /* Aggregate peak: retained parent + child peak. */
    vhd_allocator allocator;
} vhd_differencing_options;

typedef enum vhd_differencing_check {
    VHD_DIFFERENCING_CHECK_NONE = 0,
    VHD_DIFFERENCING_CHECK_ARGUMENT,
    VHD_DIFFERENCING_CHECK_BINDING,
    VHD_DIFFERENCING_CHECK_PARENT,
    VHD_DIFFERENCING_CHECK_STORAGE,
    VHD_DIFFERENCING_CHECK_LENGTH,
    VHD_DIFFERENCING_CHECK_FOOTERS,
    VHD_DIFFERENCING_CHECK_RECOVERY,
    VHD_DIFFERENCING_CHECK_DISAGREEMENT,
    VHD_DIFFERENCING_CHECK_TYPE,
    VHD_DIFFERENCING_CHECK_FOOTER_FIELDS,
    VHD_DIFFERENCING_CHECK_CAPACITY,
    VHD_DIFFERENCING_CHECK_HEADER,
    VHD_DIFFERENCING_CHECK_SENTINEL,
    VHD_DIFFERENCING_CHECK_RESERVED,
    VHD_DIFFERENCING_CHECK_PARENT_TIMESTAMP, /* Historical diagnostic value. */
    VHD_DIFFERENCING_CHECK_PARENT_UUID,
    VHD_DIFFERENCING_CHECK_PARENT_CAPACITY,
    VHD_DIFFERENCING_CHECK_BLOCK_SIZE,
    VHD_DIFFERENCING_CHECK_BAT_COVERAGE,
    VHD_DIFFERENCING_CHECK_LOCATOR,
    VHD_DIFFERENCING_CHECK_METADATA_EXTENTS,
    VHD_DIFFERENCING_CHECK_BAT,
    VHD_DIFFERENCING_CHECK_BLOCK_EXTENTS,
    VHD_DIFFERENCING_CHECK_LOCATOR_PAYLOAD,
    VHD_DIFFERENCING_CHECK_RESOURCE_LIMIT,
    VHD_DIFFERENCING_CHECK_ALLOCATION
} vhd_differencing_check;
typedef struct vhd_differencing_open_result {
    vhd_status status;
    vhd_differencing_check check;
} vhd_differencing_open_result;

typedef struct vhd_differencing_info {
    vhd_dynamic_info child; /* Same sparse-layout info representation, type 4. */
    vhd_fixed_info parent;  /* Admitted parent footer, type 2 or 3. */
    uint32_t active_locators;
    uint64_t locator_payload_bytes;
    size_t parent_metadata_bytes;
    size_t child_metadata_bytes; /* Retained child requested host bytes. */
    size_t peak_metadata_bytes;  /* Parent + child open peak, including scratch. */
} vhd_differencing_info;

/* DF01-DF14 only. Borrow child storage, parent view/session and binding through
 * close. The owner serializes child AND parent operations and prohibits callback
 * reentry. Options need live only during open; allocator context through close.
 * Output/buffer memory must not overlap any session, binding, backend, descriptor
 * or other input/output. Do not overwrite a live owning handle.
 * Publish output only after complete admission. Never write, flush, resize,
 * repair, resolve a path or close either backing store or the parent session.
 * Budgets count requested host bytes, excluding allocator overhead, caller-owned
 * storage/binding buffers and constant call stack. All limits are explicit.
 */
vhd_differencing_open_result vhd_differencing_reader_open(const vhd_storage *,
    const vhd_parent_view *, const vhd_parent_binding *,
    const vhd_differencing_options *, vhd_differencing_reader **);
/* No I/O/allocation. A changed/revoked binding fails with unchanged output. */
vhd_status vhd_differencing_reader_get_info(const vhd_differencing_reader *,
                                           vhd_differencing_info *);
/* Existing virtual EOF and initialized-prefix semantics. Absent child sectors
 * delegate to the admitted parent's logical read; never synthesize parent data
 * after an error. Entire child bitmap must be acquired before using its bits.
 * Reads use fixed session scratch and make no allocations. */
vhd_io_result vhd_differencing_reader_read_at(vhd_differencing_reader *,
                                            uint64_t, void *, size_t);
/* Release only child allocations and clear the owner slot; NULL *owner is OK.
 * Works after binding revocation without dereferencing binding or parent. */
vhd_status vhd_differencing_reader_close(vhd_differencing_reader **);

#ifdef __cplusplus
}
#endif
#endif
