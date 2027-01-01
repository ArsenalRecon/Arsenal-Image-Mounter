#ifndef VHD_FIXED_WRITER_H
#define VHD_FIXED_WRITER_H
#include "vhd/vhd.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct vhd_fixed_writer vhd_fixed_writer;

typedef enum vhd_fixed_writer_state {
    VHD_FIXED_WRITER_STATE_NONE = 0, /* No session published. */
    VHD_FIXED_WRITER_READY,
    VHD_FIXED_WRITER_DIRTY,
    VHD_FIXED_WRITER_FAILED
} vhd_fixed_writer_state;

typedef enum vhd_fixed_writer_operation {
    VHD_FIXED_WRITER_OPERATION_NONE = 0,
    VHD_FIXED_WRITER_OPEN, VHD_FIXED_WRITER_INFO,
    VHD_FIXED_WRITER_READ, VHD_FIXED_WRITER_WRITE, VHD_FIXED_WRITER_FLUSH
} vhd_fixed_writer_operation;

typedef enum vhd_fixed_writer_check {
    VHD_FIXED_WRITER_CHECK_NONE = 0,
    VHD_FIXED_WRITER_CHECK_ARGUMENT,
    VHD_FIXED_WRITER_CHECK_OWNER_AUTHORIZATION,
    VHD_FIXED_WRITER_CHECK_STORAGE,
    VHD_FIXED_WRITER_CHECK_STORAGE_CONTRACT,
    VHD_FIXED_WRITER_CHECK_FLUSH_SCOPE,
    VHD_FIXED_WRITER_CHECK_FIXED_ADMISSION,
    VHD_FIXED_WRITER_CHECK_SAVED_STATE,
    VHD_FIXED_WRITER_CHECK_RANGE,
    VHD_FIXED_WRITER_CHECK_RESOURCE_LIMIT,
    VHD_FIXED_WRITER_CHECK_ALLOCATION,
    VHD_FIXED_WRITER_CHECK_READ,
    VHD_FIXED_WRITER_CHECK_WRITE,
    VHD_FIXED_WRITER_CHECK_FLUSH,
    VHD_FIXED_WRITER_CHECK_BACKEND_CONTRACT,
    VHD_FIXED_WRITER_CHECK_SESSION_FAILED
} vhd_fixed_writer_check;

typedef enum vhd_fixed_writer_stage {
    VHD_FIXED_WRITER_STAGE_NONE = 0,
    VHD_FIXED_WRITER_STAGE_ARGUMENT,
    VHD_FIXED_WRITER_STAGE_STORAGE,
    VHD_FIXED_WRITER_STAGE_FIXED_ADMISSION,
    VHD_FIXED_WRITER_STAGE_ALLOCATION,
    VHD_FIXED_WRITER_STAGE_REQUEST,
    VHD_FIXED_WRITER_STAGE_IO
} vhd_fixed_writer_stage;

typedef enum vhd_fixed_writer_field {
    VHD_FIXED_WRITER_FIELD_NONE = 0,
    VHD_FIXED_WRITER_FIELD_STORAGE, VHD_FIXED_WRITER_FIELD_OPTIONS,
    VHD_FIXED_WRITER_FIELD_OUTPUT, VHD_FIXED_WRITER_FIELD_ALLOCATOR,
    VHD_FIXED_WRITER_FIELD_MAX_VIRTUAL_SIZE,
    VHD_FIXED_WRITER_FIELD_MAX_WRITER_BYTES,
    VHD_FIXED_WRITER_FIELD_MAX_REQUEST_BYTES,
    VHD_FIXED_WRITER_FIELD_FLUSH_SCOPE,
    VHD_FIXED_WRITER_FIELD_MUTATION_AUTHORIZED,
    VHD_FIXED_WRITER_FIELD_RELATIONSHIPS_SAFE,
    VHD_FIXED_WRITER_FIELD_STORAGE_CONTRACT,
    VHD_FIXED_WRITER_FIELD_BUFFER
} vhd_fixed_writer_field;

typedef enum vhd_fixed_writer_reason {
    VHD_FIXED_WRITER_REASON_NONE = 0,
    VHD_FIXED_WRITER_REASON_OVERFLOW, VHD_FIXED_WRITER_REASON_EOF,
    VHD_FIXED_WRITER_REASON_DESCRIPTOR,
    VHD_FIXED_WRITER_REASON_CALLBACK_RESULT,
    VHD_FIXED_WRITER_REASON_PREMATURE_EOF
} vhd_fixed_writer_reason;

typedef enum vhd_fixed_writer_content_effect {
    VHD_FIXED_WRITER_CONTENT_NONE = 0,
    VHD_FIXED_WRITER_CONTENT_CONFIRMED_PREFIX,
    VHD_FIXED_WRITER_CONTENT_IN_RANGE_UNCERTAIN,
    VHD_FIXED_WRITER_CONTENT_CONTRACT_UNTRUSTED
} vhd_fixed_writer_content_effect;

