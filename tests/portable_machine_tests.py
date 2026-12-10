#!/usr/bin/env python3
"""Exercise portable snapshots of a real DOSBox machine, including OPL handlers.

Build src/dosbox-x first. Runs two native rollback peers over loopback, without
external services or a display; scalar codec tests are in portable_state_tests.py.
"""
import os
from pathlib import Path
import socket
import subprocess
import tempfile
import time
import unittest
ROOT = Path(__file__).resolve().parents[1]

@unittest.skipUnless((ROOT/'src/dosbox-x').exists(), 'build the native emulator first')
class PortableMachineTests(unittest.TestCase):
    def test_real_machine_snapshot_and_join(self):
        with tempfile.TemporaryDirectory(prefix='nn-portable-machine-') as name:
            folder = Path(name)
            with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as reserved:
                reserved.bind(('127.0.0.1', 0))
                port = reserved.getsockname()[1]
            processes, logs = [], []
            env = dict(os.environ, SDL_VIDEODRIVER='dummy', SDL_AUDIODRIVER='dummy')
            try:
                for role in ['host', 'guest']:
                    work = folder/role
                    game = work/'game'
                    game.mkdir(parents=True)
                    (game/'NNGO.BAT').write_bytes(b'@echo PORTABLE_STATE_GAME_STARTED\r\n')
                    conf = work/'test.conf'
                    conf.write_text(f'''[sdl]
output=surface
showmenu=false
[dosbox]
memsize=16
[cpu]
core=normal
cycles=fixed 10000
[midi]
mididevice=none
[dos]
log console=true
[streamnet]
streamnet=true
mode=rollback
players=2
autorun=NNGO
[autoexec]
mount c "{game}"
c:
''')
                    log = open(work/'run.log', 'w')
                    logs.append(log)
                    args = ['-streamnet-server', str(port)] if role == 'host' else ['-streamnet-connect', f'127.0.0.1:{port}']
                    processes.append(subprocess.Popen([str(ROOT/'src/dosbox-x'), '-conf', str(conf), '-noconsole', *args], cwd=work, env=env, stdout=log, stderr=subprocess.STDOUT))
                    if role == 'host':
                        limit = time.monotonic()+15
                        while time.monotonic()<limit:
                            text=(work/'run.log').read_text(errors='replace')
                            if 'waiting for' in text.lower():
                                break
                            if processes[-1].poll() is not None:
                                self.fail(text[-8000:])
                            time.sleep(.05)
                limit = time.monotonic()+60
                while time.monotonic()<limit:
                    texts=[(folder/r/'run.log').read_text(errors='replace') for r in ['host','guest']]
                    self.assertFalse(any('unable to save portable machine state' in t or 'could not load the server' in t for t in texts), '\n'.join(t[-8000:] for t in texts))
                    if all('PORTABLE_STATE_GAME_STARTED' in t for t in texts) and 'resync: took the server' in texts[1]:
                        return
                    if any(p.poll() is not None for p in processes):
                        self.fail('\n'.join(t[-8000:] for t in texts))
                    time.sleep(.1)
                self.fail('Snapshot join did not finish:\n'+'\n'.join(t[-8000:] for t in texts))
            finally:
                for process in processes:
                    if process.poll() is None:
                        process.terminate()
                for process in processes:
                    try:
                        process.wait(timeout=5)
                    except subprocess.TimeoutExpired:
                        process.kill()
                        process.wait()
                for log in logs:
                    log.close()

if __name__ == '__main__':
    unittest.main()
