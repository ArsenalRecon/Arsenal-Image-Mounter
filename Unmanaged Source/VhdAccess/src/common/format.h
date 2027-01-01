#ifndef VHD_COMMON_FORMAT_H
#define VHD_COMMON_FORMAT_H

#include <stdint.h>
#include "vhd/status.h"

#ifdef __cplusplus
extern "C" {
#endif

#define VHD_FOOTER_SIZE 512u
#define VHD_DYNAMIC_HEADER_SIZE 1024u
#define VHD_FORMAT_VERSION 0x00010000u
#define VHD_PARENT_LOCATOR_COUNT 8u
/* Classic VHD interoperability maximum. Microsoft's maintained conversion
 * tooling expresses its documented 2040-GB limit as PowerShell 2040GB (GiB).
 * This replaces the initial conservative decimal FMT07 profile restriction;
 * it does not reinterpret the independently validated CHS fields. */
#define VHD_CLASSIC_MAX_VIRTUAL (UINT64_C(2040) * 1024 * 1024 * 1024)

/* Internal decoded records, never serialized as native structures. Success
 * verifies only the standard record's cookie, checksum and version. All other
 * values remain untrusted until a future image validator admits them.
 * Ambiguous fields stay raw; see docs/metadata-decoding.md and FMT01-FMT09.
 */
typedef struct vhd_footer {
    uint32_t features;
    uint32_t format_version;
    uint64_t data_offset;
    uint32_t timestamp;
    unsigned char creator_application[4];
    uint32_t creator_version;
    unsigned char creator_host_os[4];
    uint64_t original_size;
    uint64_t current_size;
    uint16_t cylinders;
    uint8_t heads;
    uint8_t sectors_per_track;
    uint32_t disk_type;
    uint32_t checksum;
    unsigned char unique_id[16];
    uint8_t saved_state;
    unsigned char reserved[427];
} vhd_footer;

typedef struct vhd_parent_locator {
    unsigned char platform_code[4];
    uint32_t data_space_raw; /* No unit conversion or extent interpretation. */
    uint32_t data_length;
    uint32_t reserved;
    uint64_t data_offset;
} vhd_parent_locator;

typedef struct vhd_dynamic_header {
    uint64_t data_offset;
    uint64_t table_offset;
    uint32_t header_version;
    uint32_t max_table_entries;
    uint32_t block_size;
    uint32_t checksum;
    unsigned char parent_unique_id[16];
    uint32_t parent_timestamp;
    uint32_t reserved;
    unsigned char parent_name_raw[512]; /* Raw UTF-16BE field for host policy. */
    vhd_parent_locator locators[VHD_PARENT_LOCATOR_COUNT];
    unsigned char reserved_tail[256];
} vhd_dynamic_header;

/* Input may be unaligned. Read only the first SIZE bytes; shorter input is
 * TRUNCATED_METADATA, including 511 bytes supplied to the standard footer
 * decoder. This API does not identify historical footers. NULL is invalid even
 * for length zero. Output is unchanged on failure. Input/output must not
 * overlap; buffers must cover their stated lengths and remain stable.
 */
vhd_status vhd_decode_footer(const void *, size_t length, vhd_footer *);
vhd_status vhd_decode_dynamic_header(const void *, size_t length,
                                      vhd_dynamic_header *);

/* Compute the standard record's checksum with its four checksum bytes ignored.
 * These helpers do not validate any fields or encode/write a record.
 */
vhd_status vhd_footer_checksum(const void *, size_t length, uint32_t *);
vhd_status vhd_dynamic_header_checksum(const void *, size_t length, uint32_t *);

#ifdef __cplusplus
}
#endif

#endif
