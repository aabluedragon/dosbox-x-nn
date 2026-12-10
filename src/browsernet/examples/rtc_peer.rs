//! Integration probe: a browser-shaped direct WebRTC offerer and byte echo.
//! Used to test a real native emulator's client adapter without a browser policy dependency.
use std::{
    sync::Arc,
    time::{Duration, Instant},
};
use str0m::{
    Candidate, Event, Input, Output, Rtc,
    net::{Protocol, Receive},
};
#[tokio::main]
async fn main() -> Result<(), Box<dyn std::error::Error>> {
    let args: Vec<_> = std::env::args().skip(1).collect();
    if args.len() != 3 {
        return Err("rtc_peer <serial|ipx> <offer.json> <answer.json>".into());
    }
    let serial = args[0] == "serial";
    let socket = tokio::net::UdpSocket::bind("127.0.0.1:0").await?;
    let local = socket.local_addr()?;
    let mut rtc = Rtc::builder()
        .set_crypto_provider(Arc::new(str0m::crypto::from_feature_flags()))
        .build(Instant::now());
    rtc.add_local_candidate(Candidate::host(local, "udp")?);
    let mut change = rtc.sdp_api();
    let channel = change.add_channel_with_config(str0m::channel::ChannelConfig {
        label: if serial {
            "dosbox-serial"
        } else {
            "dosbox-udp"
        }
        .into(),
        ordered: serial,
        reliability: if serial {
            str0m::channel::Reliability::Reliable
        } else {
            str0m::channel::Reliability::MaxRetransmits { retransmits: 0 }
        },
        ..Default::default()
    });
    let (offer, pending) = change.apply().ok_or("no offer")?;
    std::fs::write(
        &args[1],
        serde_json::to_vec(&serde_json::json!({"peer":1,"mode":args[0],"description":offer}))?,
    )?;
    let start = Instant::now();
    let answer = loop {
        if start.elapsed() > Duration::from_secs(60) {
            return Err("answer timed out".into());
        }
        if let Ok(bytes) = std::fs::read(&args[2]) {
            if let Ok(v) = serde_json::from_slice::<serde_json::Value>(&bytes) {
                break v["description"].clone();
            }
        }
        tokio::time::sleep(Duration::from_millis(20)).await;
    };
    rtc.sdp_api()
        .accept_answer(pending, serde_json::from_value(answer)?)?;
    let (mut received, mut opened) = (0usize, false);
    let mut buffer = vec![0; 65535];
    let mut last = Instant::now();
    loop {
        if start.elapsed() > Duration::from_secs(90) {
            return Err("data timed out".into());
        }
        rtc.handle_input(Input::Timeout(Instant::now()))?;
        loop {
            match rtc.poll_output()? {
                Output::Timeout(_) => break,
                Output::Transmit(p) => {
                    socket.send_to(&p.contents, p.destination).await?;
                }
                Output::Event(Event::ChannelOpen(_, _)) => {
                    opened = true;
                    println!("channel open");
                }
                Output::Event(Event::ChannelData(p)) => {
                    received += p.data.len();
                    last = Instant::now();
                    rtc.channel(channel)
                        .ok_or("channel closed")?
                        .write(true, &p.data)?;
                }
                _ => {}
            }
        }
        while let Ok((n, from)) = socket.try_recv_from(&mut buffer) {
            rtc.handle_input(Input::Receive(
                Instant::now(),
                Receive {
                    proto: Protocol::Udp,
                    source: from,
                    destination: local,
                    contents: buffer[..n].try_into()?,
                },
            ))?;
        }
        if serial && received >= 256 && last.elapsed() > Duration::from_secs(2) {
            println!(
                "{}",
                serde_json::json!({"opened":opened,"echoedBytes":received,"udp":local})
            );
            break;
        }
        tokio::time::sleep(Duration::from_millis(1)).await;
    }
    Ok(())
}
