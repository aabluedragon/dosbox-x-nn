#!/usr/bin/env python3
"""Checks that a packaged DOSBox-X-NN can host players from the browser.

    python3 nukemnet/verify-browser-host.py <executable> [prefix command...]

Starts an IPX server the way NukemNet does and waits until the emulator reports that it hosts browser players, which it
does only with its browser transport library loaded. Then the game's own UDP port has to answer a browser's STUN
request (the library) and register a native IPX player (the emulator). A prefix command, such as an emulator for
another processor with its loader, goes in front of the executable.
"""
import json
import os
import socket
import struct
import subprocess
import sys
import tempfile
import time
from pathlib import Path

executable, prefix = Path(sys.argv[1]).resolve(), sys.argv[2:]


def ask(port, request, valid, attempts=20):
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as peer:
        peer.settimeout(1)
        for _ in range(attempts):
            peer.sendto(request, ('127.0.0.1', port))
            try:
                reply = peer.recv(2048)
            except OSError:  # no answer yet; Windows also reports a port that is not open yet
                time.sleep(.2)
                continue
            if valid(reply):
                return True
    return False


with tempfile.TemporaryDirectory(prefix='nn-browser-host-', ignore_cleanup_errors=True) as temp:
    folder = Path(temp)
    status, output = folder / 'status.json', folder / 'output.log'
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as probe:
        probe.bind(('127.0.0.1', 0))
        port = probe.getsockname()[1]
    (folder / 'test.conf').write_text('[sdl]\noutput=surface\nshowmenu=false\n[log]\nlogfile=dosbox.log\n[cpu]\ncore=normal\n'
                                      f'cycles=fixed 5000\n[ipx]\nipx=true\n[autoexec]\nipxnet startserver {port}\n')
    env = {**os.environ, 'SDL_VIDEODRIVER': 'dummy', 'SDL_AUDIODRIVER': 'dummy', 'HOME': temp,
           'NN_BROWSER_HOST': '1', 'NN_BROWSER_STATUS_FILE': str(status)}
    failure = None
    with output.open('w') as log:
        process = subprocess.Popen([*prefix, str(executable), '-conf', str(folder / 'test.conf'), '-fastlaunch'], cwd=folder,
                                   env=env, stdin=subprocess.DEVNULL, stdout=log, stderr=subprocess.STDOUT)
        try:
            stun = struct.pack('!HHI', 1, 0, 0x2112A442) + os.urandom(12)
            register = bytearray(30)
            register[:4] = b'\xff\xff\x00\x1e'
            register[16:18] = register[28:30] = b'\x00\x02'
            deadline = time.monotonic() + (120 if prefix else 60)
            while not status.exists() and process.poll() is None and time.monotonic() < deadline:
                # Once the IPX server answers, the status file is there or never comes.
                if ask(port, bytes(register), lambda reply: len(reply) == 30, 1):
                    break
            state = json.loads(status.read_text()) if status.exists() else None
            if process.poll() is not None:
                failure = f'the emulator ended with code {process.returncode}'
            elif not state or state.get('state') != 'hosting':
                failure = f'it does not host browser players (status: {state})'
            elif not ask(port, stun, lambda reply: reply[:2] == b'\x01\x01' and reply[4:20] == stun[4:20]):
                failure = 'no STUN answer from the browser transport library'
            elif not ask(port, bytes(register), lambda reply: len(reply) == 30):
                failure = 'no answer to a native IPX registration'
        finally:
            process.kill()
            process.wait()
    if failure:
        for file in (output, folder / 'dosbox.log'):
            if file.exists():
                print(f'--- {file.name}\n' + file.read_text(errors='replace')[-4000:])
        sys.exit(f'{executable}: {failure}')
print(f'{executable} hosts browser players')