typedef enum vhd_fixed_writer_persistence {
    VHD_FIXED_WRITER_PERSISTENCE_NO_CLAIM = 0,
    VHD_FIXED_WRITER_PERSISTENCE_PENDING_FLUSH,
    VHD_FIXED_WRITER_PERSISTENCE_SELECTED_SCOPE,
    VHD_FIXED_WRITER_PERSISTENCE_INDETERMINATE
} vhd_fixed_writer_persistence;

/* Explicit owner acknowledgement of FW03, NOT a storage capability flag or
 * certification: confinement, in-range length preservation, serialized visible
 * prefixes and truthful completion must be qualified for this configuration. */
#define VHD_FIXED_WRITER_IN_PLACE_V1 1u
typedef struct vhd_fixed_writer_options {
    uint64_t max_virtual_size;
    uint64_t max_writer_bytes;
    uint64_t max_request_bytes;
    vhd_allocator allocator;
    vhd_flush_scope accepted_flush_scope; /* Exact match, never ordered. */
    uint32_t mutation_authorized; /* Must be 1. */
    uint32_t relationships_safe;  /* Must be 1; no preserved descendants. */
    uint32_t storage_contract;    /* Must be VHD_FIXED_WRITER_IN_PLACE_V1. */
} vhd_fixed_writer_options;

typedef struct vhd_fixed_writer_record {
    vhd_status status;
    vhd_fixed_writer_check check;
    vhd_fixed_writer_operation operation;
    vhd_fixed_writer_stage stage;
    vhd_fixed_writer_field field;
    vhd_fixed_writer_reason reason;
    vhd_fixed_check fixed_check;
    vhd_fixed_writer_state state_before, state_after;
    vhd_flush_scope accepted_flush_scope, advertised_flush_scope;
    uint64_t offset, length;
    size_t transferred;
    uint32_t callback_issued;
    uint64_t callback_offset;
    size_t callback_length;
    /* Checked common-storage result; malformed raw results are deliberately
     * discarded by that layer and appear as INVALID_BACKEND/0 here. */
    vhd_io_result underlying;
    uint64_t limit, requirement;
    uint32_t requirement_overflow;
    uint32_t observed_saved_state;
    vhd_fixed_writer_content_effect content_effect;
    vhd_fixed_writer_persistence persistence;
} vhd_fixed_writer_record;

typedef struct vhd_fixed_writer_diagnostics {
    vhd_fixed_writer_state state;
    uint32_t terminal_present;
    uint64_t retained_bytes, peak_bytes; /* Requested allocations, not OS cache. */
    vhd_fixed_writer_record last_operation;
    vhd_fixed_writer_record terminal_cause;
} vhd_fixed_writer_diagnostics;

/* FW01-FW14, docs/fixed-write-policy.md. All limits are required and positive.
 * Borrow one immutable descriptor/context and a live allocator through close.
 * Owner serializes ALL session/backing/alias/wrapper operations, excludes outside
 * mutation, and affirms actual-object mutation authority and relationship safety.
 * The writer cannot discover dormant descendants or certify these affirmations.
 * No reentry/hidden locks. Valid buffers/output slots must not overlap each
 * other or session/backing/descriptor memory. Do not overwrite a live owner.
 * Open publishes *output only on success; failure leaves it unchanged and
 * returns a complete admission record. No mutation/flush/resize during open.
 * One fixed-size allocation; no allocations in subsequent session operations.
 * No parent view/reader upgrade, resize, metadata publication or rollback. */
vhd_fixed_writer_record vhd_fixed_writer_open(const vhd_storage *,
    const vhd_fixed_writer_options *, vhd_fixed_writer **output);

/* Stored information only, no I/O. Failed rejects with INVALID_ARGUMENT and
 * SESSION_FAILED, leaving output unchanged. */
vhd_status vhd_fixed_writer_get_info(vhd_fixed_writer *, vhd_fixed_info *output);

/* Byte reads retain fixed-reader EOF clipping, after checking the original
 * request limit. Ordinary errors preserve Ready/Dirty; invalid backend results
 * and premature backing EOF inside the virtual range enter Failed. */
vhd_io_result vhd_fixed_writer_read_at(vhd_fixed_writer *, uint64_t,
                                      void *, size_t);
/* Whole-request virtual bounds preflight: no EOF clipping. Empty writes allow
 * NULL at offsets through capacity. Continue successful short prefixes only;
 * an issued error (even full count) or zero progress enters Failed. */
vhd_io_result vhd_fixed_writer_write_at(vhd_fixed_writer *, uint64_t,
                                       const void *, size_t);
/* Exactly one callback in Ready/Dirty, even without writes; error is terminal.
 * No other operation implicitly flushes. Scope success is not atomicity. */
vhd_status vhd_fixed_writer_flush(vhd_fixed_writer *);
/* No I/O/allocation and no record changes; allowed in Failed. A first terminal
 * cause is immutable even when subsequent requests replace last_operation. */
vhd_status vhd_fixed_writer_get_diagnostics(const vhd_fixed_writer *,
                                           vhd_fixed_writer_diagnostics *);
/* Free only the session and null its owner. Safe in Ready/Dirty/Failed or for
 * an already NULL owner; never flush/resize/repair/close the borrowed backend. */
vhd_status vhd_fixed_writer_close(vhd_fixed_writer **);

#ifdef __cplusplus
}
#endif
#endif
