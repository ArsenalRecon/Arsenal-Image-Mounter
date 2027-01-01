"""Extract real device/file queue, worker, and teardown bodies for the host model."""

import argparse
import hashlib
from pathlib import Path


def region(source, start, end):
    if source.count(start) != 1 or source.count(end) != 1:
        raise ValueError("deferred-tail production boundaries changed")
    first = source.index(start)
    last = source.index(end, first)
    return source[first:last]


def extract(source):
    sections = {
        "DEFERRED_TEST_TYPES": region(source, "#define VHD_MAX_OPENS", "_Static_assert(((FSCTL_SET_ZERO_DATA")
        + region(source, "typedef struct vhd_open", "DRIVER_INITIALIZE DriverEntry;"),
        "DEFERRED_TEST_COMPLETION": region(source, "static NTSTATUS complete(PIRP", "static void csq_insert("),
        "DEFERRED_TEST_CLEANUP": "#if VHD_KERNEL_DEFERRED_MAINTENANCE\n"
        + region(source, "static BOOLEAN queue_tail_maintenance(", "static NTSTATUS copy_result(PIRP irp,"),
        "DEFERRED_TEST_TRANSFER": region(source, "static NTSTATUS transfer(vhd_open *file,", "static NTSTATUS zero_data("),
        "DEFERRED_TEST_WORKER": region(source, "static NTSTATUS zero_data(", "static NTSTATUS enqueue(vhd_device *device"),
    }
    return ("/* Actual driver.c SHA-256: " + hashlib.sha256(source.encode()).hexdigest() + " */\n"
            + "".join("#ifdef " + name + "\n" + body + "#endif\n" for name, body in sections.items()))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--driver", required=True, type=Path)
    parser.add_argument("--output", required=True, type=Path)
    args = parser.parse_args()
    args.output.write_text(extract(args.driver.read_text(encoding="utf-8")), encoding="utf-8")
