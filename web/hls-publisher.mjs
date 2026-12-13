/* HLS publication shared by the browser encoder and protocol tests. GPL-2.0-or-later. */
const text = new TextEncoder();
export const joinBytes = (...arrays) => {
  const out = new Uint8Array(arrays.reduce((n,a)=>n+a.length,0));
  let pos=0; for(const a of arrays){out.set(a,pos);pos+=a.length;} return out;
};
export function uploadHeaders(lines=[],auth='') {
  const headers=new Headers();
  const forbidden=/^(accept-charset|accept-encoding|access-control-request-.*|connection|content-length|cookie2?|date|dnt|expect|host|keep-alive|origin|referer|set-cookie|te|trailer|transfer-encoding|upgrade|via|proxy-.*|sec-.*)$/i;
  for(const line of lines){
    const colon=line.indexOf(':'); const key=line.slice(0,colon);
    if(colon<1||!/^[!#$%&'*+.^_`|~0-9A-Za-z-]+$/.test(key)||/[\r\n\0]/.test(line))throw Error('Invalid HTTP header.');
    if(forbidden.test(key))throw Error('This HTTP header cannot be set by browsers.');
    headers.append(key,line.slice(colon+1).trim());
  }
  if(auth&&!headers.has('Authorization')){
    if(!auth.includes(':')||/[\r\n\0]/.test(auth))throw Error('Basic authentication requires username:password.');
    headers.set('Authorization','Basic '+btoa(String.fromCharCode(...text.encode(auth))));
  }
  return headers;
}
export function outputLocation(output='hls/index.m3u8') {
  if(/[\r\n\0]/.test(output))throw Error('Invalid HLS output.');
  const remote=/^https?:\/\//i.test(output);
  if(output.includes('://')&&!remote)throw Error('HLS uploads require HTTP or HTTPS.');
  const url=remote?new URL(output):null;
  if(url&&(url.username||url.password||url.hash))throw Error('Use the authentication fields instead of URL credentials.');
  let path=url?url.pathname:output.replace(/^\/+/, '');
  if(!/\.m3u8$/i.test(path))path=path.replace(/\/?$/,'/')+'index.m3u8';
  const pieces=path.split('/').filter(Boolean),playlist=pieces.pop();
  if(pieces.some(p=>p==='.'||p==='..')||!/^[-\w.]+\.m3u8$/i.test(playlist))throw Error('Invalid HLS playlist path.');
  if(url){url.pathname=path.slice(0,path.lastIndexOf('/')+1);}
  return {remote,url,playlist,directories:pieces};
}
export class HlsPublisher {
  constructor(options,{directory,fetcher=(...args)=>globalThis.fetch(...args),onError=()=>{},onPublish=()=>{}}={}) {
    this.location=outputLocation(options.output);this.options=options;this.headers=uploadHeaders(options.headers,options.auth);
    if(!this.location.remote&&(options.headers?.length||options.auth))throw Error('Authentication and headers require an HTTP or HTTPS output.');
    this.directory=directory;this.fetcher=fetcher;this.onError=onError;this.onPublish=onPublish;this.pendingBytes=0;this.pendingObjects=0;
    this.mediaBarrier=Promise.resolve();this.manifestChain=Promise.resolve();this.manifestRevision=0;
    this.running=0;this.waiters=[];this.error=null;
  }
  async prepare(){
    if(!this.location.remote){
      let root=this.directory||await navigator.storage.getDirectory();
      if(!this.directory)for(const name of this.location.directories)root=await root.getDirectoryHandle(name,{create:true});
      this.directory=root;
    }
  }
  async limited(job){
    if(this.running>=3)await new Promise(resolve=>this.waiters.push(resolve));
    else this.running++;
    try{if(!this.error)await job();}
    finally{const next=this.waiters.shift();if(next)next();else this.running--;}
  }
  async write(name,bytes,mime){
    if(this.location.remote){
      const url=new URL(this.location.url);url.pathname+=name;
      const headers=new Headers(this.headers);if(!headers.has('Content-Type'))headers.set('Content-Type',mime);
      const response=await this.fetcher(url,{method:'PUT',body:bytes,headers,redirect:'error',credentials:'omit',signal:AbortSignal.timeout(15000)});
      if(!response.ok)throw Error('upload');
    }else{
      const file=await this.directory.getFileHandle(name,{create:true}),writer=await file.createWritable();
      try{await writer.write(bytes);await writer.close();}catch(e){await writer.abort().catch(()=>{});throw e;}
    }
    this.onPublish(name);
  }
  put(name,bytes,mime='video/mp4') {
    if(this.error)throw this.error;
    if(this.options.maxBytes&&bytes.byteLength>this.options.maxBytes)throw Error('HLS object exceeds the size limit.');
    if(this.pendingBytes+bytes.byteLength>32*1024*1024||this.pendingObjects>=128)throw Error('HLS upload cannot keep up (bounded queue is full).');
    this.pendingBytes+=bytes.byteLength;this.pendingObjects++;
    const revision=name===this.location.playlist?++this.manifestRevision:0;
    const barrier=this.mediaBarrier;
    const job=async()=>{
      try{
        if(this.error)return;
        if(revision)await barrier;
        // Replacing an unneeded playlist saves an HTTP round trip. Media is
        // never skipped, and each playlist waits for all its preceding media.
        if(revision&&revision!==this.manifestRevision)return;
        await this.limited(async()=>{
          if(revision&&revision!==this.manifestRevision)return;
          await this.write(name,bytes,mime);
        });
      }catch{this.error=Error('HLS output failed. Check destination, CORS, authentication and available storage.');this.onError(this.error);}
      finally{this.pendingBytes-=bytes.byteLength;this.pendingObjects--;}
    };
    if(revision){this.manifestChain=this.manifestChain.then(job);return this.manifestChain;}
    const promise=job();this.mediaBarrier=Promise.all([this.mediaBarrier,promise]).then(()=>{});return promise;
  }
  remove(name){
    if(!this.location.remote)this.manifestChain=this.manifestChain.then(()=>this.directory.removeEntry(name).catch(()=>{}));
  }
  async drain(){await Promise.all([this.mediaBarrier,this.manifestChain]);if(this.error)throw this.error;}
}

export class HlsSegments {
  // recording: also write a playlist of every segment under this name (EVENT every 10 s of video, VOD at the end),
  // so the stream can be watched again from its start; no segment is removed then.
  constructor(publisher,type='standard',sampleRate=44100,recording=null){
    if(!['standard','short','ll'].includes(type))throw Error('Unknown HLS type.');
    this.publisher=publisher;this.type=type;this.duration=type==='standard'?6:type==='short'?1:2;
    this.partTarget=.2+1024/sampleRate+.002;this.prefix='capture-'+crypto.randomUUID();this.initName=this.prefix+'-init.mp4';
    this.retired=[];this.segments=[];this.parts=[];this.current=[];this.currentDuration=0;this.sequence=0;this.partSequence=0;this.last=null;this.lastTime=0;
    this.recording=recording;this.recorded=[];this.recordedTime=0;this.recordedUntil=0;
  }
  init(bytes){this.publisher.put(this.initName,bytes);}
  fragment(bytes,timestamp){
    if(this.last)this.append(this.last,timestamp-this.lastTime);
    this.last=bytes;this.lastTime=timestamp;
  }
  tail(bytes){if(this.last)this.last=joinBytes(this.last,bytes);}
  append(bytes,duration){
    if(!(duration>0)||duration>this.duration+.1)throw Error('HLS fragment timing is invalid.');
    if(this.type==='ll'&&duration>this.partTarget+.00001)throw Error('LL-HLS encoder exceeded the partial segment duration.');
    this.current.push(bytes);this.currentDuration+=duration;
    if(this.type==='ll'){
      const name=this.prefix+'-part-'+(this.partSequence++)+'.m4s';this.publisher.put(name,bytes);
      this.parts.push({name,duration});
    }
    const completed=this.currentDuration>=this.duration-.00001;
    if(completed)this.finishSegment();
    if(completed&&this.recording&&this.recordedTime-this.recordedUntil>=10)this.record(false);
    // Keep an in-progress parent at the live edge. Without it, part-based
    // players can reload the preceding parent's last part at each boundary.
    if(this.type==='ll'&&(completed||!this.segments.length))return;
    this.manifest(false);
  }
  finishSegment(){
    if(!this.current.length)return;
    const name=this.prefix+'-segment-'+(this.sequence++)+'.m4s';
    this.publisher.put(name,joinBytes(...this.current));
    this.segments.push({name,duration:this.currentDuration,parts:this.parts,sequence:this.sequence-1});
    if(this.recording){this.recorded.push({name,duration:this.currentDuration});this.recordedTime+=this.currentDuration;}
    this.current=[];this.parts=[];this.currentDuration=0;
    if(this.segments.length>6)this.retired.push(this.segments.shift());
    if(this.retired.length>6&&!this.recording){const old=this.retired.shift();this.publisher.remove(old.name);for(const p of old.parts)this.publisher.remove(p.name);}
  }
  record(ended){
    if(!this.recorded.length)return;
    this.recordedUntil=this.recordedTime;
    let out='#EXTM3U\n#EXT-X-VERSION:7\n#EXT-X-TARGETDURATION:'+Math.max(this.duration,Math.round(this.recorded.reduce((n,s)=>Math.max(n,s.duration),0)))+'\n#EXT-X-MEDIA-SEQUENCE:0\n#EXT-X-PLAYLIST-TYPE:'+(ended?'VOD':'EVENT')+'\n#EXT-X-INDEPENDENT-SEGMENTS\n#EXT-X-MAP:URI="'+this.initName+'"\n';
    for(const s of this.recorded)out+='#EXTINF:'+s.duration.toFixed(6)+',\n'+s.name+'\n';
    if(ended)out+='#EXT-X-ENDLIST\n';
    this.publisher.put(this.recording,text.encode(out),'application/vnd.apple.mpegurl');
  }
  manifest(ended){
    let out='#EXTM3U\n#EXT-X-VERSION:'+(this.type==='ll'?9:7)+'\n#EXT-X-TARGETDURATION:'+this.duration+'\n#EXT-X-MEDIA-SEQUENCE:'+(this.segments[0]?.sequence??this.sequence)+'\n#EXT-X-INDEPENDENT-SEGMENTS\n#EXT-X-MAP:URI="'+this.initName+'"\n';
    if(this.type==='ll'&&!ended)out+='#EXT-X-PART-INF:PART-TARGET='+this.partTarget.toFixed(6)+'\n#EXT-X-SERVER-CONTROL:PART-HOLD-BACK='+Math.max(1,this.partTarget*3).toFixed(6)+'\n';
    const parts=ps=>ps.map(p=>'#EXT-X-PART:DURATION='+p.duration.toFixed(6)+',URI="'+p.name+'",INDEPENDENT=YES\n').join('');
    for(const [i,s]of this.segments.entries()){
      if(this.type==='ll'&&!ended&&i>=this.segments.length-2)out+=parts(s.parts);
      out+='#EXTINF:'+s.duration.toFixed(6)+',\n'+s.name+'\n';
    }
    if(this.type==='ll'&&!ended)out+=parts(this.parts);
    if(ended)out+='#EXT-X-ENDLIST\n';
    this.publisher.put(this.publisher.location.playlist,text.encode(out),'application/vnd.apple.mpegurl');
  }
  async finish(endTime){
    if(!this.last&&!this.segments.length&&!this.current.length){await this.publisher.drain();return;}
    if(this.last){this.append(this.last,Math.max(.001,endTime-this.lastTime));this.last=null;}
    this.finishSegment();this.manifest(true);if(this.recording)this.record(true);await this.publisher.drain();
  }
}
