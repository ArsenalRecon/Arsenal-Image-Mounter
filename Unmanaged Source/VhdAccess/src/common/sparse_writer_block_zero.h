#ifndef VHD_SPARSE_WRITER_BLOCK_ZERO_H
#define VHD_SPARSE_WRITER_BLOCK_ZERO_H
#include "vhd/compaction.h"

#define VHD_SPARSE_ZERO_MAX_BLOCK_SIZE (4u * 1024u * 1024u)

/* Private logical ZERO for the serialized owner of an ordinary standalone
 * writer. A nonempty range must fit within one admitted allocation block and
 * virtual EOF. Its separate block-size budget reuses the preallocated plan
 * and scratch. Every storage callback retains its transfer limit. */
vhd_sparse_writer_zero_result vhd_sparse_writer_zero_in_block(vhd_sparse_writer *,
                                                             uint64_t, size_t);
/* Private initialized HOST WRITE. Report partial zero replacements only after
 * the whole common operation succeeds. The caller still owns its final flush. */
typedef void (*vhd_sparse_zero_candidate)(void *, uint32_t);
vhd_io_result vhd_sparse_writer_write_initialized_at(vhd_sparse_writer *, uint64_t,
    const void *, size_t, vhd_sparse_zero_candidate, void *);
vhd_sparse_writer_retire_zero_result vhd_sparse_writer_retire_host_zero_block(
    vhd_sparse_writer *, uint32_t);
uint64_t vhd_sparse_writer_retired_units(const vhd_sparse_writer *);
/* Private, one RUN then CLOSE, no other calls while borrowed. The kernel
 * excludes all other file-object users and owns every BAT publication since
 * admission. Reuse its committed BAT to avoid rereading it each pass. */
vhd_compaction_result vhd_compaction_open_serialized_host(vhd_sparse_writer *,
    const vhd_compaction_options *, vhd_compaction **);
#endif
