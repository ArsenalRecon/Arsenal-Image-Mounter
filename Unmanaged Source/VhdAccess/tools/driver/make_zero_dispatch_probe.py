"""Extract the actual production FSCTL dispatch case for a host-side regression.

This tests an already-delivered IRP. It does not simulate the Windows I/O
manager's per-handle access check; native Windows tests exercise that separately.
Fail visibly if the expected source boundaries change, rather than test a stale
copy of the admission policy.
"""
import argparse
import hashlib
from pathlib import Path


def extract(source):
    signature = 'static NTSTATUS dispatch(PDEVICE_OBJECT object, PIRP irp)'
    start = '    case IRP_MJ_FILE_SYSTEM_CONTROL:\n'
    end = '    case IRP_MJ_WRITE:\n'
    if source.count(signature) != 1:
        raise ValueError('cannot uniquely locate production dispatch')
    dispatch = source.split(signature, 1)[1]
    if dispatch.count(start) != 1:
        raise ValueError('cannot uniquely locate production FSCTL case')
    case = start + dispatch.split(start, 1)[1].split(end, 1)[0]
    if end not in dispatch.split(start, 1)[1] or 'enqueue(device, file, irp)' not in case:
        raise ValueError('production FSCTL case boundaries changed')
    return case


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--driver', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    source = args.driver.read_text(encoding='utf-8')
    case = extract(source)
    args.output.write_text('/* Actual driver.c FSCTL case; normalized source SHA-256: ' +
        hashlib.sha256(source.encode()).hexdigest() + ' */\n' + case, encoding='utf-8')
