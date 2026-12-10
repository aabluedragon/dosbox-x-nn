#!/usr/bin/env python3
"""Full Ethernet frames through the real NE2000 and native IPXNET socket."""
import os, socket, struct, subprocess, tempfile, time, unittest
from pathlib import Path
ROOT=Path(__file__).resolve().parents[1]
class EthernetTests(unittest.TestCase):
    def test_guest_full_frame(self):
        with tempfile.TemporaryDirectory(prefix='nn-ethernet-') as name:
            folder=Path(name)
            subprocess.run(['nasm','-f','bin',str(ROOT/'tests/ethernet_guest_probe.asm'),'-o',str(folder/'ETHER.COM')],check=True)
            probe=socket.socket(socket.AF_INET,socket.SOCK_DGRAM);probe.bind(('127.0.0.1',0));port=probe.getsockname()[1];probe.close()
            (folder/'test.conf').write_text(f'''[sdl]
output=surface
[dosbox]
memsize=16
[cpu]
core=normal
cycles=fixed 30000
[ne2000]
ne2000=true
backend=nothing
macaddr=02:00:00:00:00:0a
[ipx]
ipx=true
ethernet=true
[autoexec]
mount c "{folder}"
c:
ipxnet startserver {port}
ETHER.COM
exit
''')
            env=dict(os.environ,SDL_VIDEODRIVER='dummy',SDL_AUDIODRIVER='dummy')
            with open(folder/'guest.log','w') as log, socket.socket(socket.AF_INET,socket.SOCK_DGRAM) as peer:
                game=subprocess.Popen([str(ROOT/'src/dosbox-x'),'-conf',str(folder/'test.conf'),'-noconsole'],env=env,stdout=log,stderr=subprocess.STDOUT)
                try:
                    peer.bind(('127.0.0.1',0));peer.settimeout(.2)
                    registration=bytearray(36);registration[:4]=b'\xff\xff\x00\x24';registration[4]=ord('M');registration[16:18]=registration[28:30]=b'\x00\x02';registration[30:]=bytes([2,0,0,0,0,1])
                    deadline=time.monotonic()+15
                    while time.monotonic()<deadline:
                        peer.sendto(registration,('127.0.0.1',port))
                        try:
                            data=peer.recv(2048)
                            if len(data)==30 and data[4]==ord('M'):break
                        except TimeoutError:pass
                    else:self.fail('Registration timed out')
                    peer.settimeout(12)
                    try:packet=bytearray(peer.recv(2048))
                    except TimeoutError:self.fail(f'No transmitted frame, guest exit={game.poll()}: '+(folder/'guest.log').read_text()[-7000:])
                    self.assertEqual(len(packet),1548)
                    self.assertEqual(packet[30:34],b'NNE1')
                    self.assertEqual(packet[48:],bytes([42])*1500)
                    packet[10:16],packet[22:28]=packet[22:28],packet[10:16]
                    packet[34:40],packet[40:46]=packet[40:46],packet[34:40]
                    peer.sendto(packet,('127.0.0.1',port))
                    game.wait(timeout=15)
                    self.assertTrue((folder/'ETHER.RX').exists(),(folder/'guest.log').read_text()[-5000:])
                    self.assertEqual((folder/'ETHER.RX').read_bytes(),packet[34:])
                finally:
                    if game.poll() is None:game.terminate();game.wait(timeout=5)
if __name__=='__main__':unittest.main()
