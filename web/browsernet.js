/* Browser transport for DOSBox-X-NN's existing UDP listeners. GPL-2.0-or-later.
 * WebRTC signaling uses a WebTransport stream on the same UDP port. No HTTP,
 * WebSocket, STUN or TURN signaling server is opened by the emulator.
 */
const HEADER = 16, CHUNK = 1100, MAX_PACKET = 65507, MAX_BYTES = 4 * 1024 * 1024;
const MAGIC = [0x4e, 0x4e, 0x42, 0x31]; // NNB1

export function encodePacket(sequence, packet) {
  if (packet.byteLength > MAX_PACKET) throw new Error('Network packet exceeds 65507 bytes');
  const count = Math.max(1, Math.ceil(packet.byteLength / CHUNK));
  return Array.from({length:count}, (_, index) => {
    const bytes = packet.subarray(index * CHUNK, (index + 1) * CHUNK);
    const out = new Uint8Array(HEADER + bytes.length), view = new DataView(out.buffer);
    out.set(MAGIC); view.setUint32(4, sequence); view.setUint16(8, index);
    view.setUint16(10, count); view.setUint32(12, packet.length); out.set(bytes, HEADER);
    return out;
  });
}

export class Reassembler {
  pending = new Map();
  bytes = 0;
  receive(packet) {
    const now = performance.now();
    for (const [id, item] of this.pending) if (now - item.created > 2000) {
      this.pending.delete(id); this.bytes -= item.data.length;
    }
    if (packet.length < HEADER || MAGIC.some((n, i) => packet[i] !== n)) return null;
    const view = new DataView(packet.buffer, packet.byteOffset, packet.byteLength);
    const id = view.getUint32(4), index = view.getUint16(8), count = view.getUint16(10), size = view.getUint32(12);
    if (size > MAX_PACKET || count !== Math.max(1, Math.ceil(size / CHUNK)) || index >= count) return null;
    const start = index * CHUNK, end = Math.min(start + CHUNK, size);
    if (packet.length - HEADER !== end - start) return null;
    if (count === 1) return packet.slice(HEADER);
    let item = this.pending.get(id);
    if (item && item.data.length !== size) { this.pending.delete(id); this.bytes -= item.data.length; return null; }
    if (!item) {
      while (this.pending.size >= 32 || this.bytes + size > 1024 * 1024) {
        const oldest = this.pending.keys().next().value;
        this.bytes -= this.pending.get(oldest).data.length; this.pending.delete(oldest);
      }
      item = {created:now, data:new Uint8Array(size), seen:new Uint8Array(count), left:count};
      this.pending.set(id, item); this.bytes += size;
    }
    if (item.seen[index]) {
      if (packet.subarray(HEADER).some((n, i) => n !== item.data[start + i])) {
        this.pending.delete(id); this.bytes -= size;
      }
      return null;
    }
    item.data.set(packet.subarray(HEADER), start); item.seen[index] = 1;
    if (--item.left) return null;
    this.pending.delete(id); this.bytes -= size; return item.data;
  }
}

function transportOptions(hash) {
  const options = {requireUnreliable:true, congestionControl:'low-latency'};
  if (hash) {
    hash = hash.replaceAll(':', '').trim();
    if (!/^[\da-f]{64}$/i.test(hash)) throw new Error('Certificate fingerprint must contain 64 hexadecimal digits');
    options.serverCertificateHashes = [{algorithm:'sha-256', value:Uint8Array.from(hash.match(/../g), n=>parseInt(n,16))}];
  }
  return options;
}

export function record(data) {
  const out = new Uint8Array(4 + data.length);
  new DataView(out.buffer).setUint32(0, data.length); out.set(data, 4); return out;
}

export class RecordReader {
  constructor(reader) { this.reader = reader; this.buffer = new Uint8Array(); }
  async next() {
    while (true) {
      if (this.buffer.length >= 4) {
        const length = new DataView(this.buffer.buffer, this.buffer.byteOffset).getUint32(0);
        if (length > 65536) throw new Error('Oversized stream record');
        if (this.buffer.length >= length + 4) {
          const result = this.buffer.slice(4, 4 + length); this.buffer = this.buffer.slice(4 + length); return result;
        }
      }
      const {value, done} = await this.reader.read();
      if (done) {
        if (this.buffer.length) throw new Error('Connection ended inside a stream record');
        return null;
      }
      const next = new Uint8Array(this.buffer.length + value.length);
      next.set(this.buffer); next.set(value, this.buffer.length); this.buffer = next;
      if (this.buffer.length > MAX_BYTES) throw new Error('Stream receive buffer exceeded');
    }
  }
}

/** Returns a packet-preserving transport; serial mode is reliable and ordered.
 * The caller owns onPacket/onClose and must close the transport on teardown. */
