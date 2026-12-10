//! Encrypted WebTransport sessions on an externally owned UDP listener.
use crate::{demux, framing, socket::SamePortSocket};
use quinn::{ConnectionId, ConnectionIdGenerator};
use quinn_proto::RandomConnectionIdGenerator;
use std::collections::{BTreeMap, VecDeque};
use std::net::SocketAddr;
use std::sync::atomic::{AtomicBool, AtomicU32, Ordering};
use std::sync::{Arc, Mutex};
use std::time::{Duration, Instant};
use tokio::sync::mpsc;
use wtransport::{Identity, VarInt};

const MAX_PEERS: usize = 64;
const MAX_PACKETS: usize = 2048;
const MAX_PACKET_BYTES: usize = 4 * 1024 * 1024;

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Mode {
    Ipx,
    Streamnet,
    Rollback,
    Serial,
}

impl Mode {
    pub fn path(self) -> &'static str {
        match self {
            Self::Ipx => "/ipx",
            Self::Streamnet => "/streamnet",
            Self::Rollback => "/rollback",
            Self::Serial => "/serial",
        }
    }
}

#[derive(Debug)]
pub struct Packet {
    pub peer: u32,
    pub data: Vec<u8>,
}

#[derive(Default)]
pub(crate) struct Packets {
    bytes: usize,
    packets: VecDeque<Packet>,
}

impl Packets {
    pub(crate) fn push(&mut self, peer: u32, data: Vec<u8>) -> bool {
        if self.packets.len() >= MAX_PACKETS || self.bytes + data.len() > MAX_PACKET_BYTES {
            return false;
        }
        self.bytes += data.len();
        self.packets.push_back(Packet { peer, data });
        true
    }
    pub(crate) fn pop(&mut self) -> Option<Packet> {
        let packet = self.packets.pop_front()?;
        self.bytes -= packet.data.len();
        Some(packet)
    }
}

struct Peer {
    outgoing: mpsc::Sender<Vec<u8>>,
    connection: wtransport::Connection,
    accepted: bool,
}

struct Shared {
    mode: Mode,
    origins: Vec<String>,
    peers: Mutex<BTreeMap<u32, Peer>>,
    incoming: Mutex<Packets>,
    next_id: Arc<AtomicU32>,
    rtc: Arc<crate::rtc::Hub>,
    signal_hub: Arc<Mutex<crate::signaling::Hub>>,
    signal_limit: Arc<tokio::sync::Semaphore>,
    closed: AtomicBool,
}

struct ConnectionIds(RandomConnectionIdGenerator);
impl ConnectionIdGenerator for ConnectionIds {
    fn generate_cid(&mut self) -> ConnectionId {
        let random = self.0.generate_cid();
        let mut bytes = [0; demux::CID_LENGTH];
        bytes.copy_from_slice(random.as_ref());
        bytes[..demux::CID_PREFIX.len()].copy_from_slice(demux::CID_PREFIX);
        ConnectionId::new(&bytes)
    }
    fn cid_len(&self) -> usize {
        demux::CID_LENGTH
    }
    fn cid_lifetime(&self) -> Option<Duration> {
        None
    }
}

pub struct Engine {
    pub socket: Arc<SamePortSocket>,
    pub certificate_hash: [u8; 32],
    endpoint: quinn::Endpoint,
    shared: Arc<Shared>,
    receive_turn: AtomicBool,
    signaling: Mutex<Option<tokio::task::JoinHandle<()>>>,
}

impl Engine {
    /// Call inside a Tokio runtime. `address` describes the existing listener;
    /// this constructor does not bind it or any other network socket.
    pub fn new(address: SocketAddr, mode: Mode, origins: Vec<String>) -> Result<Self, String> {
        Self::construct(address, mode, origins, true)
    }

    /// Native game client: WebRTC can receive on the existing UDP socket,
    /// without exposing any WebTransport application listener.
    pub fn new_client(address: SocketAddr, mode: Mode) -> Result<Self, String> {
        Self::construct(address, mode, vec![], false)
    }

    pub fn start_signaling(&self, config: serde_json::Value) {
        let endpoint = self.endpoint.clone();
        let rtc = self.shared.rtc.clone();
        let task = tokio::spawn(async move {
            if let Err(error) = crate::signaling::native_client(endpoint, rtc, config).await {
                eprintln!("WEBNET: signaling failed: {error}");
            }
        });
        if let Some(old) = self.signaling.lock().unwrap().replace(task) {
            old.abort();
        }
    }

    pub fn mode(&self) -> Mode {
        self.shared.mode
    }

