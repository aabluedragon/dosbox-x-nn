//! Reliable serial transport probe. The optional bind address lets integration
//! checks verify that native localhost-only access rules retain the real IP.
use std::net::SocketAddr;
use std::time::Duration;
use wtransport::{ClientConfig, Endpoint, VarInt};

#[tokio::main]
async fn main() -> Result<(), Box<dyn std::error::Error>> {
    let args: Vec<_> = std::env::args().collect();
    if args.len() < 3 {
        return Err("usage: client https://host:port/serial sha256 [source-ip:0]".into());
    }
    if args[2].len() != 64 || !args[2].is_ascii() {
        return Err("expected a 64-digit certificate hash".into());
    }
    let hash: Vec<u8> = (0..args[2].len())
        .step_by(2)
        .map(|i| u8::from_str_radix(&args[2][i..i + 2], 16))
        .collect::<Result<_, _>>()?;
    let hash: [u8; 32] = hash
        .try_into()
        .map_err(|_| "expected a 32-byte certificate hash")?;
    let bind: SocketAddr = args
        .get(3)
        .map(String::as_str)
        .unwrap_or("127.0.0.1:0")
        .parse()?;
    let config = ClientConfig::builder()
        .with_bind_address(bind)
        .with_server_certificate_hashes([wtransport::tls::Sha256Digest::new(hash)])
        .build();
    let endpoint = Endpoint::client(config)?;
    let connection =
        tokio::time::timeout(Duration::from_secs(8), endpoint.connect(&args[1])).await??;
    let (mut send, mut receive) = connection.open_bi().await?.await?;
    let payload = [0, 1, 2, 127, 128, 255, 255, 13, 10];
    send.write_all(&(payload.len() as u32).to_be_bytes())
        .await?;
    send.write_all(&payload).await?;
    let mut response = Vec::new();
    tokio::time::timeout(Duration::from_secs(5), async {
        while response.len() < payload.len() {
            let mut size = [0; 4];
            receive.read_exact(&mut size).await?;
            let size = u32::from_be_bytes(size) as usize;
            if size > 65507 {
                return Err("oversized serial record".into());
            }
            let mut bytes = vec![0; size];
            receive.read_exact(&mut bytes).await?;
            response.extend_from_slice(&bytes);
        }
        Ok::<(), Box<dyn std::error::Error>>(())
    })
    .await??;
    if response != payload {
        return Err("serial bytes changed".into());
    }
    println!(
        "{}",
        serde_json::json!({"serial_echo":true,"bytes":response})
    );
    connection.close(VarInt::from_u32(0), b"probe complete");
    Ok(())
}
