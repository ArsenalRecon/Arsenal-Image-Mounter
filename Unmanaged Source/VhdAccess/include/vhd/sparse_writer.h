#ifndef VHD_SPARSE_WRITER_H
#define VHD_SPARSE_WRITER_H
#include "vhd/chain.h"
#ifdef __cplusplus
extern "C" {
#endif

typedef struct vhd_sparse_writer vhd_sparse_writer;
typedef enum vhd_sparse_writer_state {
    VHD_SPARSE_WRITER_STATE_NONE = 0, VHD_SPARSE_WRITER_READY,
    VHD_SPARSE_WRITER_DIRTY, VHD_SPARSE_WRITER_FAILED
} vhd_sparse_writer_state;
typedef enum vhd_sparse_writer_operation {
    VHD_SPARSE_WRITER_OPERATION_NONE = 0, VHD_SPARSE_WRITER_OPEN,
    VHD_SPARSE_WRITER_INFO, VHD_SPARSE_WRITER_READ,
    VHD_SPARSE_WRITER_WRITE, VHD_SPARSE_WRITER_FLUSH, VHD_SPARSE_WRITER_ZERO,
    VHD_SPARSE_WRITER_RETIRE_ZERO_BLOCK, VHD_SPARSE_WRITER_WRITE_ZERO_AWARE
} vhd_sparse_writer_operation;
typedef enum vhd_sparse_writer_check {
    VHD_SPARSE_WRITER_CHECK_NONE = 0,
    VHD_SPARSE_WRITER_CHECK_ARGUMENT, VHD_SPARSE_WRITER_CHECK_OWNER_AUTHORIZATION,
    VHD_SPARSE_WRITER_CHECK_BINDING, VHD_SPARSE_WRITER_CHECK_STORAGE,
    VHD_SPARSE_WRITER_CHECK_STORAGE_CONTRACT, VHD_SPARSE_WRITER_CHECK_FLUSH_SCOPE,
    VHD_SPARSE_WRITER_CHECK_TARGET_ADMISSION, VHD_SPARSE_WRITER_CHECK_ANCESTOR_ADMISSION,
    VHD_SPARSE_WRITER_CHECK_SAVED_STATE, VHD_SPARSE_WRITER_CHECK_CLEAR_SECTOR_NONZERO,
    VHD_SPARSE_WRITER_CHECK_TARGET_SCAN, VHD_SPARSE_WRITER_CHECK_RANGE,
    VHD_SPARSE_WRITER_CHECK_RESOURCE_LIMIT, VHD_SPARSE_WRITER_CHECK_ADDRESSABILITY,
    VHD_SPARSE_WRITER_CHECK_ALLOCATION, VHD_SPARSE_WRITER_CHECK_READ,
    VHD_SPARSE_WRITER_CHECK_PLAN_READ, VHD_SPARSE_WRITER_CHECK_SOURCE_READ,
    VHD_SPARSE_WRITER_CHECK_WRITE, VHD_SPARSE_WRITER_CHECK_PUBLICATION_SHORT,
    VHD_SPARSE_WRITER_CHECK_PUBLICATION, VHD_SPARSE_WRITER_CHECK_FLUSH,
    VHD_SPARSE_WRITER_CHECK_BACKEND_CONTRACT, VHD_SPARSE_WRITER_CHECK_SESSION_FAILED
} vhd_sparse_writer_check;
typedef enum vhd_sparse_writer_phase {
    VHD_SPARSE_WRITER_PHASE_NONE = 0, VHD_SPARSE_WRITER_ARGUMENT,
    VHD_SPARSE_WRITER_ANCESTOR_ADMISSION, VHD_SPARSE_WRITER_TARGET_ADMISSION,
    VHD_SPARSE_WRITER_TARGET_SCAN, VHD_SPARSE_WRITER_ALLOCATION,
    VHD_SPARSE_WRITER_PLAN, VHD_SPARSE_WRITER_ASSEMBLE,
    VHD_SPARSE_WRITER_IN_PLACE, VHD_SPARSE_WRITER_BASELINE_FLUSH,
    VHD_SPARSE_WRITER_STAGE_BITMAP, VHD_SPARSE_WRITER_STAGE_DATA,
    VHD_SPARSE_WRITER_STAGE_FOOTER, VHD_SPARSE_WRITER_VERIFY_LENGTH,
    VHD_SPARSE_WRITER_PREPARATION_FLUSH, VHD_SPARSE_WRITER_BAT_PUBLICATION,
    VHD_SPARSE_WRITER_PUBLICATION_FLUSH, VHD_SPARSE_WRITER_EXPOSE,
    VHD_SPARSE_WRITER_PUBLIC_READ, VHD_SPARSE_WRITER_PUBLIC_FLUSH,
    VHD_SPARSE_WRITER_BITMAP_CLEAR_PUBLICATION
} vhd_sparse_writer_phase;
typedef enum vhd_sparse_writer_field {
    VHD_SPARSE_WRITER_FIELD_NONE = 0, VHD_SPARSE_WRITER_FIELD_OUTPUT,
    VHD_SPARSE_WRITER_FIELD_STORAGE, VHD_SPARSE_WRITER_FIELD_OPTIONS,
    VHD_SPARSE_WRITER_FIELD_ALLOCATOR, VHD_SPARSE_WRITER_FIELD_BINDING,
    VHD_SPARSE_WRITER_FIELD_BUFFER, VHD_SPARSE_WRITER_FIELD_DISK_TYPE,
    VHD_SPARSE_WRITER_FIELD_MUTATION_AUTHORIZED, VHD_SPARSE_WRITER_FIELD_RELATIONSHIPS_SAFE,
    VHD_SPARSE_WRITER_FIELD_STORAGE_CONTRACT, VHD_SPARSE_WRITER_FIELD_BARRIER_CONTRACT,
    VHD_SPARSE_WRITER_FIELD_FLUSH_SCOPE, VHD_SPARSE_WRITER_FIELD_MAX_TRANSFER,
    VHD_SPARSE_WRITER_FIELD_MAX_VIRTUAL_SIZE, VHD_SPARSE_WRITER_FIELD_MAX_BLOCK_SIZE,
    VHD_SPARSE_WRITER_FIELD_MAX_BAT_ENTRIES, VHD_SPARSE_WRITER_FIELD_MAX_ALLOCATED_EXTENTS,
    VHD_SPARSE_WRITER_FIELD_MAX_LOCATOR_PAYLOAD_BYTES, VHD_SPARSE_WRITER_FIELD_MAX_PARENT_LINKS,
    VHD_SPARSE_WRITER_FIELD_MAX_WRITER_BYTES, VHD_SPARSE_WRITER_FIELD_MAX_TOTAL_BYTES,
    VHD_SPARSE_WRITER_FIELD_MAX_REQUEST_BYTES, VHD_SPARSE_WRITER_FIELD_MAX_REQUEST_BLOCKS,
    VHD_SPARSE_WRITER_FIELD_MAX_TARGET_SCAN_BYTES, VHD_SPARSE_WRITER_FIELD_MAX_PHYSICAL_LENGTH,
    VHD_SPARSE_WRITER_FIELD_MAX_REQUEST_APPEND_BYTES, VHD_SPARSE_WRITER_FIELD_MAX_SESSION_APPEND_BYTES,
    VHD_SPARSE_WRITER_FIELD_BAT_ADDRESS, VHD_SPARSE_WRITER_FIELD_STAGED_UNITS,
    VHD_SPARSE_WRITER_FIELD_RETIRED_UNITS
} vhd_sparse_writer_field;
typedef enum vhd_sparse_writer_reason {
    VHD_SPARSE_WRITER_REASON_NONE = 0, VHD_SPARSE_WRITER_REASON_OVERFLOW,
    VHD_SPARSE_WRITER_REASON_EOF, VHD_SPARSE_WRITER_REASON_DESCRIPTOR,
    VHD_SPARSE_WRITER_REASON_CALLBACK_RESULT, VHD_SPARSE_WRITER_REASON_PREMATURE_EOF,
    VHD_SPARSE_WRITER_REASON_SHORT_PARENT, VHD_SPARSE_WRITER_REASON_LENGTH_MISMATCH,
    VHD_SPARSE_WRITER_REASON_BITMAP_MISMATCH
} vhd_sparse_writer_reason;
typedef enum vhd_sparse_writer_mapping {
    VHD_SPARSE_WRITER_NO_NEW_CHANGE = 0, VHD_SPARSE_WRITER_ORDINARY_OVERWRITE,
    VHD_SPARSE_WRITER_OLD_MAPPING_RETAINED, VHD_SPARSE_WRITER_PUBLICATION_INDETERMINATE,
    VHD_SPARSE_WRITER_LIVE_NEW_MAPPING, VHD_SPARSE_WRITER_COMPLETED_NEW_MAPPING
} vhd_sparse_writer_mapping;
typedef enum vhd_sparse_writer_trailer {
    VHD_SPARSE_WRITER_TRAILER_NONE = 0, VHD_SPARSE_WRITER_PRIOR_ESTABLISHED,
    VHD_SPARSE_WRITER_APPEND_TRAILER_UNCERTAIN, VHD_SPARSE_WRITER_NEW_TRAILER_CONFIRMED,
    VHD_SPARSE_WRITER_NEW_TRAILER_SCOPE_ESTABLISHED
} vhd_sparse_writer_trailer;
typedef enum vhd_sparse_writer_persistence {
    VHD_SPARSE_WRITER_NO_NEW_CLAIM = 0, VHD_SPARSE_WRITER_PENDING_FLUSH,
    VHD_SPARSE_WRITER_SELECTED_SCOPE_ESTABLISHED, VHD_SPARSE_WRITER_INDETERMINATE
} vhd_sparse_writer_persistence;
typedef enum vhd_sparse_writer_contract {
    VHD_SPARSE_WRITER_CONTRACT_NONE = 0, VHD_SPARSE_WRITER_TRUSTED,
    VHD_SPARSE_WRITER_UNTRUSTED
} vhd_sparse_writer_contract;

#define VHD_SPARSE_WRITER_ORDERED_APPEND_V1 1u
#define VHD_SPARSE_WRITER_ORDERED_REPLACEMENT_BARRIERS_V1 1u
/* Owner-established actual identities, never UUID/path/descriptor inference.
 * ancestors is NULL for type 3. For type 4 it names an existing CH-style binding
 * with zero or more ancestor overlays (base-nearest order); depth zero is valid.
 * The target is NOT in that immutable chain. Keep all inputs alive, stable and
 * serialized through close. Revoke on any ownership loss; never reuse a live
 * generation. Acknowledgements cannot discover preserved dormant descendants. */
typedef struct vhd_sparse_writer_binding {
    const vhd_storage *target;
    const void *target_identity, *identity_domain;
    const vhd_chain_binding *ancestors;
    uint64_t generation;
    vhd_binding_state state;
} vhd_sparse_writer_binding;
typedef struct vhd_sparse_writer_options {
    uint32_t disk_type; /* Exactly 3 (standalone) or 4 (explicit leaf). */
    uint32_t mutation_authorized, relationships_safe; /* Exactly 1. */
    uint32_t storage_contract, barrier_contract; /* Named V1 acknowledgements. */
    vhd_flush_scope accepted_flush_scope; /* Exact match; never strength ordering. */
    uint64_t max_virtual_size;
    uint32_t max_block_size, max_bat_entries, max_allocated_extents;
    uint64_t max_locator_payload_bytes;
    size_t max_parent_links;
    uint64_t max_writer_bytes, max_total_bytes, max_request_bytes;
    size_t max_request_blocks;
    uint64_t max_target_scan_bytes, max_physical_length;
    uint64_t max_request_append_bytes, max_session_append_bytes;
    vhd_chain_options ancestors; /* Independent CH limits; allocator overridden. */
    vhd_allocator allocator;
    /* Ordinary type-3 HOST WRITE may mark initialized guest sectors present
     * when staging a replacement. Zero selects the original sparse policy. */
    uint32_t initialize_write_blocks;
} vhd_sparse_writer_options;
typedef struct vhd_sparse_writer_accounting {
    uint64_t owned_retained, owned_peak, aggregate_retained, aggregate_peak, base_bytes;
    uint64_t scan_reserved, scan_read, session_append, established_length, original_length;
    uint64_t staged_units, retired_units;
    uint32_t live_mappings;
} vhd_sparse_writer_accounting;
typedef enum vhd_sparse_writer_unit_mode {
    VHD_SPARSE_WRITER_UNIT_NONE = 0, VHD_SPARSE_WRITER_UNIT_NO_OP,
    VHD_SPARSE_WRITER_UNIT_REPLACE, VHD_SPARSE_WRITER_UNIT_REMOVE,
    VHD_SPARSE_WRITER_UNIT_CLEAR_BITMAP
} vhd_sparse_writer_unit_mode;
typedef enum vhd_sparse_writer_retirement {
    VHD_SPARSE_WRITER_RETIREMENT_NONE = 0, VHD_SPARSE_WRITER_RETIREMENT_COMPLETED,
    VHD_SPARSE_WRITER_RETIREMENT_UNCERTAIN
} vhd_sparse_writer_retirement;
typedef enum vhd_sparse_writer_reclamation {
    VHD_SPARSE_WRITER_RECLAMATION_UNSUPPORTED = 0
} vhd_sparse_writer_reclamation;
/* Capability of this API profile, never an attempted physical operation.
 * Invalid-session results also carry UNSUPPORTED/false/zero. */
typedef struct vhd_sparse_writer_zero_result {
    vhd_status status;
    size_t logical_transferred;
    vhd_sparse_writer_reclamation reclamation_support;
    uint32_t reclamation_attempted;
    uint64_t reclaimed_bytes;
} vhd_sparse_writer_zero_result;
typedef struct vhd_sparse_writer_record {
    vhd_status status;
    vhd_sparse_writer_check check;
    vhd_sparse_writer_operation operation;
    vhd_sparse_writer_phase phase;
    vhd_sparse_writer_field field;
    vhd_sparse_writer_reason reason;
    vhd_sparse_writer_state state_before, state_after;
    vhd_flush_scope selected_scope, advertised_scope;
    vhd_dynamic_check dynamic_check;
    vhd_differencing_check differencing_check;
    vhd_chain_open_result ancestor_result;
    size_t member_index, block_index, sector_index; /* SIZE_MAX = absent. */
    uint64_t offset, length, unit_offset, unit_length;
    size_t logical_transferred, completed_units, physical_prefix;
    uint32_t request_effect_attempted, unit_write_issued, unit_flush_issued, publication_issued;
    uint64_t callback_offset;
    size_t callback_length;
    vhd_io_result underlying; /* Checked result, not discarded malformed raw data. */
    uint32_t ancestor_logical_range, ancestor_bitmap; /* Base reader range is logical. */
    uint32_t old_bat, new_bat;
    uint64_t bat_offset, old_extent, replacement_extent, extent_bytes;
    uint64_t old_eof, planned_eof, verified_eof;
    uint32_t length_verified;
    uint32_t barriers; /* bit 0 baseline, 1 preparation, 2 publication, 3 public */
    size_t barrier_logical_prefix[4]; /* Earlier request prefix covered by each. */
    uint32_t prior_barriers;
    size_t prior_barrier_block, prior_barrier_logical_prefix[4];
    uint64_t request_append, limit, requirement;
    uint32_t requirement_overflow, observed_saved_state;
    vhd_sparse_writer_contract contract;
    vhd_sparse_writer_mapping mapping;
    vhd_sparse_writer_trailer trailer;
    vhd_sparse_writer_persistence persistence;
    vhd_sparse_writer_accounting accounting;
    vhd_sparse_writer_unit_mode zero_mode;
    vhd_sparse_writer_retirement retirement;
    vhd_sparse_writer_reclamation reclamation_support;
    uint32_t reclamation_attempted;
    uint64_t reclaimed_bytes;
} vhd_sparse_writer_record;
typedef struct vhd_sparse_writer_diagnostics {
    vhd_sparse_writer_state state;
    uint32_t terminal_present;
    vhd_sparse_writer_accounting accounting;
    vhd_sparse_writer_record last_operation, terminal_cause;
} vhd_sparse_writer_diagnostics;
typedef struct vhd_sparse_writer_info {
    vhd_dynamic_info target;
    size_t parent_links;
    vhd_sparse_writer_accounting accounting;
} vhd_sparse_writer_info;

/* SW01-SW14. No output-slot overwrite. No mutation at admission, no runtime
 * writer allocation. Owner serializes ALL target/ancestor/binding/borrower uses;
 * no reentry or hidden locking. Inputs/buffers/outputs must not overlap sessions,
 * bindings/descriptors/backing bytes or one another. The owner qualifies the
 * append contract, including max_physical_length <= backend address ceiling.
 * Flags/acknowledgements alone prove neither ordering nor publication atomicity.
 * Borrow the target, base, ancestors and bindings; never close their owners.
 * Limits are explicit; see SW12 for positive versus useful zero usage caps. */
vhd_sparse_writer_record vhd_sparse_writer_open(const vhd_storage *,
    const vhd_sparse_writer_binding *, const vhd_sparse_writer_options *, vhd_sparse_writer **);
/* Cached info; full binding/descriptor validation, no I/O; unchanged on failure. */
vhd_status vhd_sparse_writer_get_info(vhd_sparse_writer *, vhd_sparse_writer_info *);
/* Reads clip at virtual EOF. Ordinary errors nonterminal, contract/binding errors
 * terminal. Writes reject the whole out-of-range request before I/O. Replacement
 * progress is exposed only after its publication flush; ordinary prefixes count.
 * Presence changes append a full extent + copied footer with three mandatory
 * barriers. In-place writes never implicitly flush; replacement barriers also
 * cover earlier serialized target writes. No retry, rollback or reclamation. */
vhd_io_result vhd_sparse_writer_read_at(vhd_sparse_writer *, uint64_t, void *, size_t);
vhd_io_result vhd_sparse_writer_write_at(vhd_sparse_writer *, uint64_t, const void *, size_t);
/* Opt-in WRITE planning for standalone type 3; ordinary WRITE is unchanged.
 * A zero-only intersection with absent/all-clear sectors is a logical no-op.
 * An allocated unit may write in place when every touched clear-sector portion
 * receives only zeros. Complete 512-byte zero-filled sectors have their presence
 * bits cleared; partial sectors are excluded from clearing. For in-place units, first
 * write the payload, establish it with baseline flush, publish one batched bitmap
 * range, then publication flush. Confirmed payload prefixes/completed units remain
 * counted if later bitmap work fails; errors after effects are terminal. No bitmap
 * update follows a failed payload write. Replacement prepares the zero-sector
 * bitmap and full payload before BAT publication, retaining all three barriers.
 * If incremental clearing removes all valid presence bits, ignoring padding,
 * retire that BAT entry with the shared baseline/BAT/publication protocol and
 * no payload reread. Reserve its mapping/count change during whole-request
 * preflight; adopt cached absence/retirement only after BAT publication flush.
 * Confirmed payload progress survives retirement failure. Already-clear no-op
 * units stay no-ops; explicit full-block scanning remains available as fallback.
 * Whole-request range/byte/block/append/mapping limits still apply before effects;
 * append is charged only for replacements. No-op progress makes no new persistence
 * claim and preserves Ready/Dirty; in-place prefixes and replacement completion
 * retain WRITE semantics. A no-op prefix alone is not a request effect.
 * Type 4 and requests touching a short final block return NOT_SUPPORTED before
 * I/O; a live compaction borrower rejects before I/O. Failed/binding precedence,
 * serialized ownership and buffer restrictions are unchanged. No runtime
 * allocation, physical reclaim, reuse or resize. */
vhd_io_result vhd_sparse_writer_write_zero_aware_at(vhd_sparse_writer *, uint64_t, const void *, size_t);
/* Z01-Z14: sparse-leaf byte-granular logical zero, whole-request EOF rejection.
 * No in-place ZERO payload writes: admitted dynamic absent/clear ranges are
 * no-ops; changed partial blocks and every child unit use full replacement.
 * Only fully covered allocated dynamic blocks wholly inside capacity remove
 * their BAT mapping, with baseline and publication barriers. No reclaim, reuse,
 * truncate, ancestor mutation or implicit close flush. Changed-unit progress
 * follows publication flush. Completed no-op prefixes survive source errors;
 * an error after any request effect is terminal. See zero-deallocation-policy.
 * Fixed logical zero remains ordinary P5 writes; no fixed ZERO entry point. */
vhd_sparse_writer_zero_result vhd_sparse_writer_zero_at(vhd_sparse_writer *, uint64_t, size_t);
typedef struct vhd_sparse_writer_retire_zero_result {
    vhd_status status;
    uint32_t retired;
    uint64_t inspected_bytes; /* Confirmed physical payload reads, including failure prefixes. */
} vhd_sparse_writer_retire_zero_result;
/* Explicit opt-in maintenance, never called implicitly by WRITE/ZERO. block_index
 * names one allocated standalone type-3 block wholly inside virtual capacity.
 * A missing mapping or any nonzero physical payload returns OK, retired=0.
 * Type 4 and short final blocks return NOT_SUPPORTED; invalid indexes reject.
 * Inspect all payload bytes, regardless of presence, in <=64-KiB reads split by
 * the storage transfer bound, using existing writer scratch; no allocation.
 * Total payload reads are bounded by the admitted block size. On all-zero data,
 * reuse ZERO's baseline/BAT/publication barriers; adopt cached absence only
 * after publication flush. Never resize, reuse the old extent or report physical
 * space recovery. logical_transferred stays zero: this operation writes no guest
 * bytes. Existing serialized ownership and Failed rules apply. A live compaction
 * borrower rejects before I/O; close it before invoking this operation. */
vhd_sparse_writer_retire_zero_result vhd_sparse_writer_retire_zero_block(vhd_sparse_writer *, uint64_t block_index);
vhd_status vhd_sparse_writer_flush(vhd_sparse_writer *);
/* Failed allows only diagnostics/close. Queries never alter either record. */
vhd_status vhd_sparse_writer_get_diagnostics(const vhd_sparse_writer *, vhd_sparse_writer_diagnostics *);
/* Null owner is harmless; frees only owned state, safe after revocation, no I/O. */
vhd_status vhd_sparse_writer_close(vhd_sparse_writer **);
#ifdef __cplusplus
}
#endif
#endif
