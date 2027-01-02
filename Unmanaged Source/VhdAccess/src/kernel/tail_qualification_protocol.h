#ifndef VHD_TAIL_QUALIFICATION_PROTOCOL_H
#define VHD_TAIL_QUALIFICATION_PROTOCOL_H
/* PRIVATE experimental wire contract. No production ABI or compatibility promise.
 * Native little-endian scalars, opaque UUID bytes, no pointers/native size_t.
 * Source identity is exactly 40 ASCII hex bytes, without a terminator. */
#include <stddef.h>
#include <stdint.h>
#define VHD_TQ_CONTROL UINT32_C(0x0015e740) /* NULL, vendor 0x9d0, BUFFERED, READ|WRITE */
#define VHD_TQ_VERSION 1u
#define VHD_TQ_CAPABILITY 1u
#define VHD_TQ_TRIM 2u
#define VHD_TQ_NO_RECOVERY 1u
#define VHD_TQ_PROTECT_TRAILER 2u
#define VHD_TQ_CAPACITY UINT64_C(8388608)
#define VHD_TQ_BLOCK_SIZE 1048576u
#define VHD_TQ_BAT_ENTRIES 8u
#define VHD_TQ_TABLE_OFFSET UINT64_C(4096)
#define VHD_TQ_MAX_PHYSICAL UINT64_C(33554432)
#define VHD_TQ_ENABLED 1u
#define VHD_TQ_MAINTENANCE 2u
#define VHD_TQ_ZERO_AWARE_BUILD 4u
typedef struct vhd_tq_request {
    uint32_t version, size, operation, recovery;
    uint8_t fixture_id[16];
    uint64_t reserved[2];
} vhd_tq_request;
typedef struct vhd_tq_response {
    uint32_t version, size, operation, build_flags;
    uint8_t source_commit[40], fixture_id[16];
    int32_t operation_status;
    uint32_t engine_status, check, phase, condition, writer_state;
    uint32_t effect_attempted, shrink_attempted, barriers, terminal;
    uint32_t eof_before_valid, eof_after_valid, allocation_before_valid, allocation_after_valid;
    uint32_t observation_valid, establishment_valid;
    uint64_t virtual_size, block_size, bat_entries, live_mappings, retired_units;
    uint64_t eof_before, eof_after, requested_length, observed_length, established_length;
    uint64_t eof_reduced_bytes, allocation_before, allocation_after, allocation_reduced_bytes;
    uint64_t guest_progress; /* Always zero: maintenance is not a guest WRITE. */
    uint64_t reserved[2];
} vhd_tq_response;
_Static_assert(sizeof(vhd_tq_request) == 48, "Private request layout");
_Static_assert(offsetof(vhd_tq_response, virtual_size) == 136, "Private scalar alignment");
_Static_assert(sizeof(vhd_tq_response) == 272, "Private response layout");
/* 0 not this namespace, -1 malformed reserved namespace, 1 decoded. No I/O. */
int vhd_tq_parse_name(const uint16_t *, size_t, size_t *, uint8_t [16]);
int vhd_tq_request_valid(const void *, size_t, size_t, const uint8_t [16]);
#endif
