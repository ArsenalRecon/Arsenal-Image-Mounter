#ifndef VHD_VHD_H
#define VHD_VHD_H

#include "vhd/host.h"
#include "vhd/storage.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct vhd_fixed_reader vhd_fixed_reader;

typedef struct vhd_fixed_options {
    uint64_t max_virtual_size; /* Required byte limit; zero admits no image. */
    vhd_allocator allocator;   /* Both callbacks required; copied on success. */
} vhd_fixed_options;

/* The first failed stage/condition, independent of storage-specific errors.
 * FOOTER includes record acquisition and cookie/checksum/version validation.
 * An unsupported profile is not a declaration that the image is corrupt.
 */
typedef enum vhd_fixed_check {
    VHD_FIXED_CHECK_NONE = 0,
    VHD_FIXED_CHECK_ARGUMENT,
    VHD_FIXED_CHECK_STORAGE,
    VHD_FIXED_CHECK_LENGTH,
    VHD_FIXED_CHECK_BACKING_ALIGNMENT,
    VHD_FIXED_CHECK_FOOTER,
    VHD_FIXED_CHECK_TYPE,
    VHD_FIXED_CHECK_DATA_OFFSET,
    VHD_FIXED_CHECK_FEATURES,
    VHD_FIXED_CHECK_SAVED_STATE,
    VHD_FIXED_CHECK_RESERVED,
    VHD_FIXED_CHECK_CAPACITY,
    VHD_FIXED_CHECK_EXTENT,
    VHD_FIXED_CHECK_CAPACITY_LIMIT,
    VHD_FIXED_CHECK_ALLOCATION
} vhd_fixed_check;

typedef struct vhd_fixed_open_result {
    vhd_status status;
    vhd_fixed_check check;
} vhd_fixed_open_result;

/* Numeric footer fields retain their values; opaque fields retain their bytes.
 * Only virtual_size is the logical byte capacity. Informational geometry,
 * Original Size, creator, timestamp and UUID do not establish another mapping,
 * a parent relationship or a Windows GUID representation. No native structure
 * here is an on-disk encoding or part of the legacy Windows protocol.
 */
typedef struct vhd_fixed_info {
    uint64_t virtual_size;
    uint64_t backing_length;
    uint64_t original_size;
    uint64_t data_offset;
    uint32_t features;
    uint32_t format_version;
    uint32_t timestamp;
    uint32_t creator_version;
    uint32_t disk_type;
    uint32_t checksum;
    uint16_t cylinders;
    uint8_t heads;
    uint8_t sectors_per_track;
    uint8_t saved_state;
    unsigned char creator_application[4];
    unsigned char creator_host_os[4];
    unsigned char unique_id[16];
} vhd_fixed_info;

/* Implements the fixed-only, read-only FR01-FR12 profile approved in PR #6.
 * Borrow one stable descriptor/context; the owner serializes all operations,
 * prevents outside modification, and keeps storage and allocator context alive
 * through close. No callback may reenter this reader. Options need live only
 * through open. Buffers/output slots must not overlap each other, backing data,
 * descriptor/context or the reader. Do not overwrite a live owning handle.
 *
 * Open publishes *output only on success; every failure leaves it unchanged.
 * Exactly one bounded host allocation follows successful metadata validation.
 * No write, resize, flush, repair, reclamation or storage-close callback is used
 * by any reader operation, even on a writable backend. See docs/fixed-reader.md.
 */
vhd_fixed_open_result vhd_fixed_reader_open(const vhd_storage *,
    const vhd_fixed_options *, vhd_fixed_reader **output);

/* No storage I/O or allocation. Output is unchanged on argument failure. */
vhd_status vhd_fixed_reader_get_info(const vhd_fixed_reader *, vhd_fixed_info *);

/* Byte reads; overflow and NULL nonempty buffers are rejected before EOF
 * clipping. Empty/at-or-past-EOF reads return OK/0 without backing I/O. Continue
 * successful short prefixes and stop on any error, including a full-count
 * error. Premature backing EOF returns END_OF_FILE with the initialized prefix;
 * it is not a normal virtual EOF or an instruction to synthesize zero bytes.
 */
vhd_io_result vhd_fixed_reader_read_at(const vhd_fixed_reader *, uint64_t offset,
                                      void *buffer, size_t length);

/* Frees only the reader allocation and sets *reader to NULL. An already NULL
 * owner is harmless. Borrowed storage remains open; no flush is issued.
 */
vhd_status vhd_fixed_reader_close(vhd_fixed_reader **reader);

#ifdef __cplusplus
}
#endif

#endif
