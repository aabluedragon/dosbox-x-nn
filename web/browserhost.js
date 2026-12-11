/* Direct WebRTC peers for a WASM game host. GPL-2.0-or-later.
 * Signaling is supplied by the caller; game traffic never uses signaling. */
import {encodePacket, Reassembler} from './browsernet.js';
const MAX_BYTES = 4 * 1024 * 1024;

// Some STUN services answer IPv4 but never finish their IPv6 lookup. A
// bounded gather must still publish the candidates that did arrive.
export function gatherIce(pc, timeoutMs=10000) {
  const hasUdp=()=>pc.localDescription?.sdp?.split(/\r?\n/).some(line=>/^a=candidate:\S+ \d+ udp /i.test(line));
  const noUdp=()=>new Error('WebRTC setup finished without UDP candidates. Check your browser WebRTC/proxy policy and network, or use a browser/device that permits direct UDP.');
  if(pc.iceGatheringState==='complete')return hasUdp()?Promise.resolve():Promise.reject(noUdp());
  return new Promise((resolve,reject)=>{
    const finish=error=>{clearTimeout(timer);pc.removeEventListener('icegatheringstatechange',changed);pc.removeEventListener('connectionstatechange',closed);error?reject(error):resolve();};
    const changed=()=>{if(pc.iceGatheringState==='complete')finish(hasUdp()?undefined:noUdp());};
    const closed=()=>{if(pc.connectionState==='closed')finish(new Error('Peer closed'));};
    const timer=setTimeout(()=>{
      finish(hasUdp()?undefined:noUdp());
    },timeoutMs);
    pc.addEventListener('icegatheringstatechange',changed);
    pc.addEventListener('connectionstatechange',closed);
    changed();closed();
  });
}

