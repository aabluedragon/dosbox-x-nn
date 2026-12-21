#!/usr/bin/env python3
"""DOS and shell behaviour that programs and batch files rely on, using a built DOSBox-X executable.

Each case worked before DOSBox-X 2026.12.01 was merged and stopped working with it: FCB writes that
left INT 1Ah's results in the caller's registers, and redirection that was dropped for a command the
shell's new command-type check did not recognise ("echo.>file", "dir/b > file", an alias, "..\\prog")
or handed to a batch file as its arguments ("call sub.bat > nul").

Run: python3 tests/dos_compat_tests.py [--binary /path/to/dosbox-x]
Needs nasm for the FCB test; DOSBox-X runs with its silent SDL driver.
"""

import argparse
import os
from pathlib import Path
import shutil
import struct
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]
BINARY = ROOT / "src" / "dosbox-x"
# mov ah,9 / mov dx,108h / int 21h / ret / "hi$"
HI_COM = b"\xb4\x09\xba\x08\x01\xcd\x21\xc3hi$"


class DosCompatTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory(prefix="dos compat ")
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        self.drive = self.root / "drive"
        self.drive.mkdir()

    def dos(self, commands):
        (self.drive / "TEST.BAT").write_bytes(("@echo off\r\n" + "\r\n".join(commands) + "\r\n").encode("ascii"))
        conf = self.root / "test.conf"
        conf.write_text("[sdl]\noutput=surface\n[dosbox]\nmemsize=16\n[cpu]\ncycles=fixed 10000\n"
                        f'[autoexec]\n@echo off\nmount c "{self.drive}"\nc:\ncall TEST.BAT\nexit\n')
        env = dict(os.environ, SDL_VIDEODRIVER="dummy", SDL_AUDIODRIVER="dummy")
        result = subprocess.run([str(BINARY), "-silent", "-noconfig", "-conf", str(conf), "-nomenu", "-nogui"],
                                cwd=self.root, env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=120)
        self.assertEqual(result.returncode, 0, result.stdout.decode(errors="replace")[-4000:])

    def read(self, name):
        path = self.drive / name
        self.assertTrue(path.exists(), f"{name} was not written")
        return path.read_bytes()

    @unittest.skipUnless(shutil.which("nasm"), "install nasm first")
    def test_fcb_writes_leave_the_callers_registers_alone(self):
        subprocess.run(["nasm", "-f", "bin", str(ROOT / "tests/fcb_write_probe.asm"), "-o", str(self.drive / "FCB.COM")], check=True)
        self.dos(["FCB.COM"])
        al, cx, dx, seq_cx, seq_dx, seq_al, fcb, fcb2 = struct.unpack("<BHHHHBHH", self.read("RES.BIN"))
        self.assertEqual((al, cx), (0, 100), "AH=28h reports the 100 records it was asked to write")
        self.assertEqual(dx, fcb, "AH=28h leaves DX, the FCB, as it was")
        self.assertEqual(self.read("FCBOUT.BIN"), b"A" * 100)
        self.assertEqual((seq_cx, seq_dx), (0xAAAA, fcb2), "AH=15h leaves CX and DX as they were")
        self.assertEqual(seq_al, 0, "a second sequential write with the same DX succeeds")
        self.assertEqual(self.read("FCBSEQ.BIN"), b"A" * 32)

    def test_redirection_of_a_command_followed_directly_by_its_argument(self):
        (self.drive / "HI.COM").write_bytes(HI_COM)
        self.dos(["echo.>DOT.TXT", "echo first>APPEND.TXT", "echo. >> APPEND.TXT", "dir/b HI.COM > SLASH.TXT",
                  "dir /b HI.COM > SPACE.TXT", "HI/x > PROGRAM.TXT"])
        self.assertEqual(self.read("DOT.TXT"), b"\r\n")
        self.assertEqual(self.read("APPEND.TXT"), b"first\r\n\r\n")
        self.assertEqual(self.read("SLASH.TXT").split(), [b"HI.COM"])
        self.assertEqual(self.read("SPACE.TXT").split(), [b"HI.COM"])
        self.assertEqual(self.read("PROGRAM.TXT"), b"hi")

    def test_redirection_of_an_alias_and_of_a_program_in_the_parent_folder(self):
        (self.drive / "HI.COM").write_bytes(HI_COM)
        (self.drive / "SUB").mkdir()
        self.dos(["alias greet=HI", "greet > ALIAS.TXT", "cd SUB", "..\\HI > ..\\PARENT.TXT", "cd .."])
        self.assertEqual(self.read("ALIAS.TXT"), b"hi")
        self.assertEqual(self.read("PARENT.TXT"), b"hi")

    def test_redirection_is_not_an_argument_of_a_batch_file(self):
        (self.drive / "SUB.BAT").write_bytes(b'@echo off\r\nif "%1"=="" echo none>> ARGS.TXT\r\n'
                                             b'if not "%1"=="" echo some>> ARGS.TXT\r\necho printed\r\n')
        self.dos(["call SUB.BAT > NUL", "call SUB.BAT > OUT.TXT", "call SUB.BAT given > NUL"])
        self.assertEqual(self.read("ARGS.TXT").split(), [b"none", b"none", b"some"])
        # as in MS-DOS, the file is created but the batch file's own output is not redirected into it
        self.assertEqual(self.read("OUT.TXT"), b"")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--binary", type=Path, default=BINARY)
    args, remaining = parser.parse_known_args()
    BINARY = args.binary.resolve()
    unittest.main(argv=[__file__] + remaining)
