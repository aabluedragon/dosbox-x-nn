#!/usr/bin/env python3
"""Check real I/O delay helpers on native and WASM, including shared timing.

Configure the native tree first; build-wasm.sh also supplies the WASM config.
The fixture links only the delay helpers and stubs the unrelated state registry.
"""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class IoDelayTests(unittest.TestCase):
    def test_native_and_wasm(self):
        with tempfile.TemporaryDirectory(prefix='nn-io-delay-') as name:
            for wasm in [False, True]:
                if wasm and not (shutil.which('em++') and shutil.which('node') and
                                 (ROOT/'build-wasm/tree/config.h').is_file()):
                    continue
                exe = Path(name)/('probe.js' if wasm else 'probe')
                cmd = ['em++' if wasm else os.environ.get('CXX', 'g++'),
                       '-std=gnu++14', '-O2', '-DHAVE_CONFIG_H',
                       '-ffunction-sections', '-fdata-sections']
                if wasm:
                    cmd += ['-DEMSCRIPTEN=1', '-Ibuild-wasm/tree', '-fwasm-exceptions',
                            '-sENVIRONMENT=node', '-sEXIT_RUNTIME=1']
                else:
                    cmd += ['-Wl,--gc-sections']
                cmd += ['-I.', '-Iinclude', 'tests/io_delay_fixture.cpp', '-o', str(exe)]
                subprocess.run(cmd, cwd=ROOT, check=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
                output = subprocess.check_output(['node', str(exe)] if wasm else [str(exe)])
                self.assertIn(b'shared I/O timing and large cycle products match', output)


if __name__ == '__main__':
    unittest.main()
