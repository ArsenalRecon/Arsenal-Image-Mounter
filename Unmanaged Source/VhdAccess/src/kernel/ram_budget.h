#ifndef VHD_RAM_BUDGET_H
#define VHD_RAM_BUDGET_H
/* Private accounting arithmetic. The Windows owner holds one spin lock around
 * every access; no allocation, I/O or waiting is performed under that lock. */
#include <stdint.h>
#define VHD_RAM_GRANULARITY (UINT64_C(2) * 1024 * 1024)
typedef struct vhd_ram_budget { uint64_t limit, used, uncertain; } vhd_ram_budget;
int vhd_ram_round(uint64_t, uint64_t *);
int vhd_ram_policy(uint64_t physical, int configured, uint64_t override_bytes, uint64_t *effective);
int vhd_ram_reserve(vhd_ram_budget *, uint64_t *charge, uint64_t wanted);
int vhd_ram_abandon(vhd_ram_budget *, uint64_t *charge);
#endif
