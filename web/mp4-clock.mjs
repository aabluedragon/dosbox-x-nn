/* Read the encoded video clock, excluding AAC priming from HLS durations. GPL-2.0-or-later. */
function boxes(bytes,start=0,end=bytes.byteLength){
  const view=new DataView(bytes.buffer,bytes.byteOffset,bytes.byteLength),out=[];
  for(let pos=start;pos+8<=end;){
    let size=view.getUint32(pos),header=8;
    if(size===1){if(pos+16>end)throw Error('Truncated MP4 box');size=Number(view.getBigUint64(pos+8));header=16;}
    if(size===0)size=end-pos;
    if(size<header||pos+size>end)throw Error('Invalid MP4 box');
    out.push({type:String.fromCharCode(...bytes.subarray(pos+4,pos+8)),start:pos,size,body:pos+header,end:pos+size});pos+=size;
  }
  return out;
}
const children=(bytes,box)=>boxes(bytes,box.body,box.end);
const find=(bytes,parent,type)=>children(bytes,parent).find(b=>b.type===type);
export function videoClock(bytes){
  const view=new DataView(bytes.buffer,bytes.byteOffset,bytes.byteLength),moov=boxes(bytes).find(b=>b.type==='moov');
  if(!moov)throw Error('Missing MP4 movie header');
  const contents=children(bytes,moov),tracks=contents.filter(b=>b.type==='trak'),handlers=[];
  for(const trak of tracks){
    const mdia=find(bytes,trak,'mdia'),hdlr=mdia&&find(bytes,mdia,'hdlr');
    const handler=hdlr?String.fromCharCode(...bytes.subarray(hdlr.body+8,hdlr.body+12)):'';
    if(handler)handlers.push(handler);
    if(handler!=='vide')continue;
    const tkhd=find(bytes,trak,'tkhd'),mdhd=find(bytes,mdia,'mdhd');
    const track=view.getUint32(tkhd.body+(bytes[tkhd.body]===1?20:12));
    const timescale=view.getUint32(mdhd.body+(bytes[mdhd.body]===1?20:12));
    if(!timescale)throw Error('Invalid video timescale');return {track,timescale};
  }
  throw Error(`Missing MP4 video track (moov: ${moov.size} bytes; boxes: ${contents.map(b=>b.type).join(',')||'none'}; handlers: ${handlers.join(',')||'none'})`);
}
export function fragmentVideoTime(bytes,clock){
  const view=new DataView(bytes.buffer,bytes.byteOffset,bytes.byteLength),moof=boxes(bytes).find(b=>b.type==='moof');
  if(!moof)throw Error('Missing MP4 fragment');
  for(const traf of children(bytes,moof).filter(b=>b.type==='traf')){
    const tfhd=find(bytes,traf,'tfhd');if(!tfhd||view.getUint32(tfhd.body+4)!==clock.track)continue;
    const tfdt=find(bytes,traf,'tfdt');if(!tfdt)throw Error('Missing video decode timestamp');
    const value=bytes[tfdt.body]===1?Number(view.getBigUint64(tfdt.body+4)):view.getUint32(tfdt.body+4);
    if(!Number.isSafeInteger(value))throw Error('Video timestamp exceeds precision limit');return value/clock.timescale;
  }
  return null; // An encoder may flush a final audio-only fragment.
}
