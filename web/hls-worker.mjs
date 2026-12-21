/* Browser AV1, H.265 or H.264/AAC encoding runs separately from the DOS VM. GPL-2.0-or-later. */
import {Quality,Output,NullTarget,Mp4OutputFormat,CmafOutputFormat,VideoSampleSource,VideoSample,AudioSampleSource,AudioSample,canEncodeVideo,canEncodeAudio} from './vendor/mediabunny.mjs';
import {HlsPublisher,HlsSegments,joinBytes} from './hls-publisher.mjs';
import {videoClock,fragmentVideoTime} from './mp4-clock.mjs';
let output,video,audio,publisher,segments,canvas,ctx,source,sourceCtx,endTime=0,stopped=false,frameCount=0,audioSamples=0,gop=30,fps=30,ready=Promise.resolve(),firstVideo=Promise.resolve(),firstVideoResolve=()=>{},videoChain=Promise.resolve(),audioChain=Promise.resolve();
function fail(error){if(stopped)return;stopped=true;void output?.cancel().catch(()=>{});postMessage({type:'error',message:`HLS encoding/output failed: ${error?.message||String(error)}`});}
async function start(options,directory){
  const mobile=/Android|iPhone|iPad|iPod|Mobile/i.test(self.navigator?.userAgent||'');fps=options.fps||30;
  firstVideo=new Promise(resolve=>{firstVideoResolve=resolve;});
  // Mobile encoders most reliably provide hardware H.264; desktop keeps the requested high-efficiency codec.
  const wanted=options.codec==='hevc'?'hevc':'av1',other=wanted==='av1'?'hevc':'av1';
  const candidates=mobile?['avc',wanted,other]:[wanted,other,'avc'];
  let codec=null;
  for(const candidate of candidates)if(await canEncodeVideo(candidate,{width:640,height:400,frameRate:fps})){codec=candidate;break;}
  if(!codec)throw Error('AV1, H.265 and H.264 encoding are unavailable in this browser.');
  if(!await canEncodeAudio('aac',{sampleRate:44100,numberOfChannels:2})){
    const {registerAacEncoder}=await import('./vendor/aac-encoder.mjs');registerAacEncoder();
  }
  let published=false;
  publisher=new HlsPublisher(options,{directory,onError:fail,onPublish:name=>{if(!published&&name===publisher.location.playlist){published=true;postMessage({type:'publishing'});}}});await publisher.prepare();
  segments=new HlsSegments(publisher,options.type,44100,options.recording);gop=Math.round(fps*(options.type==='ll'?.2:options.type==='short'?1:6));
  let ftyp,moof,clock;
  const Format=options.type==='ll'?CmafOutputFormat:Mp4OutputFormat;
  output=new Output({target:new NullTarget(),...(options.type==='ll'?{initTarget:new NullTarget()}:{}),format:new Format({...(options.type==='ll'?{}:{fastStart:'fragmented'}),minimumFragmentDuration:options.type==='ll'?.199999:segments.duration-.000001,
    onFtyp:data=>ftyp=data,
    onMoov:data=>{try{clock=videoClock(data);}catch(error){throw new Error(`${error.message}; encoded frames=${frameCount}; audio samples=${audioSamples}`);}segments.init(joinBytes(ftyp,data));},
    onMoof:data=>{moof=data;},
    onMdat:data=>{const time=fragmentVideoTime(moof,clock),bytes=joinBytes(moof,data);if(time===null)segments.tail(bytes);else segments.fragment(bytes,time);},
  })});
  // A quality level, not a bitrate: the encoder then spends bits only where the picture changes, so menus and
  // slow games cost a fraction of what a fixed bitrate did (which was the same for a still screen as for action).
  // options.quality 1..100 as the native encoder takes it (27 low, 40 medium, 57 high, 70 very high).
  const level=Math.min(1.1,Math.max(0,((options.quality||40)-14)/52));
  video=new VideoSampleSource({codec,quality:new Quality(level),latencyMode:'realtime',keyFrameInterval:options.type==='ll'?.199999:segments.duration-.000001,hardwareAcceleration:mobile?'prefer-hardware':'no-preference',sizeChangeBehavior:'deny'});
  audio=new AudioSampleSource({codec:'aac',bitrate:96000});
  output.addVideoTrack(video,{frameRate:fps});output.addAudioTrack(audio);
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
      const sample=new VideoSample(canvas,{timestamp:m.timestamp,duration:1/(m.fps||fps)}),first=frameCount++===0;
      try{
        const adding=video.add(sample,{keyFrame:first||(frameCount-1)%gop===0});
        if(first){firstVideoResolve();await new Promise(resolve=>setTimeout(resolve,100));}
        await adding;
      }finally{sample.close();}
      endTime=Math.max(endTime,m.timestamp+1/(m.fps||fps));
      postMessage({type:'ack',bytes:m.bytes});
    }).catch(fail);return;}
    if(m.type==='audio'){audioChain=audioChain.then(async()=>{await ready;await firstVideo;if(stopped)return;audioSamples++;
      const sample=new AudioSample({data:new Int16Array(m.data),format:'s16',sampleRate:m.rate,numberOfChannels:2,timestamp:m.timestamp});
      try{await audio.add(sample);}finally{sample.close();}
      postMessage({type:'ack',bytes:m.bytes});
    }).catch(fail);return;}
    if(m.type==='stop'){void (async()=>{await ready;await Promise.all([videoChain,audioChain]);if(stopped)return;
      video.close();audio.close();await output.finalize();await segments.finish(endTime);
      stopped=true;postMessage({type:'stopped'});
    })().catch(fail);}
};