    pub fn answer_offer(&self, address: SocketAddr, sdp: &str) -> Result<Vec<u8>, String> {
        self.shared.rtc.offer_with_role(address, sdp, false)
    }

    fn construct(
        address: SocketAddr,
        mode: Mode,
        origins: Vec<String>,
        listen: bool,
    ) -> Result<Self, String> {
        let identity =
            Identity::self_signed(["localhost", "dosbox.local"]).map_err(|e| e.to_string())?;
        let certificate_hash = *identity.certificate_chain().as_slice()[0].hash().as_ref();
        let mut config = crate::signaling::server_config(identity, address.port())?;
        config.quic_endpoint_config_mut().cid_generator(|| {
            Box::new(ConnectionIds(RandomConnectionIdGenerator::new(
                demux::CID_LENGTH,
            )))
        });
        let socket = Arc::new(SamePortSocket::new(address));
        let endpoint = quinn::Endpoint::new_with_abstract_socket(
            config.quic_endpoint_config().clone(),
            listen.then(|| config.quic_config().clone()),
            socket.clone(),
            Arc::new(quinn::TokioRuntime),
        )
        .map_err(|e| e.to_string())?;
        let next_id = Arc::new(AtomicU32::new(1));
        let rtc = crate::rtc::Hub::new(socket.clone(), mode, next_id.clone());
        let shared = Arc::new(Shared {
            mode,
            origins,
            peers: Mutex::default(),
            incoming: Mutex::default(),
            next_id,
            rtc,
            signal_hub: Arc::new(Mutex::new(crate::signaling::Hub::default())),
            signal_limit: Arc::new(tokio::sync::Semaphore::new(128)),
            closed: AtomicBool::new(false),
        });
        let acceptor = endpoint.clone();
        let state = shared.clone();
        let pending = Arc::new(tokio::sync::Semaphore::new(MAX_PEERS));
        tokio::spawn(async move {
            while let Some(incoming) = acceptor.accept().await {
                if state.closed.load(Ordering::Acquire) {
                    break;
                }
                if state.peers.lock().unwrap().len() >= MAX_PEERS {
                    incoming.refuse();
                    continue;
                }
                let Ok(permit) = pending.clone().try_acquire_owned() else {
                    incoming.refuse();
                    continue;
                };
                let state = state.clone();
                tokio::spawn(async move {
                    let _permit = permit;
                    // Bound half-open HTTP/3/TLS sessions as well as established peers.
                    let _ =
                        tokio::time::timeout(Duration::from_secs(15), establish(state, incoming))
                            .await;
                });
            }
        });
        Ok(Self {
            socket,
            certificate_hash,
            endpoint,
            shared,
            receive_turn: AtomicBool::new(false),
            signaling: Mutex::new(None),
        })
    }

    pub fn feed(&self, source: SocketAddr, packet: &[u8]) -> bool {
        if let Some(reply) = crate::signaling::stun(packet, source) {
            self.socket.send_wire(source, &reply);
            return true;
        }
        match demux::classify(packet) {
            demux::DatagramType::Native => return false,
            demux::DatagramType::WebRtc => {
                self.shared.rtc.feed(source, packet);
                return true;
            }
            demux::DatagramType::WebTransport => {}
        }
        // Even an overloaded browser queue consumes its own packet; never pass
        // encrypted handshake bytes into a legacy game protocol by accident.
        self.socket.feed(source, packet);
        true
    }

    pub fn receive(&self) -> Option<Packet> {
        if self.receive_turn.fetch_xor(true, Ordering::Relaxed) {
            self.shared
                .rtc
                .receive()
                .or_else(|| self.shared.incoming.lock().unwrap().pop())
        } else {
            self.shared
                .incoming
                .lock()
                .unwrap()
                .pop()
                .or_else(|| self.shared.rtc.receive())
        }
    }

    pub fn send(&self, peer: u32, data: &[u8]) -> bool {
        if data.len() > framing::MAX_PACKET {
            return false;
        }
        let outgoing = self
            .shared
            .peers
            .lock()
            .unwrap()
            .get(&peer)
            .map(|p| p.outgoing.clone());
        if let Some(outgoing) = outgoing {
            outgoing.try_send(data.to_vec()).is_ok()
        } else {
            self.shared.rtc.send(peer, data)
        }
    }

    pub fn peer_address(&self, peer: u32) -> Option<SocketAddr> {
        self.shared
            .peers
            .lock()
            .unwrap()
            .get(&peer)
            .map(|p| p.connection.remote_address())
            .or_else(|| self.shared.rtc.peer_address(peer))
    }
    pub fn alive(&self, peer: u32) -> bool {
        self.shared.peers.lock().unwrap().contains_key(&peer) || self.shared.rtc.alive(peer)
    }

