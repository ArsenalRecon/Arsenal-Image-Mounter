#include "../test_check.h"
#include "ram_budget.h"
#include <stdio.h>
int main(void)
{
    const uint64_t unit = VHD_RAM_GRANULARITY;
    uint64_t n = 99, a = 0, b = 0, c = 0;
    CHECK(vhd_ram_policy(UINT64_C(64)<<30, 0, 0, &n) && n==(UINT64_C(32)<<30));
    CHECK(vhd_ram_policy(UINT64_C(64)<<30, 1, (UINT64_C(24)<<30)+512, &n) && n==(UINT64_C(24)<<30));
    CHECK(!vhd_ram_policy(UINT64_C(64)<<30, 1, 0, &n));
    CHECK(!vhd_ram_policy(UINT64_C(64)<<30, 1, unit-1, &n));
    CHECK(!vhd_ram_policy(UINT64_C(64)<<30, 1, (UINT64_C(64)<<30)+1, &n));
    CHECK(!vhd_ram_policy(UINT64_MAX, 0, 0, &n));
    CHECK(!vhd_ram_policy(UINT64_C(64)<<30, 1, UINT64_MAX, &n));
    CHECK(vhd_ram_round(unit+512,&n) && n==2*unit);
    CHECK(!vhd_ram_round(UINT64_MAX,&n));
    vhd_ram_budget budget = {64*unit,0,0};
    /* Interleaved creators/operation reservations under the one external lock:
     * no individual check can spend the same remaining capacity twice. */
    CHECK(vhd_ram_reserve(&budget,&a,40*unit));
    CHECK(!vhd_ram_reserve(&budget,&b,25*unit) && b==0 && budget.used==40*unit);
    CHECK(vhd_ram_reserve(&budget,&b,24*unit));
    CHECK(!vhd_ram_reserve(&budget,&a,41*unit) && a==40*unit);
    CHECK(vhd_ram_reserve(&budget,&b,0));
    CHECK(vhd_ram_reserve(&budget,&a,48*unit)); /* pre-operation +16 MiB */
    CHECK(vhd_ram_reserve(&budget,&a,42*unit)); /* actual AllocationSize */
    CHECK(vhd_ram_reserve(&budget,&a,0) && budget.used==0);
    for(unsigned i=0;i<1000;++i){
        CHECK(vhd_ram_reserve(&budget,&a,64*unit));
        CHECK(!vhd_ram_reserve(&budget,&b,unit));
        CHECK(vhd_ram_reserve(&budget,&a,0) && budget.used==0);
    }
    CHECK(vhd_ram_reserve(&budget,&c,8*unit));
    CHECK(vhd_ram_abandon(&budget,&c));
    CHECK(c==0 && budget.used==8*unit && budget.uncertain==8*unit);
    CHECK(!vhd_ram_reserve(&budget,&a,57*unit));
    CHECK(vhd_ram_reserve(&budget,&a,56*unit));
    CHECK(vhd_ram_reserve(&budget,&a,0) && budget.used==budget.uncertain);
    puts("PASS: production RAM policy/rounding, competing reservations, incremental reconciliation, repeat release and uncertainty");
    return 0;
}
