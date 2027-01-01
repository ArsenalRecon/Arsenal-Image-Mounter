#ifndef VHD_RAM_DIAGNOSTICS_H
#define VHD_RAM_DIAGNOSTICS_H
#include <stdint.h>
/* Private read-only qualification diagnostic, METHOD_BUFFERED/FILE_READ_ACCESS.
 * Never forwards controls to AWEAlloc or exposes kernel addresses/source data. */
#define VHD_RAM_QUERY_CODE ((0x22u<<16) | (1u<<14) | (0x901u<<2))
#define VHD_RAM_REPORT_VERSION 1u
#define VHD_RAM_CONFIGURED 1u
#define VHD_RAM_INSTANCE 2u
#define VHD_RAM_FAILED 4u
typedef struct vhd_ram_report {
    uint32_t size, version, flags;
    int32_t configuration_status;
    uint64_t physical_bytes, configured_bytes, effective_bytes, charged_bytes, uncertain_bytes;
    uint64_t created_instances, released_instances, unconfirmed_releases;
    uint64_t source_eof, container_eof, allocation_bytes, instance_charge;
} vhd_ram_report;
#endif
