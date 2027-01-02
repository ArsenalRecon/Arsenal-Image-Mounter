#ifndef VHD_FIXED_ADMISSION_H
#define VHD_FIXED_ADMISSION_H
#include "vhd/vhd.h"

/* Private, nonallocating FR validation. info is filled only on success or a
 * capacity-limit rejection, so the writer can report the attempted capacity.
 * The public reader retains its original argument and allocation behavior. */
vhd_fixed_open_result vhd_fixed_admit(const vhd_storage *, uint64_t limit,
                                     vhd_fixed_info *info);
#endif
