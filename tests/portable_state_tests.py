#!/usr/bin/env python3
"""Verify native/WASM network state compatibility and legacy disk bytes.

Run after configuring the native tree. Source emsdk first to include the
32-bit WASM / 64-bit native interchange checks.
"""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


def run(args, **kwargs):
    return subprocess.check_output(args, cwd=ROOT, **kwargs)


class PortableStateTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.temp = tempfile.TemporaryDirectory(prefix="portable-state-tests-")
        cls.addClassCleanup(cls.temp.cleanup)
        cls.native = str(Path(cls.temp.name) / "fixture")
        sources = ["tests/portable_state_fixture.cpp", "src/misc/portable_state.cpp"]
        flags = ["-std=gnu++14", "-DHAVE_CONFIG_H", "-I.", "-Iinclude", "-O1"]
        run([os.environ.get("CXX", "g++"), *flags, *sources, "-o", cls.native])
        cls.wasm = None
        if shutil.which("em++") and shutil.which("node"):
            cls.wasm = str(Path(cls.temp.name) / "fixture.js")
            run(["em++", *flags, *sources, "-fwasm-exceptions", "-sEXIT_RUNTIME=1",
                 "-sENVIRONMENT=node", "-o", cls.wasm])

    def test_native_boundaries_and_legacy_bytes(self):
        self.assertIn(b"legacy bytes preserved", run([self.native, "selftest"]))

    def test_cross_architecture_interchange(self):
        if not self.wasm:
            self.skipTest("Source emsdk and install Node to test WASM interchange")
        self.assertIn(b"legacy bytes preserved", run(["node", self.wasm, "selftest"]))
        native = run([self.native, "write"])
        wasm = run(["node", self.wasm, "write"])
        self.assertEqual(native, wasm)
        self.assertIn(b"pointer preserved", run([self.native], input=wasm))
        self.assertIn(b"pointer preserved", run(["node", self.wasm], input=native))


if __name__ == "__main__":
    unittest.main()
