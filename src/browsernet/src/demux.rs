//! Classify browser handshakes without consuming legacy IPX/StreamNet/ENet
//! traffic. QUIC short-header connection IDs carry a server-assigned marker;
//! a random legacy packet must never be treated as QUIC merely for bit 0x40.

pub const CID_PREFIX: &[u8; 4] = b"NNBW";
pub const CID_LENGTH: usize = 16;

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum DatagramType {
    Native,
    WebTransport,
    WebRtc,
}

pub fn classify(packet: &[u8]) -> DatagramType {
    let Some(&first) = packet.first() else {
        return DatagramType::Native;
    };
    // A greased QUIC short header with the spin bit set overlaps DTLS's
    // first-byte range. Our assigned connection ID takes precedence.
    if first & 0x80 == 0 && packet.len() >= 1 + CID_LENGTH && &packet[1..5] == CID_PREFIX {
        return DatagramType::WebTransport;
    }
    if packet.len() >= 20 && first < 4 && packet[4..8] == [0x21, 0x12, 0xa4, 0x42] {
        let length = u16::from_be_bytes([packet[2], packet[3]]) as usize;
        if length % 4 == 0 && length + 20 == packet.len() {
            return DatagramType::WebRtc;
        }
    }
    // Data channels use DTLS, not RTP. An ENet peer ID has at most 12 bits,
    // IPX starts with ff:ff, and StreamNet starts with 'N', outside this range.
    if (20..64).contains(&first) && packet.len() >= 13 {
        return DatagramType::WebRtc;
    }
    // RFC 9287 permits greasing the fixed bit once negotiated; the long-header
    // bit and version/connection IDs identify these packets without bit 0x40.
    if first & 0x80 != 0 && packet.len() >= 7 {
        let version = u32::from_be_bytes(packet[1..5].try_into().unwrap());
        if version == 1 || version == 0x6b3343cf {
            let destination_length = packet[5] as usize;
            if destination_length <= 20 && packet.len() > 6 + destination_length {
                let source_length = packet[6 + destination_length] as usize;
                if source_length <= 20 && packet.len() >= 7 + destination_length + source_length {
                    if destination_length == CID_LENGTH && &packet[6..10] == CID_PREFIX {
                        return DatagramType::WebTransport;
                    }
                    let initial_type = if version == 1 { 0 } else { 0x10 };
                    // New clients have random connection IDs. Require a real
                    // Initial header and its length fields, not just version=1:
                    // ENet ACKs at timestamp zero can share those first bytes.
                    if first & 0x30 == initial_type
                        && packet.len() >= 1200
                        && destination_length >= 8
                    {
                        let mut offset = 7 + destination_length + source_length;
                        if let Some(token) = varint(packet, &mut offset) {
                            if let Some(end) = offset.checked_add(token) {
                                if end <= packet.len() {
                                    offset = end;
                                    if let Some(length) = varint(packet, &mut offset) {
                                        if length >= 17 && length <= packet.len() - offset {
                                            return DatagramType::WebTransport;
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }
    }
    DatagramType::Native
}

fn varint(packet: &[u8], offset: &mut usize) -> Option<usize> {
    let first = *packet.get(*offset)?;
    let size = 1usize << (first >> 6);
    let bytes = packet.get(*offset..offset.checked_add(size)?)?;
    let mut value = u64::from(first & 0x3f);
    for &byte in &bytes[1..] {
        value = (value << 8) | u64::from(byte);
    }
    *offset += size;
    value.try_into().ok()
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn legacy_protocols_keep_their_datagrams() {
        let mut ipx = vec![0; 1500];
        ipx[..4].copy_from_slice(&[0xff, 0xff, 0x05, 0xdc]);
        for packet in [
            &ipx[..],
            &b"NNRP\x01video data"[..],
            &b"NNSI\x01inputs"[..],
            &b"NNRB\x01rollback"[..],
            &[0x80, 0, 0, 0, 0x82, 0, 1, 0],
        ] {
            assert_eq!(classify(packet), DatagramType::Native);
        }
        let mut enet = vec![0; 1280];
        enet[..7].copy_from_slice(&[0xc0, 0, 0, 0, 1, 0, 0]);
        assert_eq!(classify(&enet), DatagramType::Native);
        // QUIC's fixed bit alone also occurs in the 'N' of native packet tags.
        assert_eq!(
            classify(b"NNRPThis-is-not-a-QUIC-CID"),
            DatagramType::Native
        );
    }

    #[test]
    fn only_our_assigned_short_connection_ids_are_quic() {
        let mut packet = vec![0; 40];
        packet[0] = 0x43;
        assert_eq!(classify(&packet), DatagramType::Native);
        packet[1..5].copy_from_slice(CID_PREFIX);
        assert_eq!(classify(&packet), DatagramType::WebTransport);
        packet[0] &= !0x40;
        assert_eq!(classify(&packet), DatagramType::WebTransport);
        packet[0] |= 0x20;
        assert_eq!(classify(&packet), DatagramType::WebTransport);
        assert_eq!(classify(&packet[..5]), DatagramType::Native);
    }

    #[test]
    fn long_headers_must_have_a_supported_version_and_bounded_ids() {
        let mut packet = vec![0; 1200];
        packet[..6].copy_from_slice(&[0xc0, 0, 0, 0, 1, 8]);
        packet[6..14].fill(1);
        packet[16..18].copy_from_slice(&[0x44, 0x9e]); // 1182-byte packet body
        assert_eq!(classify(&packet), DatagramType::WebTransport);
        assert_eq!(classify(&packet[..1199]), DatagramType::Native);
        packet[5] = 255;
        assert_eq!(classify(&packet), DatagramType::Native);
        packet[5] = 8;
        packet[4] = 99;
        assert_eq!(classify(&packet), DatagramType::Native);
    }

    #[test]
    fn stun_requires_its_magic_cookie_and_exact_packet_length() {
        let mut packet = [0; 20];
        packet[1] = 1;
        assert_eq!(classify(&packet), DatagramType::Native);
        packet[4..8].copy_from_slice(&[0x21, 0x12, 0xa4, 0x42]);
        assert_eq!(classify(&packet), DatagramType::WebRtc);
        packet[3] = 4;
        assert_eq!(classify(&packet), DatagramType::Native);
    }
}
