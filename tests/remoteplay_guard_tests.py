#!/usr/bin/env python3
"""Remote play: what a viewer presses in a game must not reach the host's DOS prompt.
Requires a built native executable and nasm. A viewer written here (the NNRP
datagrams of src/hardware/remoteplay.cpp) joins a host whose batch file runs a
program, presses keys in that program and ends it.
"""
import os
from pathlib import Path
import shutil
import socket
import struct
import subprocess
import tempfile
import time
import unittest
ROOT=Path(__file__).resolve().parents[1]
RP_HELLO,RP_WELCOME,RP_INPUT,RP_INPUTACK=1,2,6,7
RPEV_KEY=1
CONFIG='''[sdl]
output=surface
showmenu=false
[dosbox]
machine=svga_s3
memsize=16
[cpu]
core=normal
cycles=fixed 6000
[joystick]
joysticktype=none
[streamnet]
streamnet=true
mode=remote
'''
def keyboard_keys():
    """The numbers of KBD_KEYS, which the viewer sends, from include/keyboard.h."""
    text=(ROOT/'include/keyboard.h').read_text(errors='replace')
    body=text[text.index('enum KBD_KEYS'):];body=body[body.index('{')+1:body.index('KBD_LAST')]
    names=[]
    for line in body.splitlines():
        line=line.split('//')[0]
        while '/*' in line and '*/' in line:line=line[:line.index('/*')]+line[line.index('*/')+2:]
        names+=[name.strip() for name in line.split(',') if name.strip()]
    return {name:number for number,name in enumerate(names)}
def packet(kind,body=b''):return b'NNRP'+bytes([1,kind])+body
class Viewer:
    def __init__(self,port):
        self.sock=socket.socket(socket.AF_INET,socket.SOCK_DGRAM);self.sock.settimeout(.05)
        self.host=('127.0.0.1',port);self.session=0x4e4e5250;self.sent=0;self.applied=0;self.welcome=False;self.hello_at=0
    def close(self):self.sock.close()
    def hello(self):
        name=b'tester';self.sock.sendto(packet(RP_HELLO,bytes([len(name)])+name+struct.pack('<I',self.session)),self.host)
        self.hello_at=time.monotonic()
    def pump(self,seconds):
        """Keeps the session alive and reads what the host sends (video and sound are ignored)."""
        end=time.monotonic()+seconds
        while time.monotonic()<end:
            if time.monotonic()-self.hello_at>.5:self.hello()
            try:data,_=self.sock.recvfrom(2048)
            except socket.timeout:continue
            if len(data)<6 or data[:4]!=b'NNRP':continue
            if data[5]==RP_WELCOME:self.welcome=True
            elif data[5]==RP_INPUTACK and len(data)>=10:self.applied=max(self.applied,struct.unpack_from('<I',data,6)[0])
    def keys(self,events):
        """Sends key events until the host says that it has taken them."""
        first=self.sent+1;self.sent+=len(events)
        body=b''.join(struct.pack('<BHB',RPEV_KEY,key,1 if pressed else 0) for key,pressed in events)
        datagram=packet(RP_INPUT,struct.pack('<IIB',self.session,first,len(events))+body)
        end=time.monotonic()+5
        while self.applied<self.sent and time.monotonic()<end:
            self.sock.sendto(datagram,self.host);self.pump(.1)
        return self.applied>=self.sent
@unittest.skipUnless(shutil.which('nasm') and (ROOT/'src/dosbox-x').exists(),'build dosbox-x and install nasm first')
class RemotePlayGuardTests(unittest.TestCase):
    def test_batch_file_goes_on_after_the_game(self):self.run_game(ctrl_break=False)
    def test_ctrl_break_of_a_viewer_does_not_stop_the_hosts_batch_file(self):
        # The BIOS latches Ctrl+Break until DOS or the shell looks at it. Left alone, the shell would ask
        # "Terminate batch job (Y/N)?" when the game ends: a question at the DOS prompt, which no viewer may answer.
        self.run_game(ctrl_break=True)
    def run_game(self,ctrl_break):
        kbd=keyboard_keys()
        with socket.socket(socket.AF_INET,socket.SOCK_DGRAM) as probe:
            probe.bind(('127.0.0.1',0));port=probe.getsockname()[1]
        with tempfile.TemporaryDirectory(prefix='remoteplay-guard-') as name:
            directory=Path(name);viewer=None;process=None
            subprocess.run(['nasm','-f','bin',str(ROOT/'tests/remoteplay_guard_probe.asm'),'-o',str(directory/'RPGAME.COM')],check=True)
            (directory/'RUN.BAT').write_bytes(b'@echo off\r\nRPGAME\r\necho done> DONE.TXT\r\n')
            (directory/'run.conf').write_text(CONFIG+f'\n[autoexec]\n@echo off\nmount c "{directory}"\nc:\ncall RUN.BAT\n')
            log=open(directory/'run.log','w')
            try:
                process=subprocess.Popen([str(ROOT/'src/dosbox-x'),'-conf',str(directory/'run.conf'),'-streamnet-server',str(port),'-noconsole'],env=dict(os.environ,SDL_VIDEODRIVER='dummy',SDL_AUDIODRIVER='dummy'),stdout=log,stderr=subprocess.STDOUT)
                viewer=Viewer(port);deadline=time.monotonic()+60
                while time.monotonic()<deadline and not (viewer.welcome and (directory/'READY.TXT').exists()):viewer.pump(.2)
                diagnostics=lambda:(directory/'run.log').read_text()[-2500:]
                self.assertTrue(viewer.welcome,diagnostics());self.assertTrue((directory/'READY.TXT').exists(),diagnostics())
                viewer.pump(1)
                if ctrl_break:
                    ctrl,pause=kbd['KBD_leftctrl'],kbd['KBD_pause']
                    self.assertTrue(viewer.keys([(ctrl,True),(pause,True),(pause,False),(ctrl,False)]),diagnostics())
                    viewer.pump(1)
                enter=kbd['KBD_enter']
                self.assertTrue(viewer.keys([(enter,True),(enter,False)]),diagnostics())
                deadline=time.monotonic()+15
                while time.monotonic()<deadline and not (directory/'DONE.TXT').exists():viewer.pump(.2)
                self.assertTrue((directory/'DONE.TXT').exists(),'the batch file did not go on after the game\n'+diagnostics())
                text=(directory/'run.log').read_text()
                self.assertIn('remote input allowed: RPGAME is running',text)
                self.assertIn('remote player "tester" joined',text)
            finally:
                if viewer is not None:viewer.close()
                if process is not None:
                    if process.poll() is None:process.terminate()
                    try:process.wait(timeout=10)
                    except subprocess.TimeoutExpired:process.kill();process.wait()
                log.close()
if __name__=='__main__':unittest.main()
