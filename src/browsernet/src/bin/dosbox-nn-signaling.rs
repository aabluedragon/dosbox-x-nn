//! Setup-only helper and portable manual invitation codes. No game relay.
use std::{io::Read, path::Path};
const ALPHABET: &[u8] = b"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
fn encode(bytes: &[u8]) -> String {
    let mut out = String::from("NNRTC1.");
    let (mut bits, mut count) = (0u32, 0u32);
    for &b in bytes {
        bits = (bits << 8) | b as u32;
        count += 8;
        while count >= 6 {
            count -= 6;
            out.push(ALPHABET[((bits >> count) & 63) as usize] as char);
        }
    }
    if count > 0 {
        out.push(ALPHABET[((bits << (6 - count)) & 63) as usize] as char);
    }
    out
}
fn decode(text: &str) -> Result<Vec<u8>, String> {
    let text = text.trim();
    if text.len() > 100000 {
        return Err("invitation too large".into());
    }
    let Some(code) = text.strip_prefix("NNRTC1.") else {
        return Ok(text.as_bytes().to_vec());
    };
    let (mut out, mut bits, mut count) = (Vec::new(), 0u32, 0u32);
    for b in code.bytes() {
        let n = ALPHABET
            .iter()
            .position(|v| *v == b)
            .ok_or("invalid invitation encoding")?;
        bits = (bits << 6) | n as u32;
        count += 6;
        if count >= 8 {
            count -= 8;
            out.push((bits >> count) as u8);
        }
    }
    if count >= 6 || (count > 0 && bits & ((1 << count) - 1) != 0) {
        return Err("invalid invitation padding".into());
    }
    Ok(out)
}
fn read(path: &str) -> Result<Vec<u8>, Box<dyn std::error::Error>> {
    let mut b = Vec::new();
    std::fs::File::open(path)?.take(65537).read_to_end(&mut b)?;
    if b.len() > 65536 {
        return Err("invitation too large".into());
    }
    Ok(b)
}
#[tokio::main]
async fn main() -> Result<(), Box<dyn std::error::Error>> {
    let args: Vec<_> = std::env::args().skip(1).collect();
    match args.first().map(String::as_str) {
        Some("offer") => {
            if args.len() != 3 {
                return Err(
                    "Usage: dosbox-nn-signaling offer <invitation-or-file> <offer.json>".into(),
                );
            }
            let input = if Path::new(&args[1]).is_file() {
                String::from_utf8(read(&args[1])?)?
            } else {
                args[1].clone()
            };
            let bytes = decode(&input)?;
            let v: serde_json::Value = serde_json::from_slice(&bytes)?;
            let d = v.get("description").unwrap_or(&v);
            if d["type"] != "offer" || d["sdp"].as_str().is_none_or(|s| s.len() > 60000) {
                return Err("WebRTC offer required".into());
            }
            let temporary = format!("{}.tmp", args[2]);
            std::fs::write(&temporary, serde_json::to_vec(&v)?)?;
            std::fs::rename(temporary, &args[2])?;
            return Ok(());
        }
        Some("answer") => {
            if args.len() != 2 {
                return Err("Usage: dosbox-nn-signaling answer <answer.json>".into());
            }
            let bytes = read(&args[1])?;
            let _: serde_json::Value = serde_json::from_slice(&bytes)?;
            println!("{}", encode(&bytes));
            return Ok(());
        }
        Some("--help") | Some("-h") => {
            println!(
                "dosbox-nn-signaling [serve] [IPv4:UDP-port]\ndosbox-nn-signaling offer <invitation-or-file> <offer.json>\ndosbox-nn-signaling answer <answer.json>\nNN_BROWSER_ORIGINS: comma-separated browser origins. Gameplay is direct WebRTC."
            );
            return Ok(());
        }
        _ => {}
    }
    let arg = if args.first().is_some_and(|s| s == "serve") {
        args.get(1)
    } else {
        args.first()
    };
    let address = arg.map(String::as_str).unwrap_or("0.0.0.0:2130").parse()?;
    let origins = std::env::var("NN_BROWSER_ORIGINS")
        .unwrap_or_default()
        .split(',')
        .map(str::trim)
        .filter(|v| !v.is_empty())
        .map(str::to_owned)
        .collect();
    let server = dosbox_nn_browsernet::signaling::serve(address, origins).await?;
    println!(
        "{}",
        serde_json::json!({"udp":server.address.to_string(),"sha256":server.fingerprint,"path":"/signal","gameDataRelayed":false})
    );
    std::future::pending::<()>().await;
    Ok(())
}
#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn codes_roundtrip_and_reject_bad_padding() {
        for n in 0..400 {
            let bytes: Vec<_> = (0..n).map(|i| (i % 256) as u8).collect();
            assert_eq!(decode(&encode(&bytes)).unwrap(), bytes);
        }
        assert!(decode("NNRTC1.a").is_err());
        assert!(decode("NNRTC1.##").is_err());
    }
}
