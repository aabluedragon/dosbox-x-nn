import {test} from 'node:test';
import assert from 'node:assert/strict';
import {BrowserGameHost,gatherIce} from '../web/browserhost.js';
import {Reassembler,encodePacket} from '../web/browsernet.js';
import {encodeInvitation,decodeInvitation} from '../web/signaling.js';
class Channel{constructor(label,options){Object.assign(this,{label,bufferedAmount:0,maxPacketLifeTime:null,maxRetransmits:null,...options,sent:[]});}send(data){this.sent.push(new Uint8Array(data));}close(){}}
class Peer{
 constructor(){this.iceGatheringState='complete';this.connectionState='new';}
 createDataChannel(label,opts){return this.channel=new Channel(label,opts);}
 async createOffer(){return{type:'offer',sdp:'m=application 9 UDP/DTLS/SCTP webrtc-datachannel\r\na=candidate:1 1 udp 123 203.0.113.1 5000 typ host\r\n'};}
 async createAnswer(){return{type:'answer',sdp:'m=application 9 UDP/DTLS/SCTP webrtc-datachannel\r\na=candidate:1 1 udp 123 203.0.113.1 5000 typ host\r\n'};}
 async setLocalDescription(d){this.localDescription={...d,toJSON:()=>d};}async setRemoteDescription(d){this.remote=d;}
 close(){this.connectionState='closed';}
}
globalThis.RTCPeerConnection=Peer;
test('a slow STUN lookup preserves usable UDP candidates at the gathering deadline',async()=>{
 const pc=new EventTarget();Object.assign(pc,{iceGatheringState:'gathering',connectionState:'new',localDescription:{sdp:'a=candidate:1 1 udp 123 203.0.113.1 5000 typ srflx\r\n'}});
 await gatherIce(pc,5);
 pc.localDescription.sdp='';await assert.rejects(gatherIce(pc,5),/without UDP candidates/);
 const waiting=gatherIce(pc,1000);pc.connectionState='closed';pc.dispatchEvent(new Event('connectionstatechange'));await assert.rejects(waiting,/Peer closed/);
});
for(const mode of ['ipx','inputnet','streamnet','rollback','serial']){
 test(`${mode}: peer addresses stay separate, queued client data survives setup`,async()=>{
  const received=[],states=[];const host=new BrowserGameHost({mode,onPacket:(id,data)=>received.push({id,data}),onPeer:(id,alive)=>states.push([id,alive])});
  const one=await host.createOffer(),p=host.peers.get(one.peer);p.channel.onopen();
  if(mode==='serial')await assert.rejects(host.createOffer());else{const two=await host.createOffer();host.peers.get(two.peer).channel.onopen();host.sendTo(two.peer,new Uint8Array([99]));assert.equal(p.channel.sent.length,0);}
  const payload=Uint8Array.from({length:256},(_,i)=>i),frames=mode==='serial'?[payload]:encodePacket(10,payload);
  for(const frame of frames)p.channel.onmessage({data:frame.buffer});assert.equal(received.at(-1).id,one.peer);assert.deepEqual(received.at(-1).data,payload);
  host.close();assert.ok(states.some(([id,alive])=>id===one.peer&&!alive));
  const guest=new BrowserGameHost({mode,gameHost:false});assert.equal(guest.send(payload),true);const offer=await guest.createOffer();const gp=guest.peers.get(offer.peer);gp.channel.onopen();assert.ok(gp.channel.sent.length);guest.close();
 });
}
test('manual invitation codes preserve Unicode and refuse oversized messages',()=>{
 const offer={description:{type:'offer',sdp:'m=application 😀'},peer:1};assert.deepEqual(decodeInvitation(encodeInvitation(offer)),offer);assert.throws(()=>encodeInvitation({sdp:'x'.repeat(70000)}));
});
test('datagram fragments retain all bytes with reordered arrival',()=>{const payload=Uint8Array.from({length:65507},(_,i)=>i%256);const r=new Reassembler();let result;for(const f of encodePacket(1,payload).reverse())result=r.receive(f)||result;assert.deepEqual(result,payload);});
test('an answerer whose channel opens during setup keeps its live connection',async()=>{
 class EagerPeer extends Peer{async setRemoteDescription(d){await super.setRemoteDescription(d);const c=new Channel('dosbox-serial',{ordered:true});this.ondatachannel({channel:c});c.onopen();}}
 globalThis.RTCPeerConnection=EagerPeer;
 try{const received=[];const host=new BrowserGameHost({mode:'serial',onPacket:(id,data)=>received.push([id,data.length])});const answer=await host.acceptOffer({type:'offer',sdp:'m=application 9 UDP/DTLS/SCTP webrtc-datachannel'});assert.equal(host.peers.get(answer.peer).timer,null);assert.deepEqual(received,[[answer.peer,0]]);host.close();}finally{globalThis.RTCPeerConnection=Peer;}
});
test('completed ICE gathering cannot silently advertise an empty or TCP-only offer',async()=>{
 const pc=new EventTarget();Object.assign(pc,{iceGatheringState:'complete',connectionState:'new',localDescription:{sdp:''}});
 await assert.rejects(gatherIce(pc),/without UDP candidates/);
 pc.localDescription.sdp='a=candidate:1 1 tcp 123 203.0.113.1 5000 typ host\r\n';await assert.rejects(gatherIce(pc),/without UDP candidates/);
 pc.iceGatheringState='gathering';const pending=gatherIce(pc,1000);pc.iceGatheringState='complete';pc.dispatchEvent(new Event('icegatheringstatechange'));await assert.rejects(pending,/without UDP candidates/);
});
test('hosting preflight reuses its first offer, including serial single-peer limits',async()=>{
 for(const mode of ['ipx','serial']){
  const host=new BrowserGameHost({mode});await host.prepare();await host.prepare();assert.equal(host.peers.size,1);
  const offer=await host.createOffer();assert.equal(offer.peer,1);assert.equal(host.peers.size,1);assert.equal(host.preparedOffer,null);host.close();
 }
});
test('blocked hosting preflight closes its peer instead of starting an unusable host',async()=>{
 class Blocked extends Peer{async createOffer(){return {type:'offer',sdp:'m=application 9 UDP/DTLS/SCTP webrtc-datachannel'};}}
 globalThis.RTCPeerConnection=Blocked;
 try{const host=new BrowserGameHost({mode:'ipx'});await assert.rejects(host.prepare(),/without UDP candidates/);assert.equal(host.peers.size,0);host.close();}
 finally{globalThis.RTCPeerConnection=Peer;}
});
