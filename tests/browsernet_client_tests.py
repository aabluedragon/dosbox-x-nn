#!/usr/bin/env python3
"""Exercise the real native UART through the direct RTC client adapter.
Build src/dosbox-x, ./build-browsernet.sh and `cargo build --example rtc_peer`
first. No browser policy changes or additional emulator listeners are needed.
"""
import json
import os
from pathlib import Path
import shutil
import socket
import struct
import subprocess
import tempfile
import time
import unittest
ROOT = Path(__file__).resolve().parents[1]
TARGET = Path(os.environ.get('CARGO_TARGET_DIR', ROOT / 'build-browsernet'))

class NativeRtcClientTests(unittest.TestCase):
    def test_ipx_registration_retries_reuse_one_slot(self):
        with tempfile.TemporaryDirectory(prefix='dosbox-rtc-ipx-server-') as name, socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as probe:
            folder = Path(name)
            probe.bind(('127.0.0.1', 0))
            port = probe.getsockname()[1]
            probe.close()
            (folder/'server.conf').write_text(f'''[sdl]
output=surface
showmenu=false
[cpu]
core=normal
cycles=fixed 10000
[ipx]
ipx=true
[autoexec]
ipxnet startserver {port}
''')
            env = dict(os.environ, SDL_VIDEODRIVER='dummy', SDL_AUDIODRIVER='dummy', NN_BROWSER_HOST='1',
                       NN_BROWSER_STATUS_FILE=str(folder/'status.json'))
            with open(folder/'native.log', 'w') as log:
                game = subprocess.Popen([str(ROOT/'src/dosbox-x'), '-conf', str(folder/'server.conf'), '-noconsole'], cwd=folder, env=env, stdout=log, stderr=subprocess.STDOUT)
                try:
                    deadline = time.monotonic() + 15
                    while not (folder/'status.json').exists() and time.monotonic() < deadline:
                        time.sleep(.05)
                    self.assertTrue((folder/'status.json').exists(), (folder/'native.log').read_text(errors='replace'))
                    request = bytearray(30)
                    request[:4] = b'\xff\xff\x00\x1e'
                    request[16:18] = request[28:30] = b'\x00\x02'
                    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as first, socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as second:
                        for client, count in [(first, 20), (second, 1)]:
                            client.settimeout(3)
                            for _ in range(count):
                                client.sendto(request, ('127.0.0.1', port))
                                reply, _ = client.recvfrom(1024)
                                self.assertEqual(len(reply), 30)
                finally:
                    game.terminate()
                    try:
                        game.wait(timeout=5)
                    except subprocess.TimeoutExpired:
                        game.kill()
                        game.wait()

    def test_ipx_small_registration_buffer_keeps_stun_out_of_guest(self):
        with tempfile.TemporaryDirectory(prefix='dosbox-rtc-ipx-') as name, socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as server:
            folder = Path(name)
            server.bind(('127.0.0.1', 0))
            server.settimeout(15)
            (folder/'client.conf').write_text(f'''[sdl]
output=surface
showmenu=false
[ipx]
ipx=true
[dos]
log console=true
[autoexec]
ipxnet connect 127.0.0.1 {server.getsockname()[1]}
exit
''')
            with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as reserved:
                reserved.bind(('127.0.0.1', 0))
                client_port = reserved.getsockname()[1]
            env = dict(os.environ, SDL_VIDEODRIVER='dummy', SDL_AUDIODRIVER='dummy', NN_BROWSER_CLIENT='ipx',
                       NN_BROWSER_PORT=str(client_port), NN_BROWSER_STATUS_FILE=str(folder/'status.json'))
            with open(folder/'native.log', 'w') as log:
                game = subprocess.Popen([str(ROOT/'src/dosbox-x'), '-conf', str(folder/'client.conf'), '-noconsole'], cwd=folder, env=env, stdout=log, stderr=subprocess.STDOUT)
                try:
                    deadline = time.monotonic() + 15
                    while not (folder/'status.json').exists() and time.monotonic() < deadline:
                        time.sleep(.05)
                    self.assertTrue((folder/'status.json').exists(), (folder/'native.log').read_text(errors='replace'))
                    self.assertEqual(json.loads((folder/'status.json').read_text())['port'], client_port)
                    address = ('127.0.0.1', client_port)
                    # Longer than IPXNET's 30-byte registration receive buffer.
                    # Truncation makes a valid STUN message look like legacy UDP.
                    stun = struct.pack('!HHI', 1, 60, 0x2112a442) + bytes(12) + bytes(60)
                    server.sendto(stun, address)
                    server.sendto(b'unrelated UDP', address)
                    time.sleep(.15)
                    ack = bytearray(30)
                    ack[:4] = b'\xff\xff\x00\x1e'
                    ack[10:16] = bytes([10, 20, 30, 40, 18, 52])
                    ack[16:18] = ack[28:30] = b'\x00\x02'
                    server.sendto(ack, address)
                    self.assertEqual(game.wait(timeout=15), 0)
                    self.assertIn('IPX address is 10:20:30:40:18:52', (folder/'native.log').read_text(errors='replace'))
                finally:
                    if game.poll() is None:
                        game.terminate()
                        try:
                            game.wait(timeout=5)
                        except subprocess.TimeoutExpired:
                            game.kill()
                            game.wait()

    def test_ipx_missing_browser_library_refuses_legacy_fallback(self):
        with tempfile.TemporaryDirectory(prefix='dosbox-rtc-no-library-') as name, socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as server:
            folder = Path(name)
            server.bind(('127.0.0.1', 0))
            server.settimeout(.3)
            (folder/'client.conf').write_text('[sdl]\noutput=surface\nshowmenu=false\n[ipx]\nipx=true\n[autoexec]\nipxnet connect 127.0.0.1 ' + str(server.getsockname()[1]) + '\nexit\n')
            env = dict(os.environ, SDL_VIDEODRIVER='dummy', SDL_AUDIODRIVER='dummy', NN_BROWSER_CLIENT='ipx',
                       NN_BROWSER_LIBRARY=str(folder/'missing-library.so'), NN_BROWSER_STATUS_FILE=str(folder/'status.json'))
            result = subprocess.run([str(ROOT/'src/dosbox-x'), '-conf', str(folder/'client.conf'), '-noconsole'], cwd=ROOT, env=env,
                                    stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=15, text=True)
            self.assertEqual(result.returncode, 0, result.stdout)
            self.assertEqual(json.loads((folder/'status.json').read_text())['state'], 'error')
            self.assertIn('refusing a legacy UDP fallback', result.stdout)
            with self.assertRaises(socket.timeout):
                server.recvfrom(1024)

    @unittest.skipUnless(shutil.which('nasm') and (TARGET / 'debug/examples/rtc_peer').exists(), 'build rtc_peer and install nasm first')
    def test_serial_all_bytes(self):
        self.serial_all_bytes(False)

    @unittest.skipUnless(shutil.which('nasm') and (TARGET / 'debug/examples/rtc_peer').exists(), 'build rtc_peer and install nasm first')
    def test_serial_host_mailbox_all_bytes(self):
        self.serial_all_bytes(True)

    def serial_all_bytes(self, hosting):
        with tempfile.TemporaryDirectory(prefix='dosbox-rtc-') as name:
            folder = Path(name)
            with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as reserved:
                reserved.bind(('127.0.0.1', 0))
                port = reserved.getsockname()[1]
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
serial1=nullmodem {'nonlocal:1' if hosting else 'server:127.0.0.1'} port:{port} sock:1
[autoexec]
@echo off
mount c "{folder}"
c:
PROBE.COM
'''
            (folder/'client.conf').write_text(conf)
            env = dict(os.environ, SDL_VIDEODRIVER='dummy', SDL_AUDIODRIVER='dummy',
                       NN_BROWSER_OFFER_FILE=str(folder/'offer.json'), NN_BROWSER_ANSWER_FILE=str(folder/'answer.json'),
                       NN_BROWSER_STATUS_FILE=str(folder/'status.json'))
            env.pop('NN_BROWSER_CLIENT', None)
            env.update({'NN_BROWSER_HOST':'1'} if hosting else {'NN_BROWSER_CLIENT':'serial'})
            with open(folder/'peer.log','w') as peerlog, open(folder/'native.log','w') as log:
                peer = subprocess.Popen([str(TARGET/'debug/examples/rtc_peer'), 'serial', str(folder/'offer.json'), str(folder/'answer.json')], stdout=peerlog, stderr=subprocess.STDOUT)
                game = subprocess.Popen([str(ROOT/'src/dosbox-x'), '-conf', str(folder/'client.conf'), '-noconsole'], cwd=ROOT, env=env, stdout=log, stderr=subprocess.STDOUT)
                try:
                    deadline=time.monotonic()+70
                    while time.monotonic()<deadline and not (folder/'SERPASS.TXT').exists() and game.poll() is None:
                        time.sleep(.1)
                    self.assertTrue((folder/'SERPASS.TXT').exists(), (folder/'native.log').read_text(errors='replace'))
                    self.assertIn('SERIAL CROSSPLAY PASS', (folder/'SERPASS.TXT').read_text())
                    self.assertEqual(peer.wait(timeout=10), 0, (folder/'peer.log').read_text())
                    if not hosting:
                        self.assertGreater(json.loads((folder/'status.json').read_text())['port'], 0)
                finally:
                    for process in [game,peer]:
                        if process.poll() is None: process.terminate()
                    for process in [game,peer]:
                        try: process.wait(timeout=5)
                        except subprocess.TimeoutExpired: process.kill(); process.wait()

if __name__ == '__main__': unittest.main()
