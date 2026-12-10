#!/usr/bin/env python3
"""Exercise the real native UART through the direct RTC client adapter.
Build src/dosbox-x, ./build-browsernet.sh and `cargo build --example rtc_peer`
first. No browser policy changes or additional emulator listeners are needed.
"""
import json
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import time
import unittest
ROOT = Path(__file__).resolve().parents[1]
TARGET = Path(os.environ.get('CARGO_TARGET_DIR', ROOT / 'build-browsernet'))

@unittest.skipUnless(shutil.which('nasm') and (TARGET / 'debug/examples/rtc_peer').exists(), 'build rtc_peer and install nasm first')
class NativeRtcClientTests(unittest.TestCase):
    def test_serial_all_bytes(self):
        with tempfile.TemporaryDirectory(prefix='dosbox-rtc-') as name:
            folder = Path(name)
            subprocess.run(['nasm', '-f', 'bin', str(ROOT/'tests/browsernet_serial_probe.asm'), '-o', str(folder/'PROBE.COM')], check=True)
            conf = f'''[sdl]
output=surface
showmenu=false
[dosbox]
memsize=16
[cpu]
core=normal
cycles=fixed 30000
[serial]
serial1=nullmodem server:127.0.0.1 port:2130 sock:1
[autoexec]
@echo off
mount c "{folder}"
c:
PROBE.COM
'''
            (folder/'client.conf').write_text(conf)
            env = dict(os.environ, SDL_VIDEODRIVER='dummy', SDL_AUDIODRIVER='dummy', NN_BROWSER_CLIENT='serial',
                       NN_BROWSER_OFFER_FILE=str(folder/'offer.json'), NN_BROWSER_ANSWER_FILE=str(folder/'answer.json'),
                       NN_BROWSER_STATUS_FILE=str(folder/'status.json'))
            with open(folder/'peer.log','w') as peerlog, open(folder/'native.log','w') as log:
                peer = subprocess.Popen([str(TARGET/'debug/examples/rtc_peer'), 'serial', str(folder/'offer.json'), str(folder/'answer.json')], stdout=peerlog, stderr=subprocess.STDOUT)
                game = subprocess.Popen([str(ROOT/'src/dosbox-x'), '-conf', str(folder/'client.conf'), '-noconsole'], cwd=ROOT, env=env, stdout=log, stderr=subprocess.STDOUT)
                try:
                    deadline=time.monotonic()+70
                    while time.monotonic()<deadline and not (folder/'SERPASS.TXT').exists() and game.poll() is None:
                        time.sleep(.1)
                    self.assertTrue((folder/'SERPASS.TXT').exists(), (folder/'native.log').read_text())
                    self.assertIn('SERIAL CROSSPLAY PASS', (folder/'SERPASS.TXT').read_text())
                    self.assertEqual(peer.wait(timeout=10), 0, (folder/'peer.log').read_text())
                    self.assertGreater(json.loads((folder/'status.json').read_text())['port'], 0)
                finally:
                    for process in [game,peer]:
                        if process.poll() is None: process.terminate()
                    for process in [game,peer]:
                        try: process.wait(timeout=5)
                        except subprocess.TimeoutExpired: process.kill(); process.wait()

if __name__ == '__main__': unittest.main()
