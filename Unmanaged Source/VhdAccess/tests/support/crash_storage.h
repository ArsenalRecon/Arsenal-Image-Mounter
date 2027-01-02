#ifndef VHD_TEST_CRASH_STORAGE_H
#define VHD_TEST_CRASH_STORAGE_H

#include "vhd/storage.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Test-only, bounded persistence model; not actual persistent storage.
 * Initialize once, never copy/move while live, then destroy. All operations,
 * controls and destruction are serialized. I/O buffers must not alias the
 * owner or its arrays. Members below are private to this test implementation.
 *
 * Writes/resize change working state; flush copies it to simulated durable
 * state. Growth exposes poison or retained old bytes, never guaranteed zeros.
 * See docs/crash-test-storage.md for the model and its deliberate limits.
 */
typedef struct vhd_crash_storage {
    vhd_storage storage;
    unsigned char *working_bytes;
    unsigned char *durable_bytes;
    size_t working_length;
    size_t durable_length;
    size_t capacity;
} vhd_crash_storage;

/* Copies initial_length bytes into BOTH states. Remaining capacity is filled
 * with 0xa5. Allocates two capacity-byte arrays up front, with no later heap
 * operations until destroy. Invalid input/allocation failure leaves *crash
 * unchanged. Only destroy an initialized or zero-initialized owner.
 */
vhd_status vhd_crash_storage_init(vhd_crash_storage *crash, size_t capacity,
                                 const void *initial, size_t initial_length);
void vhd_crash_storage_destroy(vhd_crash_storage *crash);

/* Test controls, not storage callbacks. They require an initialized owner.
 * Ranges address modeled media [0, capacity), including bytes beyond either
 * logical length. Each call copies CURRENT working bytes only; it does not
 * change either length. Zero length is allowed at offsets <= capacity.
 * Invalid ranges leave both states unchanged.
 */
vhd_status vhd_crash_storage_persist_range(vhd_crash_storage *crash,
                                          uint64_t offset, size_t length);
/* Copy current working length only, without persisting/initializing bytes. */
vhd_status vhd_crash_storage_persist_length(vhd_crash_storage *crash);
/* Discard all working state and restore durable bytes and length. Descriptor
 * and owner survive this simulated crash; wrappers/caller caches are NOT reset.
 * Future engine tests must discard the old session and reopen a fresh one.
 */
vhd_status vhd_crash_storage_crash(vhd_crash_storage *crash);

#ifdef __cplusplus
}
#endif

#endif
