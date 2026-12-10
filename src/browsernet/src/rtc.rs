//! ICE-lite / DTLS / SCTP on the same UDP listener used by QUIC and native peers.
//! SDP is exchanged on a WebTransport stream on that port, never on a new HTTP
//! or WebSocket listener. WebRTC remains alive after the setup session closes.
use crate::{
    framing,
    socket::SamePortSocket,
    transport::{Mode, Packet, Packets},
};
use std::collections::BTreeMap;
use std::net::SocketAddr;
use std::sync::atomic::{AtomicBool, AtomicU32, Ordering};
use std::sync::{Arc, Mutex};
use std::time::{Duration, Instant};
use str0m::change::SdpOffer;
use str0m::channel::ChannelId;
use str0m::net::{Protocol, Receive};
use str0m::{Candidate, Event, Input, Output, Rtc};

struct Peer {
    rtc: Rtc,
    channel: Option<ChannelId>,
    destination: SocketAddr,
    remote: Option<SocketAddr>,
    accepted: bool,
    fragments: framing::Reassembler,
    sequence: u32,
    deadline: Instant,
    created: Instant,
}

pub struct Hub {
    socket: Arc<SamePortSocket>,
    mode: Mode,
    next_id: Arc<AtomicU32>,
    crypto: Arc<str0m::crypto::CryptoProvider>,
    peers: Mutex<BTreeMap<u32, Peer>>,
    incoming: Mutex<Packets>,
    closed: AtomicBool,
}

impl Hub {
    pub fn new(socket: Arc<SamePortSocket>, mode: Mode, next_id: Arc<AtomicU32>) -> Arc<Self> {
        let hub = Arc::new(Self {
            socket,
            mode,
            next_id,
            crypto: Arc::new(str0m::crypto::from_feature_flags()),
            peers: Mutex::default(),
            incoming: Mutex::default(),
            closed: AtomicBool::new(false),
        });
        let weak = Arc::downgrade(&hub);
        tokio::spawn(async move {
            loop {
                tokio::time::sleep(Duration::from_millis(2)).await;
                let Some(hub) = weak.upgrade() else {
                    break;
                };
                if hub.closed.load(Ordering::Acquire) {
                    break;
                }
                hub.tick();
            }
        });
        hub
    }

    pub fn offer(&self, address: SocketAddr, sdp: &str) -> Result<Vec<u8>, String> {
        self.offer_with_role(address, sdp, true)
    }

    pub fn offer_with_role(
        &self,
        address: SocketAddr,
        sdp: &str,
        ice_lite: bool,
    ) -> Result<Vec<u8>, String> {
        if sdp.len() > 65536
            || !sdp.lines().any(|l| l.starts_with("m=application "))
            || sdp
                .lines()
                .any(|l| l.starts_with("m=audio ") || l.starts_with("m=video "))
        {
            return Err("a data-channel SDP offer is required".into());
        }
        let mut peers = self.peers.lock().unwrap();
        if peers.len() >= 64 || self.closed.load(Ordering::Acquire) {
            return Err("listener busy".into());
        }
        let offer = SdpOffer::from_sdp_string(sdp).map_err(|e| e.to_string())?;
        let now = Instant::now();
        let mut rtc = Rtc::builder()
            .set_crypto_provider(self.crypto.clone())
            .set_ice_lite(ice_lite)
            .build(now);
        rtc.add_local_candidate(Candidate::host(address, "udp").map_err(|e| e.to_string())?);
        let answer = rtc
            .sdp_api()
            .accept_offer(offer)
            .map_err(|e| e.to_string())?;
        let answer = serde_json::to_vec(&answer).map_err(|e| e.to_string())?;
        if std::env::var_os("NN_BROWSER_TRACE").is_some() {
            eprintln!("RTC answer {}", String::from_utf8_lossy(&answer));
        }
        let id = self
            .next_id
            .fetch_update(Ordering::AcqRel, Ordering::Acquire, |id| {
                (id < 0x0ffffffe).then_some(id + 1)
            })
            .map_err(|_| "peer ID exhausted")?;
        peers.insert(
            id,
            Peer {
                rtc,
                channel: None,
                destination: address,
                remote: None,
                accepted: false,
                fragments: framing::Reassembler::default(),
                sequence: 0,
                deadline: now,
                created: now,
            },
        );
        Ok(answer)
    }

    pub fn feed(&self, source: SocketAddr, packet: &[u8]) {
        let mut peers = self.peers.lock().unwrap();
        let now = Instant::now();
        for (&id, peer) in peers.iter_mut() {
            let Ok(contents) = packet.try_into() else {
                return;
            };
            let input = Input::Receive(
                now,
                Receive {
                    proto: Protocol::Udp,
                    source,
                    destination: peer.destination,
                    contents,
                },
            );
            if peer.rtc.accepts(&input) {
                peer.remote = Some(source);
                if let Err(error) = peer.rtc.handle_input(input) {
                    eprintln!("RTC input error: {error}");
                    peer.rtc.disconnect();
                }
                self.drain(id, peer);
                break;
            }
        }
        peers.retain(|_, peer| peer.rtc.is_alive());
    }

