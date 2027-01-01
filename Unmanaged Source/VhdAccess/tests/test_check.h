#ifndef VHD_TEST_CHECK_H
#define VHD_TEST_CHECK_H

#include <stdio.h>
#include "vhd/storage.h"

/* Unlike assert(), these checks remain active in release builds. */
#define CHECK(expression) do { \
    if (!(expression)) { \
        fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #expression); \
        return 1; \
    } \
} while (0)

#define CHECK_IO(expression, expected_status, expected_bytes) do { \
    vhd_io_result test_io_value = (expression); \
    if (test_io_value.status != (expected_status) || \
        test_io_value.transferred != (size_t)(expected_bytes)) { \
        fprintf(stderr, "%s:%d: %s: status=%d, bytes=%zu\n", \
                __FILE__, __LINE__, #expression, (int)test_io_value.status, \
                test_io_value.transferred); \
        return 1; \
    } \
} while (0)

#endif