    pub fn accept(&self) -> Option<u32> {
        let mut peers = self.shared.peers.lock().unwrap();
        if let Some((&id, peer)) = peers.iter_mut().find(|(_, p)| !p.accepted) {
            peer.accepted = true;
            return Some(id);
        }
        drop(peers);
        self.shared.rtc.accept()
    }

    pub fn disconnect(&self, peer: u32) {
        if let Some(peer) = self.shared.peers.lock().unwrap().remove(&peer) {
            peer.connection
                .close(VarInt::from_u32(0), b"peer disconnected");
        }
        self.shared.rtc.disconnect(peer);
    }
}

impl Drop for Engine {
    fn drop(&mut self) {
        if let Some(task) = self.signaling.lock().unwrap().take() {
            task.abort();
        }
        self.shared.closed.store(true, Ordering::Release);
        self.shared.rtc.close();
        self.endpoint
            .close(quinn::VarInt::from_u32(0), b"listener stopped");
        self.shared.peers.lock().unwrap().clear();
    }
}

async fn establish(state: Arc<Shared>, incoming: quinn::Incoming) -> Result<(), ()> {
    let mut connecting = incoming.accept().map_err(|_| ())?;
    let native = {
        let data = connecting.handshake_data().await.map_err(|_| ())?;
        data.downcast_ref::<quinn::crypto::rustls::HandshakeData>()
            .and_then(|d| d.protocol.as_deref())
            == Some(crate::signaling::ALPN)
    };
    if native {
        let c = connecting.await.map_err(|_| ())?;
        let permit = state
            .signal_limit
            .clone()
            .try_acquire_owned()
            .map_err(|_| ())?;
        tokio::spawn(async move {
            let _permit = permit;
            if let Ok(Ok((send, recv))) =
                tokio::time::timeout(Duration::from_secs(10), c.accept_bi()).await
            {
                let _ = crate::signaling::session(
                    state.signal_hub.clone(),
                    recv,
                    send,
                    c.remote_address(),
                )
                .await;
            }
            c.close(0u32.into(), b"signaling ended");
        });
        return Ok(());
    }
    let request = wtransport::endpoint::IncomingSessionFuture::with_quic_connecting(connecting)
        .await
        .map_err(|_| ())?;
    let signal_setup = request.path() == "/signal";
    let rtc_setup = request.path() == "/rtc";
    if request.path() != state.mode.path() && !rtc_setup && !signal_setup {
        request.not_found().await;
        return Ok(());
    }
    if !state.origins.is_empty()
        && !request
            .origin()
            .is_some_and(|o| state.origins.iter().any(|allowed| allowed == o))
    {
        request.forbidden().await;
        return Ok(());
    }
    let authority = request.authority().to_string();
    let connection = request.accept().await.map_err(|_| ())?;
    if signal_setup {
        let permit = state
            .signal_limit
            .clone()
            .try_acquire_owned()
            .map_err(|_| ())?;
        tokio::spawn(async move {
            let _permit = permit;
            if let Ok(Ok((send, recv))) =
                tokio::time::timeout(Duration::from_secs(10), connection.accept_bi()).await
            {
                let _ = crate::signaling::session(
                    state.signal_hub.clone(),
                    recv,
                    send,
                    connection.remote_address(),
                )
                .await;
            }
            connection.close(0u32.into(), b"signaling ended");
        });
        return Ok(());
    }
    if rtc_setup {
        let result = rtc_setup_stream(&state, &authority, &connection).await;
        if result.is_err() {
            eprintln!("WEBNET: RTC setup failed for {authority}");
        }
        connection.close(VarInt::from_u32(0), b"signaling complete");
        return result;
    }
    let id = state
        .next_id
        .fetch_update(Ordering::AcqRel, Ordering::Acquire, |id| {
            (id < 0x0ffffffe).then_some(id + 1)
        })
        .map_err(|_| ())?;
    let (outgoing, receiver) = mpsc::channel(128);
    {
        let mut peers = state.peers.lock().unwrap();
        if state.closed.load(Ordering::Acquire) || peers.len() >= MAX_PEERS {
            connection.close(VarInt::from_u32(1), b"listener busy");
            return Ok(());
        }
        peers.insert(
            id,
            Peer {
                outgoing,
                connection: connection.clone(),
                accepted: false,
            },
        );
    }
    // The setup deadline ends here. A live session is not limited to 15 seconds.
    tokio::spawn(async move {
        if state.mode == Mode::Serial {
            let _ = serial_session(&state, id, &connection, receiver).await;
        } else {
            let _ = datagram_session(&state, id, &connection, receiver).await;
        }
        connection.close(VarInt::from_u32(0), b"session closed");
        state.peers.lock().unwrap().remove(&id);
    });
    Ok(())
}

