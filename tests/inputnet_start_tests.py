#!/usr/bin/env python3
"""Start InputNet at both DOS prompts, exchange portable state and autorun.
Requires a built native executable and nasm. Exercises CPU state loading while
rollback is inactive, and confirms that both guests execute the same program.
"""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import time
import unittest
ROOT=Path(__file__).resolve().parents[1]
CONFIG='''[sdl]
output=surface
showmenu=false
[dosbox]
machine=svga_s3
memsize=16
[cpu]
core=dynamic
cycles=fixed 6000
[sblaster]
sbtype=sb16
oplemu=compat
[joystick]
joysticktype=none
[streamnet]
streamnet=true
mode=lockstep
players=2
autorun=RBPROBE
desync check=100
'''
@unittest.skipUnless(shutil.which('nasm') and (ROOT/'src/dosbox-x').exists(),'build dosbox-x and install nasm first')
class InputNetStartupTests(unittest.TestCase):
    def test_portable_state_and_synchronized_autorun(self):self.run_session()
    def test_choice_timeout_before_the_program_keeps_the_machines_together(self):
        # CHOICE /T counts emulated time in a session, so that every machine leaves it at the same instant
        self.run_session(CONFIG.replace('autorun=RBPROBE','autorun=RBGO'),{'RBGO.BAT':b'@echo off\r\nchoice /c:yn /t:y,3\r\nRBPROBE\r\n'})
    def run_session(self,config=CONFIG,files=None):
        import socket
        with socket.socket(socket.AF_INET,socket.SOCK_DGRAM) as probe:
            probe.bind(('127.0.0.1',0));port=probe.getsockname()[1]
        with tempfile.TemporaryDirectory(prefix='inputnet-start-') as name:
            root=Path(name);processes=[];logs=[]
            try:
                for role in ['host','guest']:
                    directory=root/role;directory.mkdir()
                    subprocess.run(['nasm','-f','bin',str(ROOT/'tests/rollbacknet_guest_probe.asm'),'-o',str(directory/'RBPROBE.COM')],check=True)
                    for filename,data in (files or {}).items():(directory/filename).write_bytes(data)
                    (directory/'run.conf').write_text(config+f'\n[autoexec]\n@echo off\nmount c "{directory}"\nc:\n')
                    log=open(directory/'run.log','w');logs.append(log)
                    option=['-streamnet-server',str(port)] if role=='host' else ['-streamnet-connect',f'127.0.0.1:{port}']
                    processes.append(subprocess.Popen([str(ROOT/'src/dosbox-x'),'-conf',str(directory/'run.conf'),*option,'-noconsole'],env=dict(os.environ,SDL_VIDEODRIVER='dummy',SDL_AUDIODRIVER='dummy'),stdout=log,stderr=subprocess.STDOUT))
                    time.sleep(.5)
                deadline=time.monotonic()+60
                while time.monotonic()<deadline and not all((root/r/'RBPASS.BIN').exists() for r in ['host','guest']):time.sleep(.1)
                result={r:(root/r/'RBPASS.BIN').read_bytes() if (root/r/'RBPASS.BIN').exists() else None for r in ['host','guest']}
                diagnostics='\n'.join((root/r/'run.log').read_text()[-2500:] for r in ['host','guest'])
                self.assertIsNotNone(result['host'],diagnostics);self.assertEqual(result['host'],result['guest'],diagnostics)
                self.assertEqual(len(result['host']),6)
                self.assertEqual(int.from_bytes(result['host'][4:6],'little'),200)
                for role in ['host','guest']:
                    text=(root/role/'run.log').read_text();self.assertIn('session running with 2 participant',text)
                    self.assertNotIn('unable to load portable',text)
                    self.assertNotIn('no longer matches participant',text)
            finally:
                for p in processes:
                    if p.poll() is None:p.terminate()
                for p in processes:
                    try:p.wait(timeout=10)
                    except subprocess.TimeoutExpired:p.kill();p.wait()
                for log in logs:log.close()
if __name__=='__main__':unittest.main()
