#!/usr/bin/env bash
# Build the portable tests out of tree. Only the probe generators use Python.
set -euo pipefail
cd "$(dirname "$0")/.."
work=$(mktemp -d)
trap 'rm -rf -- "$work"' EXIT
cc=${CC:-cc}
flags=(-std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror
       -Iinclude -Isrc/common -Isrc/kernel -Itests/support -I"$work")
if [[ ${SANITIZE:-0} == 1 ]]; then
    flags+=(-g -fsanitize=address,undefined -fno-omit-frame-pointer)
fi

for probe in zero_dispatch large_io deferred_tail; do
    python3 -B "tools/driver/make_${probe}_probe.py" --driver src/kernel/driver.c \
        --output "$work/${probe}_body.inc"
done
python3 -B tools/driver/make_create_probe.py --driver src/kernel/driver.c \
    --writer src/kernel/writable_kernel.c --output "$work/create_admission_body.inc"
python3 -B tools/driver/make_ram_chain_probe.py --source src/kernel/chain_kernel.c \
    --output "$work/ram_chain_body.inc"
python3 -B tools/driver/make_file_shrink_probe.py --source src/kernel/storage_kernel.c \
    --header src/kernel/storage_kernel.h --output "$work/file_shrink_body.inc"

sources=(src/common/*.c tests/support/*.c
         src/kernel/{fixed_image,dynamic_image,differencing_image,readonly_image,readonly_chain,ram_budget,zero_control}.c)
for source in "${sources[@]}"; do
    "$cc" "${flags[@]}" -c "$source" -o "$work/$(basename "$source" .c).o"
done
ar rcs "$work/libtests.a" "$work"/*.o

count=0
run_cases() {
    local name=$1 test_case
    shift
    if (( $# == 0 )); then
        "$work/$name"
        ((count+=1))
    else
        for test_case in "$@"; do
            printf 'Running %s.%s\n' "$name" "$test_case"
            "$work/$name" "$test_case"
            ((count+=1))
        done
    fi
    printf 'Passed %s\n' "$name"
}

run_suite() {
    "$cc" "${flags[@]}" "tests/unit/${1}_tests.c" "$work/libtests.a" -o "$work/$1"
    run_cases "$@"
}

run_suite metadata footer header malformed arithmetic layouts
run_suite fixed_writer admission qualification bytes bounds partial states scope resources faults crashes trace
run_suite chain_reader reads depth admission locators identity binding limits failures sharing layouts boundaries
run_suite sparse_writer SW-T{01..15} F01 F02 F03 F14 F15
run_suite zero_aware_write absent mixed repopulate preflight failures compound exclusions
run_suite readonly_chain
run_suite ram_budget
run_suite ram_chain
run_suite create_admission
run_suite zero_dispatch
run_suite large_io_dispatch
run_suite file_shrink admission success bounds failures pending allocation_disabled remote ordinary
run_suite compaction_tail success noop recovery pins reopen failures persistence gates

# Keep the standalone default-off cases and exercise the same ZERO and RAM
# operations with AIM's ordinary feature definitions on every linked source.
worker=(tests/unit/deferred_tail_worker_tests.c src/kernel/tail_maintenance.c
        -DFILE_SHRINK_TEST_CAPACITY=25165824)
shared_cases=(discard_{unaligned,bounds,sparse,exclusions,native_failure,flush_failure,cancel,closing}
              discard_{host_blocks,ram_blocks,block_interruptions,ram_edges}
              ram_compact_{zero,write,failure,guards,snapshot,full_quota,quota_rejections,snapshot_cancel})
"$cc" "${flags[@]}" -DVHD_KERNEL_TAIL_MAINTENANCE=0 tests/unit/kernel_tail_tests.c \
    src/kernel/tail_maintenance.c "$work/libtests.a" -o "$work/kernel_tail"
run_cases kernel_tail admission
"$cc" "${flags[@]}" "${worker[@]}" "$work/libtests.a" -o "$work/worker_default"
run_cases worker_default disabled "${shared_cases[@]}"

"$cc" "${flags[@]}" -DVHD_KERNEL_AUTOMATIC_HOST_RECLAIM=1 -DVHD_KERNEL_TAIL_MAINTENANCE=0 \
    -DVHD_DYNAMIC_IMAGE_ZERO_AWARE_FILE_WRITE=0 "${worker[@]}" "${sources[@]}" -o "$work/worker_aim"
run_cases worker_aim host_{idle,logical,disabled,lifetime,failures,inventory,snapshot} "${shared_cases[@]}"
printf 'Passed %d cases\n' "$count"
