#!/usr/bin/env python3
"""Exercise the production cycle authority function without starting SDL.

The small fixture supplies the input queue and mode globals; the function body
is read from streamnet.cpp so it tests the real startup and session policy.
"""
from pathlib import Path
import os
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class CycleAuthorityTests(unittest.TestCase):
    def test_auto_guesses_cannot_override_rollback_speed(self):
        source = (ROOT / 'src/hardware/streamnet.cpp').read_text()
        start = source.index('bool STREAMNET_ProposeCycleMax(')
        end = source.index('\n}\n', start) + 2
        fixture = r'''
#include <cassert>
#include <cstdint>
constexpr unsigned INCYCLES_AUTO=0, INCYCLES_FREEZE=1, INCYCLES_OFF=2;
constexpr unsigned INEV_CYCLEMAX=7;
bool streamnet_capture_active=false, streamnet_rollback=false, streamnet_is_server=true;
unsigned streamnet_cyclesync=INCYCLES_AUTO;
uint32_t streamnet_cyclemax=40000;
struct StreamNetEvent {unsigned type=0;uint32_t cyclemax=0;unsigned pressed=0;};
unsigned queued=0;StreamNetEvent last;
void STREAMNET_QueueLocal(const StreamNetEvent &e){++queued;last=e;}
'''+source[start:end]+r'''
int main(){
 assert(!STREAMNET_ProposeCycleMax(200,false)&&queued==0); // standalone
 streamnet_capture_active=true;streamnet_rollback=true;
 for(bool hosting:{false,true}){
  streamnet_is_server=hosting;
  for(uint32_t guess:{200u,2000u,90000u})
   assert(STREAMNET_ProposeCycleMax(guess,true)&&queued==0);
 }
 streamnet_rollback=false;streamnet_is_server=false;
 assert(STREAMNET_ProposeCycleMax(200,true)&&queued==0); // lockstep guest
 streamnet_is_server=true;
 assert(STREAMNET_ProposeCycleMax(50000,true)&&queued==1);
 assert(last.cyclemax==50000&&last.pressed==1&&last.type==INEV_CYCLEMAX);
 assert(STREAMNET_ProposeCycleMax(50000,false)&&queued==1); // deduplicated
 streamnet_cyclesync=INCYCLES_FREEZE;
 assert(STREAMNET_ProposeCycleMax(60000,false)&&queued==1);
 streamnet_cyclesync=INCYCLES_OFF;
 assert(!STREAMNET_ProposeCycleMax(60000,false)&&queued==1);
}
'''
        fixture = '#include <initializer_list>\n' + fixture
        with tempfile.TemporaryDirectory(prefix='nn-cycle-authority-') as name:
            path = Path(name)
            (path / 'test.cpp').write_text(fixture)
            subprocess.run([os.environ.get('CXX', 'c++'), '-std=c++14', '-O2',
                            str(path / 'test.cpp'), '-o', str(path / 'test')], check=True)
            subprocess.run([str(path / 'test')], check=True)


if __name__ == '__main__':
    unittest.main()
