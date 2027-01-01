#ifndef VHD_COMPACTION_H
#define VHD_COMPACTION_H
#include "vhd/sparse_writer.h"
#ifdef __cplusplus
extern "C" {
#endif
/* CP01-CP14. This context borrows one mutable sparse writer and its ancestry.
 * Owners must exclude all direct writer/target users for the context lifetime;
 * use the management WRITE/ZERO/FLUSH gate below. No parent view is exposed.
 * Close the context before its writer. Inputs and buffers must not alias owners.
 */
typedef struct vhd_compaction vhd_compaction;
typedef enum vhd_compaction_gate {
    VHD_COMPACTION_CONTROL = 0,
    VHD_COMPACTION_CALLBACK,
    VHD_COMPACTION_ANCESTOR
} vhd_compaction_gate;
/* Bounded, nonthrowing, owner-supplied synchronization, not storage callbacks.
 * enter returns exactly 1 on acquisition, 0 on contention. completion=1 requires
 * bounded completion access promised before each unit. Failure is terminal.
 * CONTROL completion=2 is the mandatory bounded failure-bookkeeping fallback:
 * the owner must still provide exclusive access to latch failure after revoking
 * normal coordination. It cannot issue I/O or fail. Cleanup can then use restored
 * ordinary coordination. An owner unable to supply this fallback is not admitted.
 * Gates are nonrecursive. Lock order CALLBACK/ANCESTOR then CONTROL. COMPACT
 * and pinned reads never hold CONTROL during storage I/O and release CALLBACK
 * between callbacks. The sole exception is managed WRITE/ZERO/FLUSH: after
 * excluding pins/compaction, these ordinary serialized operations hold CALLBACK
 * then CONTROL across the unchanged sparse-writer call, including backing and
 * ancestor I/O. Such callbacks must not reenter management or acquire its gates.
 * This protects the ordinary writer's shared state; it never delays a live pin.
 * leave must succeed and release all ordering.
 * The owner may schedule other threads after leave; never reenter storage while
 * a backing callback is live. All external binding changes use CONTROL too.
 */
typedef struct vhd_compaction_coordination {
    void *context;
    int (*enter)(void *, vhd_compaction_gate, uint32_t completion);
    void (*leave)(void *, vhd_compaction_gate);
} vhd_compaction_coordination;
typedef struct vhd_compaction_range {
    uint64_t offset, length;
} vhd_compaction_range;
typedef enum vhd_compaction_recovery {
    VHD_COMPACTION_RECOVERY_UNKNOWN = 0,
    VHD_COMPACTION_NONE_AFFIRMED,
    VHD_COMPACTION_RANGES_AFFIRMED
} vhd_compaction_recovery;
#define VHD_COMPACTION_QUALIFIED_SHRINK_V1 1u
/* Acknowledgement of tested CP10 range/visibility/barrier/shrink obligations,
 * not proof from flags. VOLATILE/HOST require exact matching. No atomic BAT or
 * universal crash recovery is claimed. No physical allocation measurement. */
typedef struct vhd_compaction_options {
    uint32_t compaction_authorized, storage_contract;
    vhd_flush_scope accepted_flush_scope;
    vhd_compaction_recovery recovery;
    const vhd_compaction_range *recovery_ranges;
    size_t recovery_count;
    vhd_compaction_coordination coordination;
    vhd_allocator allocator;
    uint64_t max_owned_bytes, max_total_bytes, max_scan_bytes, max_work;
    uint64_t max_copy_bytes, max_pin_read_bytes;
    size_t max_bat_entries, max_active_extents, max_recovery_ranges;
    size_t max_inventory, max_pins, max_pin_mappings, max_deferred, max_moves;
} vhd_compaction_options;
typedef enum vhd_compaction_condition {
    VHD_COMPACTION_NONE = 0,
    VHD_COMPACTION_COMPLETE,
    VHD_COMPACTION_BATCH_LIMIT,
    VHD_COMPACTION_READER_PINNED,
    VHD_COMPACTION_RECOVERY_PINNED,
    VHD_COMPACTION_COORDINATION_BUSY
} vhd_compaction_condition;
typedef enum vhd_compaction_check {
    VHD_COMPACTION_CHECK_NONE = 0,
    VHD_COMPACTION_CHECK_ARGUMENT,
    VHD_COMPACTION_CHECK_OWNER_AUTHORIZATION,
    VHD_COMPACTION_CHECK_STORAGE_CONTRACT,
    VHD_COMPACTION_CHECK_FLUSH_SCOPE,
    VHD_COMPACTION_CHECK_STORAGE,
    VHD_COMPACTION_CHECK_RECOVERY_PROTECTION,
    VHD_COMPACTION_CHECK_RECOVERY_RANGE,
    VHD_COMPACTION_CHECK_INVENTORY,
    VHD_COMPACTION_CHECK_RESOURCE_LIMIT,
    VHD_COMPACTION_CHECK_ALLOCATION,
    VHD_COMPACTION_CHECK_BINDING,
    VHD_COMPACTION_CHECK_COORDINATION,
    VHD_COMPACTION_CHECK_SOURCE_READ,
    VHD_COMPACTION_CHECK_COPY,
    VHD_COMPACTION_CHECK_FOOTER,
    VHD_COMPACTION_CHECK_TRUNCATE,
    VHD_COMPACTION_CHECK_LENGTH,
    VHD_COMPACTION_CHECK_FLUSH,
    VHD_COMPACTION_CHECK_PUBLICATION_SHORT,
    VHD_COMPACTION_CHECK_PUBLICATION,
    VHD_COMPACTION_CHECK_BACKEND_CONTRACT,
    VHD_COMPACTION_CHECK_SESSION_FAILED
} vhd_compaction_check;
typedef enum vhd_compaction_field {
    VHD_COMPACTION_FIELD_NONE = 0,
    VHD_COMPACTION_FIELD_OUTPUT,
    VHD_COMPACTION_FIELD_OPTIONS,
    VHD_COMPACTION_FIELD_BINDING,
    VHD_COMPACTION_FIELD_ALLOCATOR,
    VHD_COMPACTION_FIELD_COMPACTION_AUTHORIZED,
    VHD_COMPACTION_FIELD_STORAGE_CONTRACT,
    VHD_COMPACTION_FIELD_FLUSH_SCOPE,
    VHD_COMPACTION_FIELD_STORAGE,
    VHD_COMPACTION_FIELD_RECOVERY_PROTECTION,
    VHD_COMPACTION_FIELD_RECOVERY_RANGES,
    VHD_COMPACTION_FIELD_EXTENTS,
    VHD_COMPACTION_FIELD_COORDINATION,
    VHD_COMPACTION_FIELD_BAT_ENTRY,
    VHD_COMPACTION_FIELD_PIN,
    VHD_COMPACTION_FIELD_BUFFER,
    VHD_COMPACTION_FIELD_MAX_OWNED_BYTES,
    VHD_COMPACTION_FIELD_MAX_TOTAL_BYTES,
    VHD_COMPACTION_FIELD_MAX_SCAN_BYTES,
    VHD_COMPACTION_FIELD_MAX_WORK,
    VHD_COMPACTION_FIELD_MAX_COPY_BYTES,
    VHD_COMPACTION_FIELD_MAX_PIN_READ_BYTES,
    VHD_COMPACTION_FIELD_MAX_BAT_ENTRIES,
    VHD_COMPACTION_FIELD_MAX_ACTIVE_EXTENTS,
    VHD_COMPACTION_FIELD_MAX_RECOVERY_RANGES,
    VHD_COMPACTION_FIELD_MAX_INVENTORY,
    VHD_COMPACTION_FIELD_MAX_PINS,
    VHD_COMPACTION_FIELD_MAX_PIN_MAPPINGS,
    VHD_COMPACTION_FIELD_MAX_DEFERRED,
    VHD_COMPACTION_FIELD_MAX_MOVES,
    VHD_COMPACTION_FIELD_GENERATION
} vhd_compaction_field;
typedef enum vhd_compaction_phase {
    VHD_COMPACTION_IDLE = 0,
    VHD_COMPACTION_ADMISSION,
    VHD_COMPACTION_SCAN,
    VHD_COMPACTION_SOURCE,
    VHD_COMPACTION_BASELINE,
    VHD_COMPACTION_COPY,
    VHD_COMPACTION_COPY_FLUSH,
    VHD_COMPACTION_BAT,
    VHD_COMPACTION_BAT_FLUSH,
    VHD_COMPACTION_ADOPT,
    VHD_COMPACTION_FOOTER,
    VHD_COMPACTION_FOOTER_FLUSH,
    VHD_COMPACTION_TRUNCATE,
    VHD_COMPACTION_LENGTH,
    VHD_COMPACTION_LENGTH_FLUSH,
    VHD_COMPACTION_PIN_ACQUIRE,
    VHD_COMPACTION_PIN_READ,
    VHD_COMPACTION_MUTATION
} vhd_compaction_phase;
typedef enum vhd_compaction_assessment {
    VHD_COMPACTION_NO_NEW_ASSESSMENT = 0,
    VHD_COMPACTION_PRESERVED_UNDER_CONTRACT,
    VHD_COMPACTION_VALID_UNDER_CONTRACT,
    VHD_COMPACTION_INDETERMINATE,
    VHD_COMPACTION_KNOWN_INVALID
} vhd_compaction_assessment;
typedef struct vhd_compaction_phase_result {
    uint32_t applicable, attempted;
    vhd_status status;
} vhd_compaction_phase_result;
/* Preserve nested independent SW/DR/DF/CH diagnostics without embedding a
 * second full operation record on every caller's kernel stack. */
typedef struct vhd_compaction_nested {
    vhd_status status;
    vhd_sparse_writer_check check;
    vhd_sparse_writer_field field;
    vhd_sparse_writer_phase phase;
    vhd_dynamic_check dynamic_check;
    vhd_differencing_check differencing_check;
    vhd_chain_open_result ancestor_result;
    uint64_t requirement, limit;
    uint32_t requirement_overflow, request_effect_attempted;
} vhd_compaction_nested;
typedef enum vhd_compaction_space_assessment {
    VHD_COMPACTION_SPACE_UNKNOWN = 0
} vhd_compaction_space_assessment;
typedef struct vhd_compaction_result {
    vhd_status status;
    vhd_compaction_check check;
    vhd_compaction_field field;
    vhd_compaction_phase phase;
    vhd_compaction_condition condition;
    uint32_t more_work, effect_attempted, publication_issued, shrink_attempted;
    uint32_t requirement_overflow, observation_valid, establishment_valid;
    uint64_t requirement, limit, range_index, other_index;
    vhd_compaction_range range, other_range;
    uint64_t callback_offset;
    size_t callback_length;
    vhd_io_result underlying;
    size_t completed_units, physical_prefix, logical_transferred, deferred_sources, pins;
    uint64_t extent_bytes, source, destination, bat_offset, committed_extent_bytes;
    uint32_t old_bat, new_bat, barriers;
    uint64_t original_length, requested_length, observed_length, established_length;
    uint64_t file_length_reduced_bytes;
    vhd_compaction_space_assessment allocation_savings; /* Always UNKNOWN. */
    vhd_compaction_phase_result relocation, tail;
    vhd_compaction_assessment logical_content, visible_structure, persisted_structure;
    vhd_sparse_writer_persistence persistence;
    vhd_sparse_writer_state state_before, state_after;
    vhd_compaction_nested nested_writer;
} vhd_compaction_result;
typedef struct vhd_compaction_accounting {
    uint64_t owned_retained, owned_peak, aggregate_retained, aggregate_peak;
    uint64_t scan_reserved, work_reserved, copy_reserved;
    size_t inventory_capacity, pins, deferred_sources;
} vhd_compaction_accounting;
typedef struct vhd_compaction_diagnostics {
    vhd_sparse_writer_state state;
    uint32_t terminal_present;
    vhd_compaction_accounting accounting;
    vhd_compaction_result last_operation, terminal_cause;
} vhd_compaction_diagnostics;
/* Opaque value token. Initialize to {0}; never edit members. A copied token is
 * only a borrowed reference. Generation validation rejects stale/double use.
 * Tokens cannot outlive their context. Empty acquisitions leave a zero token.
 */
typedef struct vhd_compaction_pin {
    vhd_compaction *private_owner;
    uint64_t private_generation;
    size_t private_slot;
} vhd_compaction_pin;
vhd_compaction_result vhd_compaction_open(vhd_sparse_writer *, const vhd_compaction_options *,
                                          vhd_compaction **);
vhd_compaction_result vhd_compaction_run(vhd_compaction *);
/* Explicit opt-in tail maintenance on the same admitted P8 context. Revalidate
 * metadata/length and retain every active, recovery, reader and deferred extent.
 * Never plan/copy live extents or publish BAT changes. Reuse the existing raw
 * footer/baseline/footer-flush/shrink/exact-length/final-flush protocol, limits
 * and Failed rules. No allocation during execution. COMPLETE means no shorter
 * unprotected tail, not that interior holes have been packed. READER_PINNED
 * retains deferred sources; RECOVERY_PINNED describes tail obstruction only.
 * completed_units/committed_extent_bytes remain zero (no relocations); tail
 * progress uses file_length_reduced_bytes and observed/established length.
 * No-op returns make no new persistence claim. Physical allocation savings
 * remain UNKNOWN. Existing open options/authorization and run() are unchanged. */
vhd_compaction_result vhd_compaction_trim_tail(vhd_compaction *);
vhd_compaction_result vhd_compaction_pin_acquire(vhd_compaction *, uint64_t, size_t,
                                                 vhd_compaction_pin *);
vhd_compaction_result vhd_compaction_pin_read(vhd_compaction_pin *, uint64_t, void *, size_t);
vhd_compaction_result vhd_compaction_pin_release(vhd_compaction_pin *);
vhd_compaction_result vhd_compaction_write_at(vhd_compaction *, uint64_t, const void *, size_t);
vhd_compaction_result vhd_compaction_zero_at(vhd_compaction *, uint64_t, size_t);
vhd_compaction_result vhd_compaction_flush(vhd_compaction *);
vhd_compaction_result vhd_compaction_get_diagnostics(vhd_compaction *,
                                                     vhd_compaction_diagnostics *);
vhd_compaction_result vhd_compaction_close(vhd_compaction **);
#ifdef __cplusplus
}
#endif
#endif
