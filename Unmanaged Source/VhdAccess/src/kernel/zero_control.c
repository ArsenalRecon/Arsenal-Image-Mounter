#include "zero_control.h"
#include <string.h>

vhd_status vhd_zero_control_decode(const void *input, size_t in_bytes,
    size_t out_bytes, size_t max_length, uint64_t *offset, size_t *length)
{
    int64_t start, end;
    uint64_t count;
    if (input == NULL || offset == NULL || length == NULL ||
        in_bytes != 16 || out_bytes != 0) return VHD_INVALID_ARGUMENT;
    /* Native signed LARGE_INTEGER fields; memcpy also handles unaligned input.
     * Subtract only after sign/order validation, never in signed arithmetic. */
    memcpy(&start, input, 8);
    memcpy(&end, (const unsigned char *)input + 8, 8);
    if (start < 0 || end < start) return VHD_INVALID_ARGUMENT;
    count = (uint64_t)end - (uint64_t)start;
    if (count > max_length) return VHD_OUT_OF_RANGE;
    *offset = (uint64_t)start;
    *length = (size_t)count;
    return VHD_OK;
}

vhd_io_result vhd_zero_control_run(vhd_fixed_image *fixed, vhd_dynamic_image *sparse,
    const vhd_allocator *allocator, uint64_t offset, size_t length)
{
    vhd_io_result io = {VHD_INVALID_ARGUMENT, 0};
    unsigned char *zeros;
    if ((fixed == NULL) == (sparse == NULL)) return io;
    if (sparse != NULL) {
        /* P7 performs whole-request range/plan/resource preflight and exactly
         * its approved barriers. In particular no-op ZERO gets no extra flush. */
        vhd_sparse_writer_zero_result z = vhd_sparse_writer_zero_at(sparse->writer, offset, length);
        return (vhd_io_result){z.status, z.logical_transferred};
    }
    /* Preserve terminal-session precedence before healthy range/resource checks.
     * P5 has no binding to refresh and this empty call issues no storage I/O. */
    io = vhd_fixed_writer_write_at(fixed->writer, 0, NULL, 0);
    if (io.status != VHD_OK) return io;
    if (length > VHD_ZERO_CONTROL_MAX_REQUEST || offset > fixed->info.virtual_size ||
        (uint64_t)length > fixed->info.virtual_size - offset)
        return (vhd_io_result){VHD_OUT_OF_RANGE, 0};
    if (length == 0) return io;
    if (allocator == NULL || allocator->allocate == NULL || allocator->deallocate == NULL)
        return (vhd_io_result){VHD_INVALID_ARGUMENT, 0};
    /* Reserve the entire bounded scratch before the first effect. At most
     * 16 P5 writes, no second mapping implementation or request-sized buffer. */
    zeros = allocator->allocate(allocator->context, VHD_ZERO_CONTROL_SCRATCH);
    if (zeros == NULL) return (vhd_io_result){VHD_NO_MEMORY, 0};
    memset(zeros, 0, VHD_ZERO_CONTROL_SCRATCH);
    while (io.transferred < length) {
        size_t n = length - io.transferred;
        if (n > VHD_ZERO_CONTROL_SCRATCH) n = VHD_ZERO_CONTROL_SCRATCH;
        vhd_io_result part = vhd_fixed_writer_write_at(fixed->writer,
            offset + io.transferred, zeros, n);
        io.transferred += part.transferred;
        io.status = part.status;
        if (io.status != VHD_OK) break;
    }
    allocator->deallocate(allocator->context, zeros);
    if (io.status == VHD_OK) io.status = vhd_fixed_writer_flush(fixed->writer);
    /* A later failure preserves the prefix and P5 terminal state. No rollback,
     * post-error flush, retry, output payload or physical-reclamation claim. */
    return io;
}
