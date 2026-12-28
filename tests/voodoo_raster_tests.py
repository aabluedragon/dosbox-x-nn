#!/usr/bin/env python3
"""The software Voodoo card's SIMD drawing against its general drawing, with random settings, native and WASM."""
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import unittest
ROOT=Path(__file__).resolve().parents[1]
class VoodooRasterTests(unittest.TestCase):
    def run_fixture(self,wasm):
        with tempfile.TemporaryDirectory(prefix='nn-voodoo-raster-') as name:
            exe=Path(name)/('probe.js' if wasm else 'probe')
            sdl=['-sUSE_SDL=2'] if wasm else subprocess.check_output(['sdl2-config','--cflags'],text=True).split()
            cmd=['em++' if wasm else os.environ.get('CXX','g++'),'-DHAVE_CONFIG_H','-Isrc','-I.','-Iinclude',*sdl,'-std=gnu++14','-O2','-w',
                 '-fno-strict-aliasing','tests/voodoo_raster_fixture.cpp','-o',str(exe)]
            if wasm:cmd+=['-msimd128','-DEMSCRIPTEN=1','-sALLOW_MEMORY_GROWTH','-sENVIRONMENT=node','-sEXIT_RUNTIME=1']
            built=subprocess.run(cmd,cwd=ROOT,stdout=subprocess.PIPE,stderr=subprocess.STDOUT,text=True)
            self.assertEqual(built.returncode,0,built.stdout[-3000:])
            ran=subprocess.run((['node'] if wasm else [])+[str(exe),os.environ.get('VOODOO_SETTINGS','8000')],stdout=subprocess.PIPE,text=True)
            self.assertEqual(ran.returncode,0,ran.stdout[-3000:])
            self.assertRegex(ran.stdout,r' 0 triangles wrong; .* 0 wrong')
            if not re.search(r'^0 of',ran.stdout,re.M):print(ran.stdout.strip())
    def test_native(self):self.run_fixture(False)
    @unittest.skipUnless(shutil.which('em++') and shutil.which('node'),'needs em++ and node')
    def test_wasm(self):self.run_fixture(True)
if __name__=='__main__':unittest.main()
