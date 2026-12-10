//! Setup-only signaling. H3/WebTransport, native QUIC and STUN share one UDP
//! socket. This service never accepts or forwards game packets.
use crate::socket::SamePortSocket;
use quinn::crypto::rustls::{HandshakeData, QuicClientConfig};
use quinn::rustls;
use serde_json::{Value, json};
use std::{
    collections::BTreeMap,
    net::SocketAddr,
    sync::{Arc, Mutex},
    time::Duration,
};
use tokio::{
    io::{AsyncRead, AsyncReadExt, AsyncWrite, AsyncWriteExt},
    sync::mpsc,
};
use wtransport::{Identity, ServerConfig};
pub const ALPN: &[u8] = b"dosbox-signal-v1";
const MAX_RECORD: usize = 65536;
type Tx = mpsc::Sender<Value>;
struct Peer {
    tx: Tx,
    address: SocketAddr,
}
struct Room {
    host: u64,
    host_tx: Tx,
    _host_token: String,
    native: bool,
    address: SocketAddr,
    join_token: String,
    mode: String,
    peers: BTreeMap<u64, Peer>,
}
#[derive(Default)]
pub struct Hub {
    rooms: BTreeMap<String, Room>,
    next: u64,
}
#[derive(Clone)]
struct Member {
    room: String,
    id: u64,
    host: bool,
}
fn field<'a>(v: &'a Value, key: &str, max: usize) -> Result<&'a str, String> {
    v.get(key)
        .and_then(Value::as_str)
        .filter(|s| !s.is_empty() && s.len() <= max)
        .ok_or_else(|| format!("invalid {key}"))
}
fn token(v: &Value, key: &str) -> Result<String, String> {
    let t = field(v, key, 64)?;
    if t.len() != 64 || !t.bytes().all(|b| b.is_ascii_hexdigit()) {
        return Err(format!("invalid {key}"));
    }
    Ok(t.into())
}
fn put(tx: &Tx, value: Value) -> Result<(), String> {
    tx.try_send(value)
        .map_err(|_| "signaling queue full or closed".into())
}
impl Hub {
    fn join(&mut self, v: &Value, tx: Tx, address: SocketAddr) -> Result<Member, String> {
        let room = field(v, "room", 64)?.to_owned();
        if !room
            .bytes()
            .all(|b| b.is_ascii_alphanumeric() || b == b'-' || b == b'_')
        {
            return Err("invalid room".into());
        }
        self.next = self.next.checked_add(1).ok_or("session IDs exhausted")?;
        let id = self.next;
        if v.get("op").and_then(Value::as_str) == Some("host") {
            let mode = field(v, "mode", 16)?.to_owned();
            if !["ipx", "inputnet", "streamnet", "rollback", "serial"].contains(&mode.as_str()) {
                return Err("invalid mode".into());
            }
            let host_token = token(v, "hostToken")?;
            let join_token = token(v, "joinToken")?;
            if host_token == join_token {
                return Err("host and join capabilities must differ".into());
            }
            if self.rooms.contains_key(&room) || self.rooms.len() >= 128 {
                return Err("room exists or service is full".into());
            }
            self.rooms.insert(
                room.clone(),
                Room {
                    host: id,
                    host_tx: tx.clone(),
                    _host_token: host_token,
                    native: v.get("runtime").and_then(Value::as_str) == Some("native"),
                    address,
                    join_token,
                    mode,
                    peers: BTreeMap::new(),
                },
            );
            put(
                &tx,
                json!({"op":"ready","room":room,"nativeAddress":address.to_string()}),
            )?;
            Ok(Member {
                room,
                id,
                host: true,
            })
        } else if v.get("op").and_then(Value::as_str) == Some("join") {
            let secret = token(v, "token")?;
            let r = self.rooms.get_mut(&room).ok_or("room unavailable")?;
            if secret != r.join_token
                || r.peers.len() >= 64
                || (r.mode == "serial" && !r.peers.is_empty())
            {
                return Err("room unavailable or full".into());
            }
            put(
                &r.host_tx,
                json!({"op":"join","peer":id,"nativeAddress":address.to_string(),"mode":r.mode,"runtime":v.get("runtime").unwrap_or(&Value::Null)}),
            )?;
            put(
                &tx,
                json!({"op":"joined","peer":id,"mode":r.mode,"hostRuntime":if r.native {"native"}else{"wasm"},"nativeAddress":address.to_string()}),
            )?;
            r.peers.insert(id, Peer { tx, address });
            Ok(Member {
                room,
                id,
                host: false,
            })
        } else {
            Err("host or join registration required".into())
        }
    }
    fn message(&mut self, member: &Member, v: Value) -> Result<(), String> {
        let r = self.rooms.get_mut(&member.room).ok_or("room closed")?;
        match v.get("op").and_then(Value::as_str) {
            Some("ping") => Ok(()),
            Some("offer") if member.host && r.host == member.id && !r.native => {
                let id = v
                    .get("peer")
                    .and_then(Value::as_u64)
                    .ok_or("invalid peer")?;
                let p = r.peers.get(&id).ok_or("unknown peer")?;
                let description = description(&v, "offer")?;
                put(
                    &p.tx,
                    json!({"op":"offer","peer":id,"virtualPeer":v.get("virtualPeer"),"mode":r.mode,"nativeAddress":p.address.to_string(),"description":description}),
                )
            }
            Some("offer") if !member.host && r.native => {
                if !r.peers.contains_key(&member.id) {
                    return Err("unknown peer".into());
                }
                let description = description(&v, "offer")?;
                put(
                    &r.host_tx,
                    json!({"op":"offer","peer":member.id,"mode":r.mode,"nativeAddress":r.address.to_string(),"description":description}),
                )
            }
            Some("answer") if member.host && r.host == member.id && r.native => {
                let id = v
                    .get("peer")
                    .and_then(Value::as_u64)
                    .ok_or("invalid peer")?;
                let p = r.peers.get(&id).ok_or("unknown peer")?;
                let description = description(&v, "answer")?;
                put(
                    &p.tx,
                    json!({"op":"answer","peer":id,"description":description}),
                )
            }
            Some("answer") if !member.host && !r.native => {
                if !r.peers.contains_key(&member.id) {
                    return Err("unknown peer".into());
                }
                let description = description(&v, "answer")?;
                put(
                    &r.host_tx,
                    json!({"op":"answer","peer":member.id,"description":description}),
                )
            }
            _ => Err("invalid signaling operation".into()),
        }
    }
    fn leave(&mut self, m: &Member) {
        if m.host {
            if self.rooms.get(&m.room).is_some_and(|r| r.host == m.id) {
                self.rooms.remove(&m.room);
            }
        } else if let Some(r) = self.rooms.get_mut(&m.room) {
            r.peers.remove(&m.id);
        }
    }
}
fn description(v: &Value, kind: &str) -> Result<Value, String> {
    let d = v.get("description").ok_or("missing description")?;
    if d.get("type").and_then(Value::as_str) != Some(kind) {
        return Err("wrong SDP type".into());
    }
    let sdp = field(d, "sdp", 60000)?;
    if !sdp.lines().any(|l| l.starts_with("m=application "))
        || sdp
            .lines()
            .any(|l| l.starts_with("m=audio ") || l.starts_with("m=video "))
    {
        return Err("data-channel SDP required".into());
    }
    Ok(json!({"type":kind,"sdp":sdp}))
}
pub async fn read<R: AsyncRead + Unpin>(r: &mut R) -> Result<Value, String> {
    let mut h = [0; 4];
    r.read_exact(&mut h).await.map_err(|_| "signaling closed")?;
    let n = u32::from_be_bytes(h) as usize;
    if n == 0 || n > MAX_RECORD {
        return Err("invalid signaling length".into());
    }
    let mut b = vec![0; n];
    r.read_exact(&mut b)
        .await
        .map_err(|_| "truncated signaling record")?;
    serde_json::from_slice(&b).map_err(|_| "invalid signaling JSON".into())
}
pub async fn write<W: AsyncWrite + Unpin>(w: &mut W, value: &Value) -> Result<(), String> {
    let b = serde_json::to_vec(value).map_err(|_| "invalid signaling JSON")?;
    if b.len() > MAX_RECORD {
        return Err("signaling record too large".into());
    }
    w.write_all(&(b.len() as u32).to_be_bytes())
        .await
        .map_err(|_| "signaling closed")?;
    w.write_all(&b).await.map_err(|_| "signaling closed".into())
}
pub(crate) async fn session<R: AsyncRead + Unpin, W: AsyncWrite + Unpin>(
    hub: Arc<Mutex<Hub>>,
    mut receive: R,
    mut send: W,
    address: SocketAddr,
) -> Result<(), String> {
    let first = tokio::time::timeout(Duration::from_secs(10), read(&mut receive))
        .await
        .map_err(|_| "registration timed out")??;
    let (tx, mut rx) = mpsc::channel(32);
    let joined = { hub.lock().unwrap().join(&first, tx, address) };
    let member = match joined {
        Ok(m) => m,
        Err(e) => {
            write(&mut send, &json!({"op":"error","message":e})).await?;
            return Err(e);
        }
    };
    let result = tokio::try_join!(
        async {
            loop {
                let v = tokio::time::timeout(Duration::from_secs(45), read(&mut receive))
                    .await
                    .map_err(|_| "signaling lease expired")??;
                hub.lock().unwrap().message(&member, v)?;
            }
            #[allow(unreachable_code)]
            Ok::<(), String>(())
        },
        async {
            while let Some(v) = rx.recv().await {
                write(&mut send, &v).await?;
            }
            Ok::<(), String>(())
        }
    );
    hub.lock().unwrap().leave(&member);
    result.map(|_| ())
}
/// RFC 5389 Binding; no allocation, forwarding or TURN ports.
pub fn stun(packet: &[u8], source: SocketAddr) -> Option<Vec<u8>> {
    if packet.len() < 20
        || packet[0..2] != [0, 1]
        || packet[4..8] != [0x21, 0x12, 0xa4, 0x42]
        || u16::from_be_bytes([packet[2], packet[3]]) as usize + 20 != packet.len()
    {
        return None;
    }
    let mut offset = 20;
    while offset < packet.len() {
        if offset + 4 > packet.len() {
            return None;
        }
        let kind = u16::from_be_bytes([packet[offset], packet[offset + 1]]);
        let size = u16::from_be_bytes([packet[offset + 2], packet[offset + 3]]) as usize;
        if [0x0006, 0x0008, 0x0024, 0x8029, 0x802a].contains(&kind) {
            return None;
        }
        offset = offset.checked_add(4 + ((size + 3) & !3))?;
        if offset > packet.len() {
            return None;
        }
    }
    let SocketAddr::V4(a) = source else {
        return None;
    };
    let mut b = vec![0u8; 32];
    b[..2].copy_from_slice(&[1, 1]);
    b[2..4].copy_from_slice(&12u16.to_be_bytes());
    b[4..20].copy_from_slice(&packet[4..20]);
    b[20..24].copy_from_slice(&[0, 0x20, 0, 8]);
    b[25] = 1;
    b[26..28].copy_from_slice(&(a.port() ^ 0x2112).to_be_bytes());
    b[28..32].copy_from_slice(&(u32::from(*a.ip()) ^ 0x2112a442).to_be_bytes());
    Some(b)
}
pub struct Server {
    pub address: SocketAddr,
    pub fingerprint: String,
    task: tokio::task::JoinHandle<()>,
    endpoint: quinn::Endpoint,
    accepting: tokio::task::AbortHandle,
}
impl Drop for Server {
    fn drop(&mut self) {
        self.endpoint.close(0u32.into(), b"server stopped");
        self.accepting.abort();
        self.task.abort();
    }
}
/// Shared TLS configuration for the emulator's existing UDP port or the helper.
pub(crate) fn server_config(identity: Identity, port: u16) -> Result<ServerConfig, String> {
    let certificates = identity
        .certificate_chain()
        .as_slice()
        .iter()
        .map(|c| rustls::pki_types::CertificateDer::from(c.der().to_vec()))
        .collect();
    let key = rustls::pki_types::PrivateKeyDer::Pkcs8(rustls::pki_types::PrivatePkcs8KeyDer::from(
        identity.private_key().secret_der().to_vec(),
    ));
    let mut tls = rustls::ServerConfig::builder_with_provider(Arc::new(
        rustls::crypto::ring::default_provider(),
    ))
    .with_protocol_versions(&[&rustls::version::TLS13])
    .map_err(|e| e.to_string())?
    .with_no_client_auth()
    .with_single_cert(certificates, key)
    .map_err(|e| e.to_string())?;
    tls.alpn_protocols = vec![b"h3".to_vec(), ALPN.to_vec()];
    let config = ServerConfig::builder()
        .with_bind_default(port)
        .with_custom_tls(tls)
        .keep_alive_interval(Some(Duration::from_secs(3)))
        .build();
    Ok(config)
}
pub async fn serve(address: SocketAddr, origins: Vec<String>) -> Result<Server, String> {
    let udp = Arc::new(
        tokio::net::UdpSocket::bind(address)
            .await
            .map_err(|e| e.to_string())?,
    );
    let address = udp.local_addr().map_err(|e| e.to_string())?;
    let identity =
        Identity::self_signed(["localhost", "dosbox.local"]).map_err(|e| e.to_string())?;
    let fingerprint = identity.certificate_chain().as_slice()[0]
        .hash()
        .to_string()
        .replace(':', "")
        .to_lowercase();
    let config = server_config(identity, address.port())?;
    let wire = Arc::new(SamePortSocket::new(address));
    let endpoint = quinn::Endpoint::new_with_abstract_socket(
        config.quic_endpoint_config().clone(),
        Some(config.quic_config().clone()),
        wire.clone(),
        Arc::new(quinn::TokioRuntime),
    )
    .map_err(|e| e.to_string())?;
    let hub = Arc::new(Mutex::new(Hub::default()));
    let accept = endpoint.clone();
    let pending = Arc::new(tokio::sync::Semaphore::new(128));
    let accepting = tokio::spawn(async move {
        while let Some(incoming) = accept.accept().await {
            let Ok(permit) = pending.clone().try_acquire_owned() else {
                incoming.refuse();
                continue;
            };
            let hub = hub.clone();
            let origins = origins.clone();
            tokio::spawn(async move {
                let _permit = permit;
                let result = async {
                    let mut connecting = incoming.accept().map_err(|e| e.to_string())?;
                    let native = {
                        let data = tokio::time::timeout(
                            Duration::from_secs(10),
                            connecting.handshake_data(),
                        )
                        .await
                        .map_err(|_| "TLS timed out")?
                        .map_err(|e| e.to_string())?;
                        data.downcast_ref::<HandshakeData>()
                            .and_then(|d| d.protocol.as_deref())
                            == Some(ALPN)
                    };
                    if native {
                        let c = connecting.await.map_err(|e| e.to_string())?;
                        let address = c.remote_address();
                        let (send, recv) =
                            tokio::time::timeout(Duration::from_secs(10), c.accept_bi())
                                .await
                                .map_err(|_| "stream timed out")?
                                .map_err(|e| e.to_string())?;
                        let result = session(hub, recv, send, address).await;
                        c.close(0u32.into(), b"signaling ended");
                        result
                    } else {
                        let request =
                            wtransport::endpoint::IncomingSessionFuture::with_quic_connecting(
                                connecting,
                            )
                            .await
                            .map_err(|e| e.to_string())?;
                        if request.path() != "/signal" {
                            request.not_found().await;
                            return Err("wrong path".into());
                        }
                        if !origins.is_empty()
                            && !request
                                .origin()
                                .is_some_and(|o| origins.iter().any(|v| v == o))
                        {
                            request.forbidden().await;
                            return Err("origin denied".into());
                        }
                        let c = request.accept().await.map_err(|e| e.to_string())?;
                        let address = c.remote_address();
                        let (send, recv) =
                            tokio::time::timeout(Duration::from_secs(10), c.accept_bi())
                                .await
                                .map_err(|_| "stream timed out")?
                                .map_err(|e| e.to_string())?;
                        let result = session(hub, recv, send, address).await;
                        c.close(0u32.into(), b"signaling ended");
                        result
                    }
                }
                .await;
                if let Err(e) = result {
                    eprintln!("Signaling: {e}");
                }
            });
        }
    });
    let accepting_abort = accepting.abort_handle();
    let close_endpoint = endpoint.clone();
    let task = tokio::spawn(async move {
        let mut data = vec![0; 65535];
        let mut timer = tokio::time::interval(Duration::from_millis(1));
        loop {
            tokio::select! {received=udp.recv_from(&mut data)=>{let Ok((n,from))=received else{break};if let Some(reply)=stun(&data[..n],from){let _=udp.send_to(&reply,from).await;}else{wire.feed(from,&data[..n]);}},_=timer.tick()=>{}}
            for _ in 0..256 {
                let Some(p) = wire.take_outgoing() else { break };
                let _ = udp.send_to(&p.data, p.address).await;
            }
        }
        accepting.abort();
        drop(endpoint);
    });
    Ok(Server {
        address,
        fingerprint,
        task,
        endpoint: close_endpoint,
        accepting: accepting_abort,
    })
}
#[derive(Debug)]
struct Pin([u8; 32]);
impl rustls::client::danger::ServerCertVerifier for Pin {
    fn verify_server_cert(
        &self,
        end: &rustls::pki_types::CertificateDer<'_>,
        _: &[rustls::pki_types::CertificateDer<'_>],
        _: &rustls::pki_types::ServerName<'_>,
        _: &[u8],
        _: rustls::pki_types::UnixTime,
    ) -> Result<rustls::client::danger::ServerCertVerified, rustls::Error> {
        let c = wtransport::tls::Certificate::from_der(end.to_vec())
            .map_err(|_| rustls::Error::General("invalid certificate".into()))?;
        if *c.hash().as_ref() != self.0 {
            return Err(rustls::Error::General(
                "certificate fingerprint differs".into(),
            ));
        }
        Ok(rustls::client::danger::ServerCertVerified::assertion())
    }
    fn verify_tls12_signature(
        &self,
        m: &[u8],
        c: &rustls::pki_types::CertificateDer<'_>,
        s: &rustls::DigitallySignedStruct,
    ) -> Result<rustls::client::danger::HandshakeSignatureValid, rustls::Error> {
        rustls::crypto::verify_tls12_signature(
            m,
            c,
            s,
            &rustls::crypto::ring::default_provider().signature_verification_algorithms,
        )
    }
    fn verify_tls13_signature(
        &self,
        m: &[u8],
        c: &rustls::pki_types::CertificateDer<'_>,
        s: &rustls::DigitallySignedStruct,
    ) -> Result<rustls::client::danger::HandshakeSignatureValid, rustls::Error> {
        rustls::crypto::verify_tls13_signature(
            m,
            c,
            s,
            &rustls::crypto::ring::default_provider().signature_verification_algorithms,
        )
    }
    fn supported_verify_schemes(&self) -> Vec<rustls::SignatureScheme> {
        rustls::crypto::ring::default_provider()
            .signature_verification_algorithms
            .supported_schemes()
    }
}
pub fn pinned_client(hash: &str) -> Result<quinn::ClientConfig, String> {
    if hash.len() != 64 || !hash.is_ascii() {
        return Err("invalid certificate fingerprint".into());
    }
    let mut pin = [0; 32];
    for (i, b) in pin.iter_mut().enumerate() {
        *b = u8::from_str_radix(&hash[i * 2..i * 2 + 2], 16).map_err(|_| "invalid fingerprint")?;
    }
    let mut tls = rustls::ClientConfig::builder_with_provider(Arc::new(
        rustls::crypto::ring::default_provider(),
    ))
    .with_protocol_versions(&[&rustls::version::TLS13])
    .map_err(|e| e.to_string())?
    .dangerous()
    .with_custom_certificate_verifier(Arc::new(Pin(pin)))
    .with_no_client_auth();
    tls.alpn_protocols = vec![ALPN.to_vec()];
    let crypto = QuicClientConfig::try_from(tls).map_err(|e| e.to_string())?;
    let mut config = quinn::ClientConfig::new(Arc::new(crypto));
    let mut transport = quinn::TransportConfig::default();
    transport.keep_alive_interval(Some(Duration::from_secs(3)));
    config.transport_config(Arc::new(transport));
    Ok(config)
}

/// Start native signaling on the caller's existing Quinn endpoint/socket.
/// No TCP socket, WebSocket, second UDP binding, or game relay is involved.
pub async fn native_client(
    endpoint: quinn::Endpoint,
    rtc: Arc<crate::rtc::Hub>,
    config: Value,
) -> Result<(), String> {
    let url = field(&config, "url", 512)?;
    let authority = url
        .strip_prefix("https://")
        .ok_or("https helper URL required")?
        .split('/')
        .next()
        .ok_or("invalid URL")?;
    let (host, port) = if let Some((host, port)) = authority.rsplit_once(':') {
        (host, port.parse::<u16>().map_err(|_| "invalid port")?)
    } else {
        (authority, 443)
    };
    if host.is_empty()
        || !host
            .bytes()
            .all(|b| b.is_ascii_alphanumeric() || b == b'.' || b == b'-')
        || port == 0
    {
        return Err("invalid helper address".into());
    }
    let address = tokio::net::lookup_host((host, port))
        .await
        .map_err(|e| e.to_string())?
        .find(SocketAddr::is_ipv4)
        .ok_or("IPv4 helper required")?;
    let client = pinned_client(field(&config, "fingerprint", 64)?)?;
    let connecting = endpoint
        .connect_with(client, address, host)
        .map_err(|e| e.to_string())?;
    let c = tokio::time::timeout(Duration::from_secs(10), connecting)
        .await
        .map_err(|_| "helper connection timed out")?
        .map_err(|e| e.to_string())?;
    let (mut send, mut receive) = c.open_bi().await.map_err(|e| e.to_string())?;
    let registration = if config.get("role").and_then(Value::as_str) == Some("host") {
        json!({"op":"host","runtime":"native","room":field(&config,"room",64)?,"mode":field(&config,"mode",16)?,"hostToken":token(&config,"hostToken")?,"joinToken":token(&config,"joinToken")?})
    } else {
        json!({"op":"join","runtime":"native","room":field(&config,"room",64)?,"token":token(&config,"token")?})
    };
    write(&mut send, &registration).await?;
    let (tx, mut rx) = mpsc::channel::<Value>(8);
    let result = tokio::try_join!(
        async {
            loop {
                let v = read(&mut receive).await?;
                match v.get("op").and_then(Value::as_str) {
                    Some("offer") => {
                        let d = description(&v, "offer")?;
                        let address = field(&v, "nativeAddress", 96)?
                            .parse::<SocketAddr>()
                            .map_err(|_| "invalid native address")?;
                        if !address.is_ipv4() {
                            return Err("IPv4 candidate required".into());
                        }
                        let answer = rtc.offer_with_role(
                            address,
                            d["sdp"].as_str().ok_or("missing SDP")?,
                            false,
                        )?;
                        let answer: Value =
                            serde_json::from_slice(&answer).map_err(|_| "invalid native answer")?;
                        tx.send(json!({"op":"answer","peer":v.get("peer"),"description":answer}))
                            .await
                            .map_err(|_| "signaling closed")?;
                    }
                    Some("error") => return Err("signaling registration rejected".into()),
                    _ => {}
                }
            }
            #[allow(unreachable_code)]
            Ok::<(), String>(())
        },
        async {
            let mut timer = tokio::time::interval(Duration::from_secs(10));
            loop {
                let value = tokio::select! {value=rx.recv()=>value.ok_or("signaling closed")?,_=timer.tick()=>json!({"op":"ping"})};
                write(&mut send, &value).await?;
            }
            #[allow(unreachable_code)]
            Ok::<(), String>(())
        }
    );
    c.close(0u32.into(), b"signaling ended");
    result.map(|_| ())
}

#[cfg(test)]
mod tests {
    use super::*;
    fn register(h: &mut Hub, host: bool, native: bool, tx: Tx) -> Result<Member, String> {
        let v = if host {
            json!({"op":"host","room":"room","hostToken":"a".repeat(64),"joinToken":"b".repeat(64),"mode":"ipx","runtime":if native{"native"}else{"wasm"}})
        } else {
            json!({"op":"join","room":"room","token":"b".repeat(64),"runtime":if native{"native"}else{"wasm"}})
        };
        h.join(&v, tx, "127.0.0.1:1234".parse().unwrap())
    }
    fn sdp(kind: &str) -> Value {
        json!({"type":kind,"sdp":"v=0\r\nm=application 9 UDP/DTLS/SCTP webrtc-datachannel\r\n"})
    }
    #[test]
    fn signaling_both_host_directions_and_role_guards() {
        for native_host in [false, true] {
            let mut h = Hub::default();
            let (ht, mut hr) = mpsc::channel(32);
            let (jt, mut jr) = mpsc::channel(32);
            let host = register(&mut h, true, native_host, ht).unwrap();
            let guest = register(&mut h, false, !native_host, jt).unwrap();
            assert_eq!(hr.try_recv().unwrap()["op"], "ready");
            assert_eq!(hr.try_recv().unwrap()["op"], "join");
            assert_eq!(jr.try_recv().unwrap()["op"], "joined");
            let (offerer, answerer) = if native_host {
                (&guest, &host)
            } else {
                (&host, &guest)
            };
            assert!(
                h.message(
                    answerer,
                    json!({"op":"offer","peer":guest.id,"description":sdp("offer")})
                )
                .is_err()
            );
            h.message(
                offerer,
                json!({"op":"offer","peer":guest.id,"description":sdp("offer")}),
            )
            .unwrap();
            let offer = if native_host {
                hr.try_recv().unwrap()
            } else {
                jr.try_recv().unwrap()
            };
            assert_eq!(offer["nativeAddress"], "127.0.0.1:1234");
            h.message(
                answerer,
                json!({"op":"answer","peer":guest.id,"description":sdp("answer")}),
            )
            .unwrap();
            let answer = if native_host {
                jr.try_recv().unwrap()
            } else {
                hr.try_recv().unwrap()
            };
            assert_eq!(answer["op"], "answer");
            assert!(
                h.message(offerer, json!({"op":"data","payload":[1,2,3]}))
                    .is_err()
            );
            h.leave(&host);
            assert!(h.rooms.is_empty());
        }
    }
    #[test]
    fn capabilities_and_sdp_are_bounded() {
        let mut h = Hub::default();
        let (tx, _) = mpsc::channel(32);
        assert!(h.join(&json!({"op":"host","room":"r","hostToken":"a".repeat(64),"joinToken":"a".repeat(64),"mode":"ipx"}),tx,"127.0.0.1:1".parse().unwrap()).is_err());
        assert!(description(&json!({"description":{"type":"offer","sdp":"m=audio 9 RTP\r\nm=application 9 UDP"}}),"offer").is_err());
        assert!(
            description(
                &json!({"description":{"type":"offer","sdp":"x".repeat(60001)}}),
                "offer"
            )
            .is_err()
        );
        assert!(pinned_client(&"é".repeat(32)).is_err());
    }
    #[test]
    fn stun_reports_the_original_source_without_relaying() {
        let mut request = vec![0; 20];
        request[1] = 1;
        request[4..8].copy_from_slice(&0x2112a442u32.to_be_bytes());
        request[8..20].fill(42);
        let reply = stun(&request, "203.0.113.5:32100".parse().unwrap()).unwrap();
        assert_eq!(&reply[8..20], &request[8..20]);
        assert_eq!(u16::from_be_bytes([reply[26], reply[27]]) ^ 0x2112, 32100);
        assert_eq!(
            u32::from_be_bytes(reply[28..32].try_into().unwrap()) ^ 0x2112a442,
            u32::from(std::net::Ipv4Addr::new(203, 0, 113, 5))
        );
        request[0] = 1;
        assert!(stun(&request, "127.0.0.1:1".parse().unwrap()).is_none());
    }
    #[tokio::test]
    async fn native_and_webtransport_setup_share_the_only_udp_listener() {
        let server = serve("127.0.0.1:0".parse().unwrap(), vec![]).await.unwrap();
        let native = quinn::Endpoint::client("127.0.0.1:0".parse().unwrap()).unwrap();
        let c = native
            .connect_with(
                pinned_client(&server.fingerprint).unwrap(),
                server.address,
                "localhost",
            )
            .unwrap()
            .await
            .unwrap();
        let (mut ns, mut nr) = c.open_bi().await.unwrap();
        write(&mut ns,&json!({"op":"host","runtime":"native","room":"room","hostToken":"a".repeat(64),"joinToken":"b".repeat(64),"mode":"serial"})).await.unwrap();
        assert_eq!(read(&mut nr).await.unwrap()["op"], "ready");
        let web = wtransport::Endpoint::client(
            wtransport::ClientConfig::builder()
                .with_bind_default()
                .with_server_certificate_hashes([wtransport::tls::Sha256Digest::new(
                    std::array::from_fn(|i| {
                        u8::from_str_radix(&server.fingerprint[i * 2..i * 2 + 2], 16).unwrap()
                    }),
                )])
                .build(),
        )
        .unwrap();
        let wc = web
            .connect(format!("https://{}/signal", server.address))
            .await
            .unwrap();
        let (ws, mut wr) = wc.open_bi().await.unwrap().await.unwrap();
        let mut ws = ws;
        write(
            &mut ws,
            &json!({"op":"join","room":"room","token":"b".repeat(64)}),
        )
        .await
        .unwrap();
        assert_eq!(read(&mut wr).await.unwrap()["hostRuntime"], "native");
        assert_eq!(read(&mut nr).await.unwrap()["op"], "join");
        write(&mut ws, &json!({"op":"offer","description":sdp("offer")}))
            .await
            .unwrap();
        let offer = read(&mut nr).await.unwrap();
        assert_eq!(offer["op"], "offer");
        write(
            &mut ns,
            &json!({"op":"answer","peer":offer["peer"],"description":sdp("answer")}),
        )
        .await
        .unwrap();
        assert_eq!(read(&mut wr).await.unwrap()["op"], "answer");
        let address = server.address;
        drop(server);
        tokio::task::yield_now().await;
        let probe = tokio::net::UdpSocket::bind(address).await.unwrap();
        drop(probe);
    }
}
