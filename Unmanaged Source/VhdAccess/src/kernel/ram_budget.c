#include "ram_budget.h"
int vhd_ram_round(uint64_t n, uint64_t *out)
{
    if (out == 0 || n > UINT64_MAX - (VHD_RAM_GRANULARITY - 1)) return 0;
    *out = (n + VHD_RAM_GRANULARITY - 1) & ~(VHD_RAM_GRANULARITY - 1);
    return 1;
}
int vhd_ram_policy(uint64_t physical, int configured, uint64_t bytes, uint64_t *out)
{
    uint64_t n = configured ? bytes : physical / 2;
    if (out == 0 || physical > INT64_MAX || n < VHD_RAM_GRANULARITY || n > physical) return 0;
    *out = n & ~(VHD_RAM_GRANULARITY - 1);
    return 1;
}
int vhd_ram_reserve(vhd_ram_budget *b, uint64_t *charge, uint64_t wanted)
{
    uint64_t rest;
    if (b == 0 || charge == 0 || *charge > b->used || b->used > b->limit) return 0;
    rest = b->used - *charge;
    if (wanted > b->limit - rest) return 0;
    b->used = rest + wanted; *charge = wanted;
    return 1;
}
int vhd_ram_abandon(vhd_ram_budget *b, uint64_t *charge)
{
    /* Remains in used, hence unavailable until reload; no orphaned allocation
     * object/handle is retained just to preserve the uncertainty accounting. */
    if (b == 0 || charge == 0 || *charge > b->used || b->uncertain > b->used - *charge) return 0;
    b->uncertain += *charge; *charge = 0; return 1;
}
