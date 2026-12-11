import {test} from 'node:test';
import assert from 'node:assert/strict';
import {HlsPublisher,HlsSegments,uploadHeaders,outputLocation} from '../web/hls-publisher.mjs';

const encoder=new TextEncoder(),decoder=new TextDecoder();
const mock=()=>{
 const writes=[];
 const publisher=new HlsPublisher({output:'https://example.test/live/index.m3u8',headers:['Authorization: Bearer test']},{fetcher:async(url,options)=>{writes.push({name:new URL(url).pathname.split('/').pop(),bytes:options.body,headers:options.headers});return {ok:true};}});
 return {publisher,writes};
};
test('headers preserve bearer/basic credentials and reject browser-forbidden or injected fields',()=>{
 assert.equal(uploadHeaders(['Authorization: Bearer token','X-Test: value']).get('Authorization'),'Bearer token');
 assert.equal(uploadHeaders([],'user:pass').get('Authorization'),'Basic dXNlcjpwYXNz');
 assert.equal(uploadHeaders(['Authorization: Bearer override'],'user:pass').get('Authorization'),'Bearer override');
 for(const field of ['Host: test','Cookie: test','X-Test: ok\r\nAuthorization: bad','bad key: value','X-Test'])assert.throws(()=>uploadHeaders([field]));
});
test('output paths accept PUT endpoints/directories and reject unsafe protocols and traversal',()=>{
 assert.equal(outputLocation('https://example.test/live?token=abc').playlist,'index.m3u8');
 assert.equal(outputLocation('hls/out.m3u8').playlist,'out.m3u8');
 for(const value of ['ftp://example.test/live','https://user:pass@example.test/live','../private/out.m3u8','a\nb'])assert.throws(()=>outputLocation(value));
});
for(const type of ['standard','short','ll'])test(type+' produces ordered init/media and a final playlist',async()=>{
 const {publisher,writes}=mock(),segments=new HlsSegments(publisher,type),step=type==='ll'?.2:segments.duration;
 segments.init(encoder.encode('init'));
 for(let t=0;t<segments.duration*2;t+=step){segments.fragment(encoder.encode('fragment'),Number(t.toFixed(5)));await publisher.drain();}
 await segments.finish(segments.duration*2);
 const manifests=writes.filter(w=>w.name==='index.m3u8'),playlist=decoder.decode(manifests.at(-1).bytes);
 assert.equal(writes[0].name,segments.initName);assert.match(playlist,/#EXT-X-ENDLIST/);assert.match(playlist,/#EXTINF:/);
 assert.ok(writes.some(w=>w.name.includes('-segment-')));
 for(const line of playlist.split('\n').filter(l=>l.endsWith('.m4s')))assert.ok(writes.some(w=>w.name===line));
 assert.doesNotMatch(playlist,/#EXT-X-PART:/, 'ended streams use complete segments');
 if(type==='ll'){assert.ok(manifests.some(w=>decoder.decode(w.bytes).includes('#EXT-X-PART:')));assert.doesNotMatch(playlist,/CAN-BLOCK-RELOAD/);}
 assert.equal(writes.at(-1).headers.get('Authorization'),'Bearer test');
});
test('rolling playlists retain six segments with a monotonic media sequence',async()=>{
 const {publisher,writes}=mock(),segments=new HlsSegments(publisher,'short');segments.init(new Uint8Array(8));
 for(let t=0;t<12;t++)segments.fragment(new Uint8Array(8),t);
 await segments.finish(12);
 const playlist=decoder.decode(writes.at(-1).bytes);
 assert.equal((playlist.match(/#EXTINF/g)||[]).length,6);assert.match(playlist,/#EXT-X-MEDIA-SEQUENCE:6\n/);
});
test('output failure is reported without destination or authentication values',async()=>{
 const p=new HlsPublisher({output:'https://example.test/secret/index.m3u8',headers:['Authorization: Bearer hidden']},{fetcher:async()=>{throw Error('SECRET');}});
 p.put('test.m4s',new Uint8Array(8));await assert.rejects(p.drain(),e=>!/SECRET|hidden|secret/.test(e.message));
});
test('bounded queues and size limits stop publication',()=>{
 const {publisher}=mock();publisher.pendingObjects=128;assert.throws(()=>publisher.put('test',new Uint8Array(8)),/bounded queue/);
 const p=new HlsPublisher({output:'https://example.test/live',maxBytes:8});assert.throws(()=>p.put('test',new Uint8Array(9)),/size limit/);
});

test('video clock follows track timestamps rather than audio priming or fragment count',async()=>{
 const {videoClock,fragmentVideoTime}=await import('../web/mp4-clock.mjs');
 const word=n=>{const b=new Uint8Array(4);new DataView(b.buffer).setUint32(0,n);return b};
 const join=(...a)=>Uint8Array.from(a.flatMap(x=>[...x]));
 const box=(name,...data)=>{const bytes=join(...data);return join(word(bytes.length+8),encoder.encode(name),bytes)};
 const tkhd=box('tkhd',new Uint8Array(12),word(7),new Uint8Array(20));
 const mdhd=box('mdhd',new Uint8Array(12),word(90000),new Uint8Array(8));
 const hdlr=box('hdlr',new Uint8Array(8),encoder.encode('vide'),new Uint8Array(8));
 const init=box('moov',box('trak',tkhd,box('mdia',mdhd,hdlr)));
 const clock=videoClock(init);assert.deepEqual(clock,{track:7,timescale:90000});
 const traf=(track,timestamp,version=0)=>box('traf',box('tfhd',word(0),word(track)),box('tfdt',word(version<<24),...(version?[word(0),word(timestamp)]:[word(timestamp)])));
 const fragment=box('moof',traf(9,0),traf(7,21000,1));
 assert.equal(fragmentVideoTime(fragment,clock),21000/90000);
 assert.equal(fragmentVideoTime(box('moof',traf(9,0)),clock),null);
 assert.throws(()=>fragmentVideoTime(new Uint8Array([0,0,0,20,109,111,111,102]),clock));
});
test('empty captures do not publish a playlist referencing a missing init segment',async()=>{
 const {publisher,writes}=mock();await new HlsSegments(publisher).finish(0);assert.equal(writes.length,0);
});

test('slow destinations use bounded concurrency and publish media before coalesced playlists',async()=>{
 let active=0,maximum=0,manifests=0;const written=new Set();
 const publisher=new HlsPublisher({output:'https://example.test/live/index.m3u8'},{fetcher:async(url,options)=>{
  const name=new URL(url).pathname.split('/').pop();active++;maximum=Math.max(maximum,active);
  if(name==='index.m3u8'){
   manifests++;for(const ref of decoder.decode(options.body).split('\n').filter(l=>l.endsWith('.m4s')))assert.ok(written.has(ref),'playlist preceded its media');
  }
  await new Promise(r=>setTimeout(r,name==='index.m3u8'?5:15));written.add(name);active--;return {ok:true};
 }});
 for(let n=0;n<20;n++){publisher.put(n+'.m4s',new Uint8Array(4));publisher.put('index.m3u8',encoder.encode(Array.from({length:n+1},(_,i)=>i+'.m4s').join('\n')));}
 await publisher.drain();assert.equal(maximum,3);assert.ok(manifests<20);assert.equal(publisher.pendingObjects,0);assert.equal(publisher.pendingBytes,0);
});

test('LL live playlists always include an in-progress parent across full segment boundaries',async()=>{
 const {publisher,writes}=mock(),segments=new HlsSegments(publisher,'ll');segments.init(new Uint8Array(8));
 for(let f=0;f<31;f++){segments.fragment(new Uint8Array(8),f/5);await publisher.drain();}
 const playlists=writes.filter(w=>w.name==='index.m3u8').map(w=>decoder.decode(w.bytes));
 assert.ok(playlists.length);for(const playlist of playlists){assert.match(playlist,/#EXTINF:/);assert.match(playlist.trim().split('\n').at(-1),/^#EXT-X-PART:/);}
 await segments.finish(6.2);
});