export class BrowserGameHost {
  constructor({mode, onPacket=()=>{}, onPeer=()=>{}, iceServers=[], gameHost=true}) {
    if (!['ipx','inputnet','streamnet','rollback','serial'].includes(mode)) throw new Error('Unknown hosting mode');
    this.mode=mode; this.host=gameHost; this.closed=false; this.peers=new Map();
    this.onPacket=onPacket; this.onPeer=onPeer; this.iceServers=iceServers; this.nextPeer=1; this.pending=[]; this.pendingBytes=0;
  }
  // Validate hosting before the guest starts, and reuse that offer for the
  // first participant instead of gathering ICE a second time.
  async prepare() {
    if(!this.host)return;
    if(!this.preparing)this.preparing=this.createOffer().then(offer=>{this.preparedOffer=offer;});
    await this.preparing;
  }
  async createOffer() {
    if(!this.closed&&this.preparedOffer){const offer=this.preparedOffer;this.preparedOffer=null;return offer;}
    if(this.closed || this.peers.size>=64 || (!this.host && this.peers.size)) throw new Error('Host is closed or full');
    const id=this.nextPeer++;
    if(id>=0x0ffffffe) throw new Error('Peer IDs exhausted; restart the host');
    const serial=this.mode==='serial';
    if(serial && this.peers.size) throw new Error('Nullmodem accepts one peer at a time');
    const pc=new RTCPeerConnection({iceServers:this.iceServers,bundlePolicy:'max-bundle'});
    const channel=pc.createDataChannel(serial?'dosbox-serial':'dosbox-udp',serial?{ordered:true}:{ordered:false,maxRetransmits:0});
    channel.binaryType='arraybuffer';
    const peer={pc,channel,fragments:new Reassembler(),sequence:0,opened:false,timer:null};
    this.peers.set(id,peer);
    const close=()=>this.disconnect(id);
    channel.onclose=close; channel.onerror=close;
    pc.onconnectionstatechange=()=>{if(['closed','failed'].includes(pc.connectionState))close();};
    channel.onopen=()=>{
      clearTimeout(peer.timer);peer.opened=true;this.onPeer(id,true);this.flushPending(id);
      if(serial)this.onPacket(id,new Uint8Array()); // Accept even if the guest waits to read first.
    };
    channel.onmessage=e=>{
      if(!peer.opened || this.closed)return;
      const data=new Uint8Array(e.data);
      if(data.length>65536){close();return;}
      const packet=serial?data:peer.fragments.receive(data);
      if(packet)this.onPacket(id,packet);
    };
    try {
      await pc.setLocalDescription(await pc.createOffer());
      await gatherIce(pc);
      if(!peer.opened)peer.timer=setTimeout(close,180000);
      return {peer:id,mode:this.mode,description:pc.localDescription.toJSON()};
    } catch(error){close();throw error;}
  }
  async acceptAnswer(id, description) {
    const peer=this.peers.get(id);
    if(!peer || this.closed)throw new Error('Unknown peer invitation');
    if(typeof description==='string')description=JSON.parse(description);
    if(description?.type!=='answer' || typeof description.sdp!=='string' || description.sdp.length>65536)throw new Error('A WebRTC answer is required');
    try{await peer.pc.setRemoteDescription(description);}catch(error){this.disconnect(id);throw error;}
  }
  async acceptOffer(description) {
    if(this.closed||this.peers.size>=64||((!this.host||this.mode==='serial')&&this.peers.size))throw new Error('Host closed or full');
    if(typeof description==='string')description=JSON.parse(description);
    if(description?.type!=='offer'||typeof description.sdp!=='string'||description.sdp.length>65536)throw new Error('A WebRTC offer is required');
    const id=this.nextPeer++,serial=this.mode==='serial';if(id>=0x0ffffffe)throw new Error('Peer IDs exhausted; restart the session');
    const pc=new RTCPeerConnection({iceServers:this.iceServers,bundlePolicy:'max-bundle'});
    const peer={pc,channel:null,fragments:new Reassembler(),sequence:0,opened:false,timer:null};this.peers.set(id,peer);
    pc.onconnectionstatechange=()=>{if(['closed','failed'].includes(pc.connectionState))this.disconnect(id);};
    pc.ondatachannel=e=>{
      const channel=e.channel;
      if(peer.channel||channel.label!==(serial?'dosbox-serial':'dosbox-udp')||channel.ordered!==serial||
       (serial?(channel.maxRetransmits!==null||channel.maxPacketLifeTime!==null):channel.maxRetransmits!==0)){channel.close();this.disconnect(id);return;}
      peer.channel=channel;channel.binaryType='arraybuffer';
      channel.onclose=()=>this.disconnect(id);channel.onerror=()=>this.disconnect(id);
      channel.onopen=()=>{clearTimeout(peer.timer);peer.opened=true;this.onPeer(id,true);this.flushPending(id);if(serial&&this.host)this.onPacket(id,new Uint8Array());};
      channel.onmessage=e=>{if(!peer.opened)return;const data=new Uint8Array(e.data);if(data.length>65536){this.disconnect(id);return;}const packet=serial?data:peer.fragments.receive(data);if(packet)this.onPacket(id,packet);};
    };
    try{
      await pc.setRemoteDescription(description);await pc.setLocalDescription(await pc.createAnswer());
      await gatherIce(pc);
      if(!peer.opened)peer.timer=setTimeout(()=>this.disconnect(id),180000);
      return {peer:id,mode:this.mode,description:pc.localDescription.toJSON()};
    }catch(error){this.disconnect(id);throw error;}
  }
  flushPending(id){const packets=this.pending;this.pending=[];this.pendingBytes=0;for(const packet of packets){if(!this.sendTo(id,packet))break;}}
  send(packet){
    if(this.closed||this.host)return false;
    const id=this.peers.keys().next().value;
    if(id!==undefined&&this.peers.get(id).opened)return this.sendTo(id,packet);
    if(packet.length>65507||this.pending.length>=128||this.pendingBytes+packet.length>MAX_BYTES)return false;
    this.pending.push(packet.slice());this.pendingBytes+=packet.length;return true;
  }
  sendTo(id,packet) {
    const peer=this.peers.get(id);
    if(this.closed || !peer?.opened || packet.length>65507)return false;
    const frames=this.mode==='serial'?[packet]:encodePacket(peer.sequence++,packet);
    if(peer.channel.bufferedAmount+frames.reduce((n,f)=>n+f.length,0)>MAX_BYTES){
      if(this.mode==='serial')this.disconnect(id);
      return false;
    }
    try{for(const frame of frames)peer.channel.send(frame);return true;}catch{this.disconnect(id);return false;}
  }
  disconnect(id) {
    const peer=this.peers.get(id);if(!peer)return;
    this.peers.delete(id);clearTimeout(peer.timer);peer.channel?.close();peer.pc.close();
    if(this.preparedOffer?.peer===id)this.preparedOffer=null;
    if(peer.opened)this.onPeer(id,false);
  }
  close(){if(this.closed)return;this.closed=true;this.pending=[];this.pendingBytes=0;for(const id of [...this.peers.keys()])this.disconnect(id);}
}
