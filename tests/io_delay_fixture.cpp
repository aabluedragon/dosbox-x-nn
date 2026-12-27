#include "src/hardware/iohandler.cpp"
#include <cassert>
#include <cstdio>
cpu_cycles_count_t CPU_CycleMax=1000000, CPU_Cycles=10000, CPU_IODelayRemoved=0;
unsigned int last_callback=0;
bool streamnet_capture_active=false,streamnet_rollback_active=false;
SaveState& SaveState::instance(){static SaveState state;return state;}
void SaveState::registerComponent(const std::string&,Component&){}
int main(){
 io_delay_ns[0]=838;
 for(int shared=0;shared<3;shared++){
  streamnet_capture_active=shared==1;streamnet_rollback_active=shared==2;
  for(Bitu port:{Bitu(0x220),Bitu(0x3da)}){
   CPU_Cycles=10000;CPU_IODelayRemoved=0;IO_USEC_read_delay(0,port);
   int read=838,write=628;
#ifdef __EMSCRIPTEN__
   if(!shared&&port==0x3da){read=300;write=0;}  /* FAST_VIDEO_STATUS_READ_NS */
#endif
   assert(CPU_Cycles==10000-read&&CPU_IODelayRemoved==read);
   CPU_Cycles=10000;CPU_IODelayRemoved=0;IO_USEC_write_delay(0,port);
   assert(CPU_Cycles==10000-write&&CPU_IODelayRemoved==write);
  }
 }
 last_callback=1;CPU_Cycles=10000;IO_USEC_read_delay(0,0x220);IO_USEC_write_delay(0,0x220);assert(CPU_Cycles==10000);
 puts("shared I/O timing and large cycle products match");
}