async fn rtc_setup_stream(
    state: &Shared,
    authority: &str,
    connection: &wtransport::Connection,
) -> Result<(), ()> {
    let (mut send, mut receive) = connection.accept_bi().await.map_err(|_| ())?;
    let mut header = [0; 4];
    receive.read_exact(&mut header).await.map_err(|_| ())?;
    let size = u32::from_be_bytes(header) as usize;
    if size == 0 || size > 65536 {
        return Err(());
    }
    let mut offer = vec![0; size];
    receive.read_exact(&mut offer).await.map_err(|_| ())?;
    let parsed: serde_json::Value = serde_json::from_slice(&offer).map_err(|_| ())?;
    let sdp = parsed.get("sdp").and_then(|v| v.as_str()).ok_or(())?;
    // Advertise the address the browser actually used, including a forwarded
    // external port. This does not open a second signaling listener.
    let address = tokio::net::lookup_host(authority)
        .await
        .map_err(|_| ())?
        .find_map(|address| match address {
            SocketAddr::V4(_) => Some(address),
            SocketAddr::V6(v6) => v6
                .ip()
                .to_ipv4_mapped()
                .map(|ip| SocketAddr::from((ip, v6.port()))),
        })
        .ok_or(())?;
    let answer = state.rtc.offer(address, sdp).map_err(|error| {
        eprintln!("WEBNET RTC SDP: {error}");
    })?;
    send.write_all(&(answer.len() as u32).to_be_bytes())
        .await
        .map_err(|_| ())?;
    send.write_all(&answer).await.map_err(|_| ())?;
    send.finish().await.map_err(|_| ())?;
    // Finishing a QUIC stream queues FIN; closing the connection immediately
    // can discard the SDP answer before the browser acknowledges it. The
    // browser closes this setup session after its data channel opens.
    let _ = tokio::time::timeout(Duration::from_secs(15), connection.closed()).await;
    Ok(())
}

async fn datagram_session(
    state: &Shared,
    id: u32,
    connection: &wtransport::Connection,
    mut outgoing: mpsc::Receiver<Vec<u8>>,
) -> Result<(), ()> {
    let mut sequence = 0u32;
    let mut fragments = framing::Reassembler::default();
    loop {
        tokio::select! {
            packet = connection.receive_datagram() => {
                let packet = packet.map_err(|error| { eprintln!("WT datagram read error: {error}"); })?;
                if std::env::var_os("NN_BROWSER_TRACE").is_some() { eprintln!("WT fragment peer={id} bytes={} prefix={:02x?}",packet.len(),&packet[..packet.len().min(20)]); }
                if let Some(data) = fragments.receive(Instant::now(), &packet) {
                    // Datagrams may be dropped under pressure, just as on UDP.
                    if std::env::var_os("NN_BROWSER_TRACE").is_some() { eprintln!("WT packet peer={id} bytes={}",data.len()); }
                    state.incoming.lock().unwrap().push(id, data);
                }
            }
            packet = outgoing.recv() => {
                let packet = packet.ok_or(())?;
                let encoded = framing::encode(sequence, &packet).ok_or(())?;
                sequence = sequence.wrapping_add(1);
                for fragment in encoded { connection.send_datagram(fragment).map_err(|_| ())?; }
            }
        }
    }
}

async fn serial_session(
    state: &Shared,
    id: u32,
    connection: &wtransport::Connection,
    mut outgoing: mpsc::Receiver<Vec<u8>>,
) -> Result<(), ()> {
    let (mut send, mut receive) =
        tokio::time::timeout(Duration::from_secs(10), connection.accept_bi())
            .await
            .map_err(|_| ())?
            .map_err(|_| ())?;
    // Keep each read_exact future alive until it completes. Cancelling one in
    // select! when outgoing bytes arrive would lose a partially read frame.
    tokio::try_join!(
        serial_receive(state, id, &mut receive),
        serial_send(&mut outgoing, &mut send)
    )
    .map(|_| ())
}

