#!/usr/bin/env python3
"""Check every changed byte of a page with native and WASM SIMD comparators."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest
ROOT=Path(__file__).resolve().parents[1]
class MemoryEqualTests(unittest.TestCase):
    def test_native_and_wasm(self):
        with tempfile.TemporaryDirectory(prefix='nn-page-equal-') as name:
            for wasm in [False,True]:
                if wasm and not (shutil.which('em++') and shutil.which('node')):
                    continue
                exe=Path(name)/('probe.js' if wasm else 'probe')
                cmd=['em++' if wasm else os.environ.get('CXX','g++'),'-std=gnu++14','-O3','-Iinclude','tests/memory_equal_fixture.cpp','-o',str(exe)]
                if wasm:cmd+=['-msimd128','-sENVIRONMENT=node','-sEXIT_RUNTIME=1']
                subprocess.run(cmd,cwd=ROOT,check=True,stdout=subprocess.PIPE,stderr=subprocess.PIPE)
                output=subprocess.check_output(['node',str(exe)] if wasm else [str(exe)])
                self.assertIn(b'all offsets and changed bytes matched memcmp',output)
if __name__=='__main__':unittest.main()
