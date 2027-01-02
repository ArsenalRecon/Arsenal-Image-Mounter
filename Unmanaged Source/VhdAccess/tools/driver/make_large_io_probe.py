"""Compile actual dispatch/CSQ worker/transfer bodies against controlled OS APIs.

No copied request algorithm: changed or ambiguous extraction boundaries fail.
The model supplies scheduling/MDLs/rundown; it is not a loaded-driver test.
"""
import argparse
import hashlib
from pathlib import Path


def between(source, start, end):
    if source.count(start) != 1 or source.count(end) != 1:
        raise ValueError('large-I/O production boundaries changed')
    after = source.split(start, 1)[1]
    if end not in after:
        raise ValueError('large-I/O production boundaries reordered')
    return start + after.split(end, 1)[0]


def extract(source):
    complete = between(source, 'static NTSTATUS complete(PIRP irp,', 'static void csq_insert(')
    cancel = between(source, 'static void csq_cancel(PIO_CSQ csq, PIRP irp)\n{', 'static NTSTATUS create(')
    transfer = between(source, 'static NTSTATUS transfer(vhd_open *file,', 'static NTSTATUS zero_data(')
    zero = between(source, 'static NTSTATUS zero_data(', 'static void worker(void *context)\n{')
    work = between(source, 'static void worker(void *context)\n{', 'static void unload(')
    required = ('MmGetMdlByteCount', 'vhd_ram_begin', 'vhd_ram_end', 'vhd_kernel_writable_write',
                'IoCsqRemoveNextIrp', 'IoCsqInsertIrp', 'IRP_MJ_WRITE', 'complete_queued',
                'vhd_zero_control_decode', 'vhd_kernel_writable_trim_after_zero')
    body = complete + cancel + transfer + zero + work
    if any(name not in body for name in required):
        raise ValueError('incomplete large-I/O production extraction')
    return ('/* Actual driver.c request path; normalized SHA-256 ' +
            hashlib.sha256(source.encode()).hexdigest() + ' */\n' + body)


if __name__ == '__main__':
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--driver', type=Path, required=True)
    p.add_argument('--output', type=Path, required=True)
    args = p.parse_args()
    args.output.write_text(extract(args.driver.read_text(encoding='utf-8')), encoding='utf-8')
