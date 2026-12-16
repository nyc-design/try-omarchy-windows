#!/usr/bin/env python3
"""Check discard on disposable Windows raw files using the built QEMU in argv[1]."""

import ctypes
import json
from pathlib import Path
import subprocess
import sys
import tempfile

qemu = Path(sys.argv[1]).resolve(strict=True)
allocated = ctypes.WinDLL('kernel32', use_last_error=True).GetCompressedFileSizeW
allocated.argtypes = [ctypes.c_wchar_p, ctypes.c_void_p]
allocated.restype = ctypes.c_uint32
unit = 1024 * 1024
left = b'L' * unit
middle = b'M' * (16 * unit)
right = b'R' * unit

for aio, sparse, discard in [('threads', False, 'unmap'), ('threads', True, 'ignore'),
                             ('threads', True, 'unmap'), ('native', True, 'unmap')]:
    with tempfile.TemporaryDirectory() as folder:
        disk = Path(folder) / 'test.raw'
        disk.write_bytes(left + middle + right)
        if sparse:
            subprocess.run(['fsutil.exe', 'sparse', 'setflag', str(disk)], check=True, capture_output=True)
        before = allocated(str(disk), None)
        if before == 0xffffffff or before < len(middle):
            raise RuntimeError('The test disk must start with the full discard range allocated')

        # Use a relative filename so Windows paths cannot become QEMU options.
        drive = f'file=test.raw,if=none,id=data,format=raw,cache=none,aio={aio},discard={discard}'
        requests = [{'execute': 'qmp_capabilities'}]
        for operation in ['discard 19M 1M', 'discard 1M 16M', 'discard 1M 16M', 'flush']:
            requests.append({'execute': 'human-monitor-command',
                             'arguments': {'command-line': f'qemu-io data "{operation}"'}})
        requests.append({'execute': 'quit'})
        result = subprocess.run([qemu, '-machine', 'none,accel=tcg', '-display', 'none', '-nodefaults',
                                 '-S', '-qmp', 'stdio', '-drive', drive], cwd=folder, text=True,
                                input=''.join(json.dumps(item) + '\n' for item in requests),
                                stdout=subprocess.PIPE, timeout=30, check=True)
        replies = [json.loads(line) for line in result.stdout.splitlines() if line.strip()]
        if any('error' in reply for reply in replies) or sum('return' in reply for reply in replies) < len(requests) - 1:
            raise RuntimeError(f'Incomplete QEMU monitor commands: {replies}')

        release = sparse and discard == 'unmap'
        expected = left + (bytes(len(middle)) if release else middle) + right
        after = allocated(str(disk), None)
        print(f'{aio} sparse={sparse} discard={discard}: {before} to {after} allocated bytes')
        if disk.read_bytes() != expected:
            raise RuntimeError('Unexpected file length, discarded bytes or sentinel data')
        if after == 0xffffffff or (before - after != (len(middle) if release else 0)):
            raise RuntimeError('The allocated byte count did not change by the requested range')
