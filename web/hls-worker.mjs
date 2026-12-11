/* Browser H.264/AAC encoding runs separately from the DOS VM. GPL-2.0-or-later. */
import {Output,NullTarget,Mp4OutputFormat,CmafOutputFormat,VideoSampleSource,VideoSample,AudioSampleSource,AudioSample,canEncodeVideo,canEncodeAudio} from './vendor/mediabunny.mjs';
import {HlsPublisher,HlsSegments,joinBytes} from './hls-publisher.mjs';
import {videoClock,fragmentVideoTime} from './mp4-clock.mjs';
let output,video,audio,publisher,segments,canvas,ctx,source,sourceCtx,endTime=0,stopped=false,frameCount=0,gop=30,ready=Promise.resolve(),videoChain=Promise.resolve(),audioChain=Promise.resolve();
function fail(error){if(stopped)return;stopped=true;void output?.cancel().catch(()=>{});postMessage({type:'error',message:'HLS encoding/output failed. Check codec support, destination, CORS and authentication.'});}
async function start(options,directory){
  if(!await canEncodeVideo('avc',{width:640,height:400}))throw Error('H.264 encoding is unavailable in this browser.');
  if(!await canEncodeAudio('aac',{sampleRate:44100,numberOfChannels:2})){
    const {registerAacEncoder}=await import('./vendor/aac-encoder.mjs');registerAacEncoder();
  }
  let published=false;
  publisher=new HlsPublisher(options,{directory,onError:fail,onPublish:name=>{if(!published&&name===publisher.location.playlist){published=true;postMessage({type:'publishing'});}}});await publisher.prepare();
  segments=new HlsSegments(publisher,options.type);gop=options.type==='ll'?6:options.type==='short'?30:180;
  let ftyp,moof,clock;
  const Format=options.type==='ll'?CmafOutputFormat:Mp4OutputFormat;
  output=new Output({target:new NullTarget(),...(options.type==='ll'?{initTarget:new NullTarget()}:{}),format:new Format({...(options.type==='ll'?{}:{fastStart:'fragmented'}),minimumFragmentDuration:options.type==='ll'?.199999:segments.duration-.000001,
    onFtyp:data=>ftyp=data,
    onMoov:data=>{clock=videoClock(data);segments.init(joinBytes(ftyp,data));},
    onMoof:data=>{moof=data;},
    onMdat:data=>{const time=fragmentVideoTime(moof,clock),bytes=joinBytes(moof,data);if(time===null)segments.tail(bytes);else segments.fragment(bytes,time);},
  })});
  video=new VideoSampleSource({codec:'avc',bitrate:options.quality?500000+options.quality*45000:2500000,latencyMode:'realtime',keyFrameInterval:options.type==='ll'?.199999:segments.duration-.000001,hardwareAcceleration:'no-preference',sizeChangeBehavior:'deny',fullCodecString:'avc1.42001f'});
  audio=new AudioSampleSource({codec:'aac',bitrate:128000});
  output.addVideoTrack(video,{frameRate:30});output.addAudioTrack(audio);
  await output.start();postMessage({type:'ready'});
}
onmessage=event=>{
  const m=event.data;
  if(stopped)return;
  if(m.type==='start'){ready=start(m.options,m.directory).catch(fail);return;}
  // Video and audio must drain independently: muxer backpressure can wait
  // for the other track, which must remain able to supply its next sample.
  if(m.type==='video'){videoChain=videoChain.then(async()=>{await ready;if(stopped)return;
      if(!canvas){canvas=new OffscreenCanvas(m.width,m.height);ctx=canvas.getContext('2d',{alpha:false});}
      if(m.hidden){ctx.fillStyle='#000';ctx.fillRect(0,0,canvas.width,canvas.height);}
      else{
        if(!source||source.width!==m.sourceWidth||source.height!==m.sourceHeight){source=new OffscreenCanvas(m.sourceWidth,m.sourceHeight);sourceCtx=source.getContext('2d');}
        sourceCtx.putImageData(new ImageData(new Uint8ClampedArray(m.data),m.sourceWidth,m.sourceHeight),0,0);
        ctx.imageSmoothingEnabled=false;ctx.drawImage(source,0,0,canvas.width,canvas.height);
      }
      const sample=new VideoSample(canvas,{timestamp:m.timestamp,duration:1/30});
      try{await video.add(sample,{keyFrame:frameCount++%gop===0});}finally{sample.close();}
      endTime=Math.max(endTime,m.timestamp+1/30);
      postMessage({type:'ack',bytes:m.bytes});
    }).catch(fail);return;}
    if(m.type==='audio'){audioChain=audioChain.then(async()=>{await ready;if(stopped)return;
      const sample=new AudioSample({data:new Int16Array(m.data),format:'s16',sampleRate:m.rate,numberOfChannels:2,timestamp:m.timestamp});
      try{await audio.add(sample);}finally{sample.close();}
      postMessage({type:'ack',bytes:m.bytes});
    }).catch(fail);return;}
    if(m.type==='stop'){void (async()=>{await ready;await Promise.all([videoChain,audioChain]);if(stopped)return;
      video.close();audio.close();await output.finalize();await segments.finish(endTime);
      stopped=true;postMessage({type:'stopped'});
    })().catch(fail);}
};
