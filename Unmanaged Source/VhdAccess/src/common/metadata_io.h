#ifndef VHD_COMMON_METADATA_IO_H
#define VHD_COMMON_METADATA_IO_H

#include "format.h"
#include "vhd/storage.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Internal record acquisition, not image open/validation. The caller supplies
 * the byte offset; no footer discovery, pointer following or alignment policy.
 * Read exactly one standard record after checking its range against length.
 * Borrow stable, serialized storage for the call; no ownership or mutation.
 * Output must be separate from the descriptor/context and backing bytes.
 *
 * Output is unchanged on every failure, including errors after a read prefix.
 * A record outside reported length or premature read EOF is TRUNCATED_METADATA.
 * Offset arithmetic overflow is OUT_OF_RANGE; other storage/decoder errors
 * propagate. Success has only the existing decoder's record-level meaning.
 */
vhd_status vhd_read_footer_at(const vhd_storage *, uint64_t offset, vhd_footer *);
vhd_status vhd_read_dynamic_header_at(const vhd_storage *, uint64_t offset,
                                      vhd_dynamic_header *);

#ifdef __cplusplus
}
#endif

#endif