    fn tick(&self) {
        let now = Instant::now();
        let mut peers = self.peers.lock().unwrap();
        for (&id, peer) in peers.iter_mut() {
            if peer.channel.is_none()
                && now.saturating_duration_since(peer.created) > Duration::from_secs(180)
            {
                peer.rtc.disconnect();
                continue;
            }
            if now >= peer.deadline {
                if peer.rtc.handle_input(Input::Timeout(now)).is_err() {
                    peer.rtc.disconnect();
                }
                self.drain(id, peer);
            }
        }
        peers.retain(|_, peer| peer.rtc.is_alive());
    }

    fn drain(&self, id: u32, peer: &mut Peer) {
        for _ in 0..1024 {
            match peer.rtc.poll_output() {
                Ok(Output::Timeout(deadline)) => {
                    peer.deadline = deadline;
                    return;
                }
                Ok(Output::Transmit(packet)) => {
                    self.socket.send_wire(packet.destination, &packet.contents);
                }
                Ok(Output::Event(Event::ChannelOpen(channel, label))) => {
                    let expected = if self.mode == Mode::Serial {
                        "dosbox-serial"
                    } else {
                        "dosbox-udp"
                    };
                    if label != expected || peer.channel.is_some() {
                        peer.rtc.disconnect();
                        return;
                    }
                    if self.mode == Mode::Serial
                        && !peer.rtc.channel(channel).is_some_and(|c| {
                            c.config().is_some_and(|config| {
                                config.ordered
                                    && config.reliability == str0m::channel::Reliability::Reliable
                            })
                        })
                    {
                        peer.rtc.disconnect();
                        return;
                    }
                    peer.channel = Some(channel);
                }
                Ok(Output::Event(Event::ChannelData(packet))) => {
                    if !packet.binary || Some(packet.id) != peer.channel {
                        continue;
                    }
                    if self.mode == Mode::Serial {
                        if packet.data.len() > framing::MAX_PACKET
                            || !self.incoming.lock().unwrap().push(id, packet.data)
                        {
                            peer.rtc.disconnect();
                            return;
                        }
                    } else if let Some(data) = peer.fragments.receive(Instant::now(), &packet.data)
                    {
                        self.incoming.lock().unwrap().push(id, data);
                    }
                }
                Ok(Output::Event(Event::ChannelClose(_))) => {
                    peer.rtc.disconnect();
                    return;
                }
                Ok(Output::Event(event)) => {
                    if std::env::var_os("NN_BROWSER_TRACE").is_some() {
                        eprintln!("RTC event {event:?}");
                    }
                }
                Err(error) => {
                    eprintln!("RTC output error: {error}");
                    peer.rtc.disconnect();
                    return;
                }
            }
        }
        // Continue a large output burst on the next timer turn.
        peer.deadline = Instant::now();
    }

    pub fn peer_address(&self, id: u32) -> Option<SocketAddr> {
        self.peers.lock().unwrap().get(&id).and_then(|p| p.remote)
    }
    pub fn receive(&self) -> Option<Packet> {
        self.incoming.lock().unwrap().pop()
    }
    pub fn alive(&self, id: u32) -> bool {
        self.peers
            .lock()
            .unwrap()
            .get(&id)
            .is_some_and(|p| p.channel.is_some() && p.rtc.is_alive())
    }
    pub fn accept(&self) -> Option<u32> {
        let mut peers = self.peers.lock().unwrap();
        let (&id, peer) = peers
            .iter_mut()
            .find(|(_, p)| !p.accepted && p.channel.is_some())?;
        peer.accepted = true;
        Some(id)
    }
    pub fn disconnect(&self, id: u32) {
        if let Some(mut peer) = self.peers.lock().unwrap().remove(&id) {
            peer.rtc.disconnect();
        }
    }
    pub fn close(&self) {
        self.closed.store(true, Ordering::Release);
        self.peers.lock().unwrap().clear();
    }
    pub fn send(&self, id: u32, data: &[u8]) -> bool {
        let mut peers = self.peers.lock().unwrap();
        let Some(peer) = peers.get_mut(&id) else {
            return false;
        };
        let Some(channel) = peer.channel else {
            return false;
        };
        let success = if self.mode == Mode::Serial {
            peer.rtc
                .channel(channel)
                .is_some_and(|mut c| c.write(true, data).unwrap_or(false))
        } else {
            let Some(fragments) = framing::encode(peer.sequence, data) else {
                return false;
            };
            peer.sequence = peer.sequence.wrapping_add(1);
            fragments.into_iter().all(|fragment| {
                peer.rtc
                    .channel(channel)
                    .is_some_and(|mut c| c.write(true, &fragment).unwrap_or(false))
            })
        };
        self.drain(id, peer);
        success
    }
}
