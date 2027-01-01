#ifndef VHD_TAIL_QUALIFICATION_H
#define VHD_TAIL_QUALIFICATION_H
#include "tail_maintenance.h"
#include "tail_qualification_protocol.h"
#include "file_allocation_config.h"
#ifndef VHD_KERNEL_TAIL_QUALIFICATION
#define VHD_KERNEL_TAIL_QUALIFICATION 0
#endif
#if VHD_KERNEL_TAIL_QUALIFICATION != 0 && VHD_KERNEL_TAIL_QUALIFICATION != 1
#error VHD_KERNEL_TAIL_QUALIFICATION must be 0 or 1
#endif
#if VHD_KERNEL_TAIL_QUALIFICATION
#if !VHD_KERNEL_TAIL_MAINTENANCE
#error Tail qualification requires VHD_KERNEL_TAIL_MAINTENANCE=1
#endif
#ifndef VHD_KERNEL_TAIL_QUALIFICATION_SOURCE
#error Tail qualification requires a pinned source identity from the builder
#endif
_Static_assert(sizeof(VHD_KERNEL_TAIL_QUALIFICATION_SOURCE) == 41, "Full source commit required");
#endif
#endif
