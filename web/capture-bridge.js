/* VM-side bounded transfer to the independent HLS encoder. GPL-2.0-or-later. */
self.createHlsBridge = function(Module) {
  const bridge={error:'',active:false,finishing:false,worker:null,directory:null,videoFrames:0,audioFrames:0,elapsed:0,pendingBytes:0,pending:0};
  const notify=(state,message)=>postMessage({type:'capture-state',state,message});
  const fail=message=>{bridge.error=message;bridge.active=false;bridge.finishing=false;bridge.worker?.terminate();bridge.worker=null;notify('error',message);};
  bridge.send=m=>{
    if(!bridge.worker||bridge.error)return false;
    if(bridge.pending>=96||bridge.pendingBytes+m.bytes>32*1024*1024){fail('HLS encoder cannot keep up (bounded queue is full).');return false;}
    bridge.pending++;bridge.pendingBytes+=m.bytes;bridge.worker.postMessage(m,[m.data]);return true;
  };
  bridge.start=options=>{
    if(bridge.active||bridge.finishing)return false;
    bridge.error='';bridge.active=true;bridge.videoFrames=bridge.audioFrames=bridge.elapsed=bridge.pendingBytes=bridge.pending=0;bridge.width=bridge.height=0;
    try{
      bridge.worker=new Worker('hls-worker.mjs',{type:'module'});
      bridge.worker.onmessage=({data:m})=>{
        if(m.type==='ack'){bridge.pending--;bridge.pendingBytes-=m.bytes;}
        else if(m.type==='error')fail(m.message);
        else if(m.type==='ready'&&bridge.active)notify('starting','HLS encoder ready; waiting for media…');
        else if(m.type==='publishing'&&bridge.active)notify('recording','HLS streaming.');
        else if(m.type==='stopped'){bridge.finishing=false;bridge.worker.terminate();bridge.worker=null;notify('stopped','HLS stopped and finalized.');}
      };
      bridge.worker.onerror=()=>fail('HLS encoder worker failed.');
      bridge.worker.postMessage({type:'start',options:{...options,recording:bridge.recording||undefined,codec:bridge.codec||'av1'},directory:bridge.directory});notify('starting','Starting HLS encoder…');return true;
    }catch{fail('Could not start the browser HLS encoder.');return false;}
  };
  bridge.stop=()=>{if(!bridge.active)return;bridge.active=false;bridge.finishing=true;bridge.worker?.postMessage({type:'stop'});notify('stopping','Finalizing HLS…');};
  bridge.audio=(pcm,rate)=>{
    if(!bridge.active||!bridge.width)return;
    const data=pcm.slice().buffer,timestamp=bridge.audioFrames/rate;bridge.audioFrames+=pcm.length/2;
    bridge.send({type:'audio',data,bytes:data.byteLength,rate,timestamp});
  };
  bridge.image=(w,h,bpp,pitch,flags,fps,pointer,palette,blue,hidden)=>{
    if(!bridge.active)return false;
    if(!(fps>0)||w>4096||h>4096||!w||!h||![8,15,16,32].includes(bpp)){fail('Unsupported HLS source frame.');return false;}
    if(!bridge.width){bridge.width=(w*((flags&1)?2:1)+1)&~1;bridge.height=(h*((flags&2)?2:1)+1)&~1;}
    bridge.elapsed+=1/fps;
    const needed=Math.floor(bridge.elapsed*30+.00001);
    if(needed<=bridge.videoFrames)return true;
    if(needed-bridge.videoFrames>30){fail('HLS source frame timing changed too far.');return false;}
    const heap=Module.HEAPU8||HEAPU8,rgba=new Uint8ClampedArray(w*h*4);
    if(!hidden)for(let y=0;y<h;y++)for(let x=0;x<w;x++){
      const dest=(y*w+x)*4,src=pointer+y*pitch+x*((bpp+7)>>3);
      let r,g,b;
      if(bpp===8){const p=palette+4*heap[src];r=heap[p];g=heap[p+1];b=heap[p+2];}
      else if(bpp===32){r=heap[src+(blue?0:2)];g=heap[src+1];b=heap[src+(blue?2:0)];}
      else{const p=heap[src]|heap[src+1]<<8;b=(p&31)*255/31;g=((p>>5)&(bpp===16?63:31))*255/(bpp===16?63:31);r=((p>>(bpp===16?11:10))&31)*255/31;if(blue)[r,b]=[b,r];}
      rgba[dest]=r;rgba[dest+1]=g;rgba[dest+2]=b;rgba[dest+3]=255;
    }
    while(bridge.videoFrames<needed){
      const data=rgba.slice().buffer,timestamp=bridge.videoFrames++/30;
      if(!bridge.send({type:'video',width:bridge.width,height:bridge.height,sourceWidth:w,sourceHeight:h,hidden,timestamp,data,bytes:data.byteLength}))return false;
    }
    return true;
  };
  return bridge;
};
