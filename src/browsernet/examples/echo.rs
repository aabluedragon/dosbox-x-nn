//! Protocol probe for browser integration tests. One externally owned UDP
//! socket carries native echo, WebTransport and WebRTC concurrently.
use dosbox_nn_browsernet::transport::{Engine, Mode};
use std::time::Duration;

#[tokio::main]
async fn main() {
    let args: Vec<_> = std::env::args().collect();
    let mode = match args.get(1).map(String::as_str) {
        Some("serial") => Mode::Serial,
        Some("streamnet") => Mode::Streamnet,
        Some("rollback") => Mode::Rollback,
        _ => Mode::Ipx,
    };
    let port: u16 = args.get(2).map(|p| p.parse().unwrap()).unwrap_or(0);
    let socket = tokio::net::UdpSocket::bind((std::net::Ipv4Addr::LOCALHOST, port))
        .await
        .unwrap();
    let address = socket.local_addr().unwrap();
    let engine = Engine::new(address, mode, vec![]).unwrap();
    let hash: String = engine
        .certificate_hash
        .iter()
        .map(|b| format!("{b:02x}"))
        .collect();
    println!(
        "{}",
        serde_json::json!({"port":address.port(),"sha256":hash,"path":mode.path()})
    );
    let mut buffer = vec![0; 65535];
    loop {
        tokio::select! {
            data = socket.recv_from(&mut buffer) => {
                let (size, source) = data.unwrap();
                if std::env::var_os("NN_BROWSER_TRACE").is_some() && dosbox_nn_browsernet::demux::classify(&buffer[..size]) == dosbox_nn_browsernet::demux::DatagramType::WebRtc { eprintln!("RTC UDP {source} {size} {:02x?}", &buffer[..size.min(20)]); }
                if !engine.feed(source, &buffer[..size]) { socket.send_to(&buffer[..size], source).await.unwrap(); }
            }
            _ = tokio::time::sleep(Duration::from_millis(1)) => {}
        }
        while let Some(packet) = engine.socket.take_outgoing() {
            socket.send_to(&packet.data, packet.address).await.unwrap();
        }
        while let Some(packet) = engine.receive() {
            engine.send(packet.peer, &packet.data);
        }
    }
}