export async function connectBrowserNet({url, certificateHash='', transport='webtransport', mode='ipx', onPacket=()=>{}, onClose=()=>{}}) {
  if (!globalThis.WebTransport) throw new Error('This browser needs WebTransport support to connect on the existing UDP port');
  if (!['ipx','inputnet','streamnet','rollback','serial'].includes(mode)) throw new Error('Unknown multiplayer protocol');
  const endpoint = new URL(url);
  if (endpoint.protocol !== 'https:') throw new Error('The game endpoint must use https:// (HTTP/3 on the UDP game port)');
  const serial = mode === 'serial', options = transportOptions(certificateHash);
  const fragments = new Reassembler();
  let closed = false, sequence = 0, closeWire = ()=>{}, writeWire = ()=>false;
  const fail = error => {
    if (closed) return;
    closed = true; closeWire(); onClose(error instanceof Error ? error : new Error(String(error)));
  };
  const receive = data => {
    if (closed) return;
    const packet = serial ? data : fragments.receive(data);
    if (packet) onPacket(packet);
  };
  const api = {
    mode, transport,
    send(packet) {
      if (closed || packet.length > MAX_PACKET) return false;
      const frames = serial ? [packet] : encodePacket(sequence++, packet);
      const accepted = writeWire(frames);
      if (!accepted && serial) fail(new Error('Reliable serial send queue is full'));
      return accepted;
    },
    close() { if (closed) return; closed = true; closeWire(); },
    get closed() { return closed; },
  };

  if (transport === 'webrtc') {
    endpoint.pathname = '/rtc';
    const setup = new WebTransport(endpoint.href, options);
    setup.closed.catch(()=>{});
    const pc = new RTCPeerConnection({iceServers:[], bundlePolicy:'max-bundle'});
    const channel = pc.createDataChannel(serial ? 'dosbox-serial' : 'dosbox-udp', serial ? {ordered:true} : {ordered:false,maxRetransmits:0});
    channel.binaryType = 'arraybuffer';
    channel.onmessage = event => receive(new Uint8Array(event.data));
    channel.onclose = () => fail(new Error('WebRTC data channel closed'));
    closeWire = () => { setup.close(); channel.close(); pc.close(); };
    let openTimeout;
    const opened = new Promise((resolve,reject) => {
      channel.onopen = resolve;
      channel.onerror = () => reject(new Error('WebRTC data channel failed'));
      pc.onconnectionstatechange = () => { if (['failed','closed'].includes(pc.connectionState)) reject(new Error('WebRTC connection failed')); };
    });
    // Attach a handler immediately: setup can fail before the channel promise is awaited.
    opened.catch(()=>{});
    try {
      await setup.ready;
      await pc.setLocalDescription(await pc.createOffer());
      if (pc.iceGatheringState !== 'complete') await new Promise((resolve,reject) => {
        const timeout = setTimeout(()=>reject(new Error('ICE gathering timed out')),10000);
        pc.onicegatheringstatechange = () => { if (pc.iceGatheringState === 'complete') { clearTimeout(timeout); resolve(); } };
      });
      const stream = await setup.createBidirectionalStream();
      const writer = stream.writable.getWriter();
      const reader = new RecordReader(stream.readable.getReader());
      await writer.write(record(new TextEncoder().encode(JSON.stringify(pc.localDescription))));
      const answer = await reader.next();
      if (!answer) throw new Error('WebRTC setup closed without an answer');
      await pc.setRemoteDescription(JSON.parse(new TextDecoder().decode(answer)));
      await Promise.race([opened, new Promise((_,reject)=>{ openTimeout=setTimeout(()=>reject(new Error('WebRTC connection timed out')),15000); })]);
      clearTimeout(openTimeout);
      setup.close();
      writeWire = frames => {
        const size = frames.reduce((n,f)=>n+f.length,0);
        if (channel.readyState !== 'open' || channel.bufferedAmount + size > MAX_BYTES) return false;
        try { for (const frame of frames) channel.send(frame); return true; } catch { return false; }
      };
      pc.onconnectionstatechange = () => { if (['failed','closed'].includes(pc.connectionState)) fail(new Error('WebRTC connection closed')); };
    } catch (error) { clearTimeout(openTimeout); closed = true; closeWire(); throw error; }
    return api;
  }
  if (transport !== 'webtransport') throw new Error('Unknown browser transport');
  endpoint.pathname = '/' + (mode==='inputnet'?'streamnet':mode);
  const session = new WebTransport(endpoint.href, options);
  closeWire = () => session.close();
  try { await session.ready; } catch (error) { session.close(); throw error; }
  session.closed.then(()=>fail(new Error('WebTransport session closed')),fail);
  let writer;
  if (serial) {
    const stream = await session.createBidirectionalStream();
    writer = stream.writable.getWriter();
    const reader = new RecordReader(stream.readable.getReader());
    // Make the bidirectional stream visible even if the guest has not sent a
    // byte yet. Zero-length serial records have no effect on the byte stream.
    await writer.write(record(new Uint8Array()));
    (async()=>{ while (!closed) { const data=await reader.next(); if (data===null) break; receive(data); } })().catch(fail);
  } else {
    writer = session.datagrams.writable.getWriter();
    const reader = session.datagrams.readable.getReader();
    (async()=>{ while (!closed) { const {value,done}=await reader.read(); if(done)break;receive(value); } })().catch(fail);
  }
  const queue = [];
  let queued = 0, writing = false;
  const drain = async () => {
    if (writing) return;
    writing = true;
    try {
      while (queue.length && !closed) {
        const frame = queue.shift();
        await writer.write(frame); queued -= frame.length;
      }
    } catch(error) { fail(error); }
    finally { writing = false; }
  };
  writeWire = frames => {
    const encoded = serial ? frames.map(record) : frames;
    const size = encoded.reduce((n,f)=>n+f.length,0);
    if (queued + size > MAX_BYTES || queue.length + encoded.length > 2048) return false;
    queue.push(...encoded); queued += size; drain(); return true;
  };
  return api;
}
