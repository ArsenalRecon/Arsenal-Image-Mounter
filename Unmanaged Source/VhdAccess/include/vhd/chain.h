#ifndef VHD_CHAIN_H
#define VHD_CHAIN_H
#include "vhd/differencing.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct vhd_chain_reader vhd_chain_reader;
typedef struct vhd_chain_overlay {
    const vhd_storage *storage;
    const void *object_identity;
} vhd_chain_overlay;

/* CH04-CH07: one owner establishes actual object identity and stabilizes and
 * serializes ALL members, the base session and other borrowers. Tokens are
 * non-NULL interned identities in one non-NULL domain; equality means the same
 * backing object, including aliases/wrappers. UUIDs and paths are not tokens.
 * Merely setting STABLE does not establish those host facts.
 * Keep this record, the array, tokens, descriptors/contexts and base alive until
 * chain close. Any association/state/generation change invalidates the chain.
 * Revoke on lost ownership, replacement or content/length/capability change.
 * No rebind or generation reuse while an old chain can refer to the binding.
 * Revocation permits close, not early destruction. No host time is supplied. */
typedef struct vhd_chain_binding {
    const vhd_parent_view *base;
    const vhd_chain_overlay *overlays;
    size_t parent_links;
    const void *identity_domain;
    const void *base_identity;
    uint64_t generation;
    vhd_binding_state state;
} vhd_chain_binding;

typedef struct vhd_chain_options {
    size_t max_parent_links; /* Positive. D overlays/links, M=D+1 images. */
    size_t max_metadata_bytes; /* Positive whole-chain peak, base included once. */
    uint64_t max_virtual_size;
    uint32_t max_block_size;
    uint32_t max_bat_entries;       /* Each new overlay. */
    uint32_t max_allocated_extents; /* Each new overlay; zero permits none. */
    uint64_t max_locator_payload_bytes; /* Each new overlay's declared Lengths. */
    uint64_t max_total_bat_entries; /* Totals cover new overlays, not the base. */
    uint64_t max_total_allocated_extents;
    uint64_t max_total_locator_payload_bytes;
    vhd_allocator allocator;
} vhd_chain_options;

typedef enum vhd_chain_check {
    VHD_CHAIN_CHECK_NONE = 0,
    VHD_CHAIN_CHECK_ARGUMENT,
    VHD_CHAIN_CHECK_DEPTH,
    VHD_CHAIN_CHECK_BINDING,
    VHD_CHAIN_CHECK_IDENTITY,
    VHD_CHAIN_CHECK_BASE,
    VHD_CHAIN_CHECK_RESOURCE_LIMIT,
    VHD_CHAIN_CHECK_ALLOCATION,
    VHD_CHAIN_CHECK_MEMBER
} vhd_chain_check;
typedef struct vhd_chain_open_result {
    vhd_status status;
    vhd_chain_check check;
    size_t member_index; /* 0=base, 1..D=overlays; SIZE_MAX=whole chain/none. */
    vhd_differencing_check member_check; /* DF stage for CHECK_MEMBER only. */
} vhd_chain_open_result;

typedef struct vhd_chain_info {
    vhd_fixed_info base, leaf;
    size_t parent_links, members;
    uint64_t total_bat_entries, total_allocated_extents, total_locator_payload_bytes;
    size_t base_metadata_bytes;
    size_t chain_metadata_bytes; /* Retained chain-owned requested host bytes. */
    size_t retained_metadata_bytes; /* Retained base plus retained chain. */
    size_t peak_metadata_bytes; /* Base plus maximum simultaneous chain open. */
} vhd_chain_info;

/* Approved CH01-CH14 only. Overlays are base-nearest through leaf. D must be
 * positive; base-only callers use existing readers. The base is an opaque view
 * from an admitted fixed/standalone-dynamic session, never a type-4 session or
 * arbitrary callback. Every overlay and allocated mapping validates before
 * publishing output. Failure preserves output and frees chain allocations only.
 * Borrow all storage, base and binding through close; options through open,
 * allocator context through close. Serialize operations and forbid callback
 * reentry. Inputs, outputs and buffers must not overlap each other, any session,
 * binding, descriptor/context or backing bytes. Do not overwrite a live handle.
 * Allocation limits count target-ABI requested bytes, including copied inputs
 * and frames; exclude allocator overhead, caller backing/binding and fixed stack.
 */
vhd_chain_open_result vhd_chain_reader_open(const vhd_parent_view *,
    const vhd_chain_overlay *, size_t parent_links, const vhd_chain_binding *,
    const vhd_chain_options *, vhd_chain_reader **);
/* No I/O/allocation; complete binding recheck and unchanged output on failure. */
vhd_status vhd_chain_reader_get_info(const vhd_chain_reader *, vhd_chain_info *);
/* Iterative descent; initialized-prefix/error and virtual-EOF semantics match
 * existing readers. Complete bitmap acquisition before use. No read allocation.
 * Binding is checked even for empty/EOF and fully leaf-present requests. */
vhd_io_result vhd_chain_reader_read_at(vhd_chain_reader *, uint64_t, void *, size_t);
/* Iterative free of chain state only, safe after revocation without accessing
 * borrowed inputs/base/storage. Clear owner slot; NULL *owner succeeds. Never
 * close an owner resource or issue write/flush/resize/repair/reclamation calls. */
vhd_status vhd_chain_reader_close(vhd_chain_reader **);

#ifdef __cplusplus
}
#endif
#endif
