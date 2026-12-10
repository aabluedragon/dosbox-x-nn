//! Local test fixture for the WASM game-server boundary when browser policy
//! disables WebRTC UDP. Not a game relay service: loopback only, one test peer.
use dosbox_nn_browsernet::transport::{Engine, Mode};
use std::{
    net::{Ipv4Addr, SocketAddr},
    time::Duration,
};
#[tokio::main]
async fn main() -> Result<(), Box<dyn std::error::Error>> {
    let port = std::env::args()
        .nth(1)
        .unwrap_or("18783".into())
        .parse::<u16>()?;
    let socket = tokio::net::UdpSocket::bind((Ipv4Addr::LOCALHOST, port)).await?;
    let engine = Engine::new(socket.local_addr()?, Mode::Rollback, vec![])?;
    println!(
        "{}",
        serde_json::json!({"port":port,"sha256":engine.certificate_hash.iter().map(|b|format!("{b:02x}")).collect::<String>()})
    );
    let (mut web, mut native) = (None::<u32>, None::<SocketAddr>);
    let mut buffer = vec![0; 65535];
    loop {
        tokio::select! {p=socket.recv_from(&mut buffer)=>{let(n,from)=p?;if !engine.feed(from,&buffer[..n]){if !from.ip().is_loopback(){continue;}native=Some(from);if let Some(peer)=web{engine.send(peer,&buffer[..n]);}}},_=tokio::time::sleep(Duration::from_millis(1))=>{}}
        if web.is_none() {
            web = engine.accept();
        }
        while let Some(p) = engine.socket.take_outgoing() {
            socket.send_to(&p.data, p.address).await?;
        }
        while let Some(p) = engine.receive() {
            web = Some(p.peer);
            if let Some(to) = native {
                socket.send_to(&p.data, to).await?;
            }
        }
    }
}
