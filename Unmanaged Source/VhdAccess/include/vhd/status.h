#ifndef VHD_STATUS_H
#define VHD_STATUS_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Common statuses, independent of Win32 errors and NTSTATUS. */
typedef enum vhd_status {
    VHD_OK = 0,
    VHD_INVALID_ARGUMENT,
    VHD_OUT_OF_RANGE,
    VHD_READ_ONLY,
    VHD_NOT_SUPPORTED,
    VHD_NO_MEMORY,
    VHD_IO_ERROR,
    VHD_END_OF_FILE,
    VHD_NO_PROGRESS,
    VHD_INVALID_BACKEND,
    VHD_INJECTED_FAILURE,
    /* Metadata errors are not valid storage callback results. */
    VHD_TRUNCATED_METADATA,
    VHD_INVALID_METADATA,
    /* Relationship errors are not valid storage callback results. */
    VHD_PARENT_MISMATCH,
    VHD_INVALID_BINDING
} vhd_status;

typedef struct vhd_io_result {
    vhd_status status;
    size_t transferred;
} vhd_io_result;

#ifdef __cplusplus
}
#endif

#endif