async fn serial_receive(
    state: &Shared,
    id: u32,
    receive: &mut wtransport::RecvStream,
) -> Result<(), ()> {
    loop {
        let mut header = [0; 4];
        receive.read_exact(&mut header).await.map_err(|_| ())?;
        let size = u32::from_be_bytes(header) as usize;
        if size > framing::MAX_PACKET {
            return Err(());
        }
        let mut data = vec![0; size];
        receive.read_exact(&mut data).await.map_err(|_| ())?;
        // A serial stream must fail visibly rather than silently lose bytes.
        if !state.incoming.lock().unwrap().push(id, data) {
            return Err(());
        }
    }
}

async fn serial_send(
    outgoing: &mut mpsc::Receiver<Vec<u8>>,
    send: &mut wtransport::SendStream,
) -> Result<(), ()> {
    loop {
        let packet = outgoing.recv().await.ok_or(())?;
        send.write_all(&(packet.len() as u32).to_be_bytes())
            .await
            .map_err(|_| ())?;
        send.write_all(&packet).await.map_err(|_| ())?;
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    async fn pair(
        mode: Mode,
    ) -> (
        Arc<Engine>,
        wtransport::Endpoint<wtransport::endpoint::endpoint_side::Client>,
        wtransport::Connection,
        tokio::task::JoinHandle<()>,
    ) {
        // This is the one existing emulator listener; Engine must reuse it.
        let listener = Arc::new(tokio::net::UdpSocket::bind("127.0.0.1:0").await.unwrap());
        let address = listener.local_addr().unwrap();
        let engine = Arc::new(Engine::new(address, mode, vec![]).unwrap());
        let shared = engine.clone();
        let pump = tokio::spawn(async move {
            let mut buffer = vec![0; 65535];
            loop {
                tokio::select! {
                    packet = listener.recv_from(&mut buffer) => {
                        let (length, source) = packet.unwrap();
                        assert!(shared.feed(source, &buffer[..length]), "unclassified packet: {:02x?}", &buffer[..length.min(32)]);
                    }
                    _ = tokio::time::sleep(Duration::from_millis(1)) => {}
                }
                while let Some(packet) = shared.socket.take_outgoing() {
                    listener
                        .send_to(&packet.data, packet.address)
                        .await
                        .unwrap();
                }
            }
        });
        let config = wtransport::ClientConfig::builder()
            .with_bind_address("127.0.0.1:0".parse().unwrap())
            .with_server_certificate_hashes([wtransport::tls::Sha256Digest::new(
                engine.certificate_hash,
            )])
            .build();
        let client = wtransport::Endpoint::client(config).unwrap();
        let connection = tokio::time::timeout(
            Duration::from_secs(8),
            client.connect(format!("https://{address}{}", mode.path())),
        )
        .await
        .unwrap()
        .unwrap();
        (engine, client, connection, pump)
    }

    #[tokio::test]
    async fn real_quic_datagrams_use_the_existing_listener_and_keep_native_payloads() {
        let (engine, _client, connection, pump) = pair(Mode::Ipx).await;
        tokio::time::timeout(Duration::from_secs(3), async {
            while engine.accept().is_none() {
                tokio::time::sleep(Duration::from_millis(1)).await;
            }
        })
        .await
        .unwrap();
        let payload = vec![0x5a; 1500]; // Ethernet/IPX is larger than a QUIC DATAGRAM.
        let fragments = framing::encode(1, &payload).unwrap();
        for fragment in fragments.into_iter().rev() {
            connection.send_datagram(fragment).unwrap();
        }
        // QUIC DATAGRAM has UDP loss semantics, including during handshake
        // completion. Retry a whole game packet, as IPX registration does.
        let packet = tokio::time::timeout(Duration::from_secs(3), async {
            let mut last_send = Instant::now();
            loop {
                if let Some(packet) = engine.receive() {
                    break packet;
                }
                if last_send.elapsed() >= Duration::from_millis(50) {
                    for fragment in framing::encode(1, &payload).unwrap() {
                        connection.send_datagram(fragment).unwrap();
                    }
                    last_send = Instant::now();
                }
                tokio::time::sleep(Duration::from_millis(1)).await;
            }
        })
        .await
        .unwrap();
        assert_eq!(packet.data, payload);
        assert!(engine.send(packet.peer, &packet.data));
        let mut reassembly = framing::Reassembler::default();
        let echo = tokio::time::timeout(Duration::from_secs(3), async {
            loop {
                let fragment = connection.receive_datagram().await.unwrap();
                if let Some(data) = reassembly.receive(Instant::now(), &fragment) {
                    break data;
                }
            }
        })
        .await
        .unwrap();
        assert_eq!(echo, payload);
        connection.close(VarInt::from_u32(0), b"test complete");
        pump.abort();
    }

    #[tokio::test]
    async fn serial_reads_are_not_cancelled_when_outgoing_bytes_arrive() {
        let (engine, _client, connection, pump) = pair(Mode::Serial).await;
        let (mut send, mut receive) = connection.open_bi().await.unwrap().await.unwrap();
        let header = 4u32.to_be_bytes();
        send.write_all(&header[..2]).await.unwrap();
        let peer = tokio::time::timeout(Duration::from_secs(3), async {
            loop {
                if let Some(peer) = engine.accept() {
                    break peer;
                }
                tokio::time::sleep(Duration::from_millis(1)).await;
            }
        })
        .await
        .unwrap();
        assert!(engine.send(peer, b"reply"));
        let mut reply = [0; 9];
        tokio::time::timeout(Duration::from_secs(3), receive.read_exact(&mut reply))
            .await
            .unwrap()
            .unwrap();
        assert_eq!(&reply, b"\x00\x00\x00\x05reply");
        send.write_all(&header[2..]).await.unwrap();
        send.write_all(b"\xff\0\x01\xff").await.unwrap();
        let packet = tokio::time::timeout(Duration::from_secs(3), async {
            loop {
                if let Some(packet) = engine.receive() {
                    break packet;
                }
                tokio::time::sleep(Duration::from_millis(1)).await;
            }
        })
        .await
        .unwrap();
        assert_eq!(packet.data, b"\xff\0\x01\xff");
        connection.close(VarInt::from_u32(0), b"test complete");
        pump.abort();
    }
    #[tokio::test]
    async fn webrtc_signaling_and_data_reuse_the_quic_listener() {
        use str0m::net::{Protocol, Receive};
        use str0m::{Candidate, Event, Input, Output, Rtc};
        for mode in [Mode::Ipx, Mode::Serial] {
            let (engine, client, connection, pump) = pair(mode).await;
            let address = connection.remote_address();
            let udp = tokio::net::UdpSocket::bind("127.0.0.1:0").await.unwrap();
            let local = udp.local_addr().unwrap();
            let now = Instant::now();
            let mut rtc = Rtc::builder()
                .set_crypto_provider(Arc::new(str0m::crypto::from_feature_flags()))
                .build(now);
            rtc.add_local_candidate(Candidate::host(local, "udp").unwrap());
            let mut change = rtc.sdp_api();
            let channel = change.add_channel_with_config(str0m::channel::ChannelConfig {
                label: if mode == Mode::Serial {
                    "dosbox-serial".into()
                } else {
                    "dosbox-udp".into()
                },
                ordered: mode == Mode::Serial,
                reliability: if mode == Mode::Serial {
                    str0m::channel::Reliability::Reliable
                } else {
                    str0m::channel::Reliability::MaxRetransmits { retransmits: 0 }
                },
                ..Default::default()
            });
            let (offer, pending) = change.apply().unwrap();
            let setup = client
                .connect(format!("https://{address}/rtc"))
                .await
                .unwrap();
            let (mut send, mut receive) = setup.open_bi().await.unwrap().await.unwrap();
            let offer = serde_json::to_vec(&offer).unwrap();
            send.write_all(&(offer.len() as u32).to_be_bytes())
                .await
                .unwrap();
            send.write_all(&offer).await.unwrap();
            let mut header = [0; 4];
            tokio::time::timeout(Duration::from_secs(3), receive.read_exact(&mut header))
                .await
                .unwrap()
                .unwrap();
            let mut answer = vec![0; u32::from_be_bytes(header) as usize];
            receive.read_exact(&mut answer).await.unwrap();
            rtc.sdp_api()
                .accept_answer(pending, serde_json::from_slice(&answer).unwrap())
                .unwrap();
            let payload = vec![0xff; 1500];
            let mut buffer = vec![0; 65535];
            let mut sent = false;
            let mut fragments = framing::Reassembler::default();
            let result = tokio::time::timeout(Duration::from_secs(8), async {
                loop {
                    rtc.handle_input(Input::Timeout(Instant::now())).unwrap();
                    loop {
                        match rtc.poll_output().unwrap() {
                            Output::Timeout(_) => break,
                            Output::Transmit(packet) => {
                                udp.send_to(&packet.contents, packet.destination)
                                    .await
                                    .unwrap();
                            }
                            Output::Event(Event::ChannelOpen(_, _)) if !sent => {
                                sent = true;
                                setup.close(VarInt::from_u32(0), b"signaling no longer needed");
                                let packets = if mode == Mode::Serial {
                                    vec![payload.clone()]
                                } else {
                                    framing::encode(1, &payload).unwrap()
                                };
                                for data in packets {
                                    assert!(
                                        rtc.channel(channel).unwrap().write(true, &data).unwrap()
                                    );
                                }
                            }
                            Output::Event(Event::ChannelData(packet)) => {
                                if mode == Mode::Serial {
                                    return packet.data;
                                }
                                if let Some(data) = fragments.receive(Instant::now(), &packet.data)
                                {
                                    return data;
                                }
                            }
                            _ => {}
                        }
                    }
                    while let Ok((size, source)) = udp.try_recv_from(&mut buffer) {
                        let contents = buffer[..size].try_into().unwrap();
                        rtc.handle_input(Input::Receive(
                            Instant::now(),
                            Receive {
                                proto: Protocol::Udp,
                                source,
                                destination: local,
                                contents,
                            },
                        ))
                        .unwrap();
                    }
                    while let Some(packet) = engine.receive() {
                        assert!(engine.send(packet.peer, &packet.data));
                    }
                    tokio::time::sleep(Duration::from_millis(1)).await;
                }
            })
            .await
            .expect("ICE/DTLS/SCTP did not complete on the shared port");
            assert_eq!(result, payload);
            setup.close(VarInt::from_u32(0), b"done");
            connection.close(VarInt::from_u32(0), b"done");
            pump.abort();
        }
    }
    #[tokio::test]
    async fn native_client_full_ice_all_modes_use_the_original_udp_socket() {
        use str0m::net::{Protocol, Receive};
        use str0m::{Candidate, Event, Input, Output, Rtc};
        for mode in [Mode::Ipx, Mode::Streamnet, Mode::Rollback, Mode::Serial] {
            let listener = Arc::new(tokio::net::UdpSocket::bind("127.0.0.1:0").await.unwrap());
            let address = listener.local_addr().unwrap();
            let engine = Arc::new(Engine::new_client(address, mode).unwrap());
            let shared = engine.clone();
            let pump = tokio::spawn(async move {
                let mut data = vec![0; 65535];
                loop {
                    tokio::select! {p=listener.recv_from(&mut data)=>{let(n,from)=p.unwrap();assert!(shared.feed(from,&data[..n]));},_=tokio::time::sleep(Duration::from_millis(1))=>{}}
                    while let Some(p) = shared.socket.take_outgoing() {
                        listener.send_to(&p.data, p.address).await.unwrap();
                    }
                }
            });
            let udp = tokio::net::UdpSocket::bind("127.0.0.1:0").await.unwrap();
            let local = udp.local_addr().unwrap();
            let now = Instant::now();
            let mut rtc = Rtc::builder()
                .set_crypto_provider(Arc::new(str0m::crypto::from_feature_flags()))
                .build(now);
            rtc.add_local_candidate(Candidate::host(local, "udp").unwrap());
            let mut change = rtc.sdp_api();
            let channel = change.add_channel_with_config(str0m::channel::ChannelConfig {
                label: if mode == Mode::Serial {
                    "dosbox-serial".into()
                } else {
                    "dosbox-udp".into()
                },
                ordered: mode == Mode::Serial,
                reliability: if mode == Mode::Serial {
                    str0m::channel::Reliability::Reliable
                } else {
                    str0m::channel::Reliability::MaxRetransmits { retransmits: 0 }
                },
                ..Default::default()
            });
            let (offer, pending) = change.apply().unwrap();
            let offer = serde_json::to_value(&offer).unwrap();
            let answer = engine
                .answer_offer(address, offer["sdp"].as_str().unwrap())
                .unwrap();
            rtc.sdp_api()
                .accept_answer(pending, serde_json::from_slice(&answer).unwrap())
                .unwrap();
            let payload = vec![0xff; 1500];
            let mut buffer = vec![0; 65535];
            let mut sent = false;
            let mut fragments = framing::Reassembler::default();
            let result = tokio::time::timeout(Duration::from_secs(8), async {
                loop {
                    rtc.handle_input(Input::Timeout(Instant::now())).unwrap();
                    loop {
                        match rtc.poll_output().unwrap() {
                            Output::Timeout(_) => break,
                            Output::Transmit(packet) => {
                                udp.send_to(&packet.contents, packet.destination)
                                    .await
                                    .unwrap();
                            }
                            Output::Event(Event::ChannelOpen(_, _)) if !sent => {
                                sent = true;
                                let packets = if mode == Mode::Serial {
                                    vec![payload.clone()]
                                } else {
                                    framing::encode(1, &payload).unwrap()
                                };
                                for data in packets {
                                    assert!(
                                        rtc.channel(channel).unwrap().write(true, &data).unwrap()
                                    );
                                }
                            }
                            Output::Event(Event::ChannelData(packet)) => {
                                if mode == Mode::Serial {
                                    return packet.data;
                                }
                                if let Some(data) = fragments.receive(Instant::now(), &packet.data)
                                {
                                    return data;
                                }
                            }
                            _ => {}
                        }
                    }
                    while let Ok((size, source)) = udp.try_recv_from(&mut buffer) {
                        let contents = buffer[..size].try_into().unwrap();
                        rtc.handle_input(Input::Receive(
                            Instant::now(),
                            Receive {
                                proto: Protocol::Udp,
                                source,
                                destination: local,
                                contents,
                            },
                        ))
                        .unwrap();
                    }
                    while let Some(packet) = engine.receive() {
                        assert!(engine.send(packet.peer, &packet.data));
                    }
                    tokio::time::sleep(Duration::from_millis(1)).await;
                }
            })
            .await
            .expect("ICE/DTLS/SCTP did not complete on the shared port");
            assert_eq!(result, payload);
            pump.abort();
        }
    }
    #[tokio::test]
    async fn emulator_signaling_and_stun_share_the_game_port_with_native_clients() {
        use crate::signaling::{read, write};
        let (engine, web, game, pump) = pair(Mode::Ipx).await;
        let address = game.remote_address();
        let control = web
            .connect(format!("https://{address}/signal"))
            .await
            .unwrap();
        let (mut send, mut receive) = control.open_bi().await.unwrap().await.unwrap();
        write(&mut send,&serde_json::json!({"op":"host","runtime":"wasm","mode":"ipx","room":"room","hostToken":"a".repeat(64),"joinToken":"b".repeat(64)})).await.unwrap();
        assert_eq!(read(&mut receive).await.unwrap()["op"], "ready");
        let udp = Arc::new(tokio::net::UdpSocket::bind("127.0.0.1:0").await.unwrap());
        let local = udp.local_addr().unwrap();
        let guest = Arc::new(Engine::new_client(local, Mode::Ipx).unwrap());
        let shared = guest.clone();
        let guest_pump = tokio::spawn(async move {
            let mut b = vec![0; 65535];
            loop {
                tokio::select! {p=udp.recv_from(&mut b)=>{let(n,from)=p.unwrap();assert!(shared.feed(from,&b[..n]));},_=tokio::time::sleep(Duration::from_millis(1))=>{}}
                while let Some(p) = shared.socket.take_outgoing() {
                    udp.send_to(&p.data, p.address).await.unwrap();
                }
            }
        });
        guest.start_signaling(serde_json::json!({"url":format!("https://{address}"),"fingerprint":engine.certificate_hash.iter().map(|b|format!("{b:02x}")).collect::<String>(),"room":"room","token":"b".repeat(64)}));
        let joined = tokio::time::timeout(Duration::from_secs(8), read(&mut receive))
            .await
            .unwrap()
            .unwrap();
        assert_eq!(
            joined["nativeAddress"],
            local.to_string(),
            "native signaling opened an extra UDP socket"
        );
        let mut rtc = str0m::Rtc::builder()
            .set_crypto_provider(Arc::new(str0m::crypto::from_feature_flags()))
            .build(Instant::now());
        rtc.add_local_candidate(
            str0m::Candidate::host("127.0.0.1:12345".parse().unwrap(), "udp").unwrap(),
        );
        let mut changes = rtc.sdp_api();
        changes.add_channel("dosbox-udp".into());
        let (offer, _) = changes.apply().unwrap();
        write(
            &mut send,
            &serde_json::json!({"op":"offer","peer":joined["peer"],"description":offer}),
        )
        .await
        .unwrap();
        let answer = tokio::time::timeout(Duration::from_secs(8), read(&mut receive))
            .await
            .unwrap()
            .unwrap();
        assert_eq!(answer["description"]["type"], "answer");
        let discovery = tokio::net::UdpSocket::bind("127.0.0.1:0").await.unwrap();
        let mut request = vec![0; 20];
        request[1] = 1;
        request[4..8].copy_from_slice(&0x2112a442u32.to_be_bytes());
        discovery.send_to(&request, address).await.unwrap();
        let mut reply = [0; 64];
        let (n, _) = tokio::time::timeout(Duration::from_secs(2), discovery.recv_from(&mut reply))
            .await
            .unwrap()
            .unwrap();
        assert_eq!(n, 32);
        assert!(!engine.feed(local, b"NNRPlegacy game data"));
        control.close(VarInt::from_u32(0), b"done");
        game.close(VarInt::from_u32(0), b"done");
        guest_pump.abort();
        pump.abort();
    }
}
