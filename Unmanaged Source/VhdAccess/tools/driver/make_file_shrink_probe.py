"""Compile the actual file adapter with controlled NT calls, not a copied policy.

The portable model is not NTFS runtime qualification. Keep all production code
and declarations; remove only the native include replaced by test NT types.
"""
import argparse
import hashlib
from pathlib import Path


def extract(header, source):
    native = '#include <ntifs.h>\n'
    own = '#include "storage_kernel.h"\n'
    if header.count(native) != 1 or source.count(own) != 1:
        raise ValueError('file adapter include boundaries changed')
    digest = hashlib.sha256((header + source).encode()).hexdigest()
    return ('/* Actual file adapter; normalized header/source SHA-256: ' + digest + ' */\n' +
            header.replace(native, '', 1) + '\n' + source.replace(own, '', 1))


if __name__ == '__main__':
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--header', type=Path, required=True)
    p.add_argument('--source', type=Path, required=True)
    p.add_argument('--output', type=Path, required=True)
    a = p.parse_args()
    a.output.write_text(extract(a.header.read_text(), a.source.read_text()))
