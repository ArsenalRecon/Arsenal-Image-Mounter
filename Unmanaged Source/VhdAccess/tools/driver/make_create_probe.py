"""Extract production CREATE policy and writer admission, not a copied policy.

The host supplies Windows API/format-open doubles. Native owner tests separately
exercise real handle grants, NTFS permissions and the installed driver.
"""
import argparse
import hashlib
from pathlib import Path


def region(source, start, end):
    if source.count(start) != 1 or source.count(end) != 1:
        raise ValueError('production CREATE/admission boundaries changed')
    return start + source.split(start, 1)[1].split(end, 1)[0]


def extract(driver, writer):
    create = region(driver,
        '    ACCESS_MASK desired = stack->Parameters.Create.SecurityContext->DesiredAccess;',
        '    if (InterlockedIncrement(&device->opens) > VHD_MAX_OPENS)')
    # The ordinary opener delegates to the shared constructor. Include both;
    # private maintenance entry points/worker guards are not CREATE policy.
    admission = region(writer, 'static NTSTATUS open_writable(',
                       'NTSTATUS vhd_kernel_writable_open_tail(')
    ram = writer[writer.index('NTSTATUS vhd_kernel_writable_open_ram('):]
    close = region(writer, 'void vhd_kernel_writable_close(', 'NTSTATUS vhd_kernel_writable_open_ram(')
    call = region(driver, '                status = vhd_kernel_writable_open(&file->backing, &file->name,',
                  '\n            }\n        } else {\n            status = vhd_kernel_open_readonly') + '\n'
    digest = hashlib.sha256((driver + writer).encode()).hexdigest()
    return ('/* Production driver+writer SHA-256: ' + digest + ' */\n'
            '#ifdef CREATE_POLICY\n' + create + '#endif\n'
            '#ifdef CREATE_WRITER_CALL\n' + call + '#endif\n'
            '#ifdef WRITER_ADMISSION\n' + admission + '#endif\n'
            '#ifdef RAM_ADMISSION\n' + ram + '#endif\n'
            '#ifdef WRITER_CLOSE\n' + close + '#endif\n')


if __name__ == '__main__':
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--driver', type=Path, required=True)
    p.add_argument('--writer', type=Path, required=True)
    p.add_argument('--output', type=Path, required=True)
    a = p.parse_args()
    a.output.write_text(extract(a.driver.read_text(encoding='utf-8'),
                               a.writer.read_text(encoding='utf-8')), encoding='utf-8')
