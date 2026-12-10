//! A bounded datagram envelope shared with the browser client. A native IPX or
//! StreamNet packet can exceed a QUIC DATAGRAM's negotiated MTU; fragment that
//! packet, without changing its bytes or making it a reliable stream.
use std::collections::BTreeMap;
use std::time::{Duration, Instant};

pub const MAGIC: &[u8; 4] = b"NNB1";
pub const HEADER: usize = 16;
pub const CHUNK: usize = 1100;
pub const MAX_PACKET: usize = 65507;
const MAX_PENDING: usize = 32;
const MAX_MEMORY: usize = 1024 * 1024;
const LIFETIME: Duration = Duration::from_secs(2);

pub fn encode(sequence: u32, packet: &[u8]) -> Option<Vec<Vec<u8>>> {
    if packet.len() > MAX_PACKET {
        return None;
    }
    let count = packet.len().div_ceil(CHUNK).max(1);
    let mut fragments = Vec::with_capacity(count);
    for index in 0..count {
        let start = index * CHUNK;
        let end = (start + CHUNK).min(packet.len());
        let mut fragment = Vec::with_capacity(HEADER + end - start);
        fragment.extend_from_slice(MAGIC);
        fragment.extend_from_slice(&sequence.to_be_bytes());
        fragment.extend_from_slice(&(index as u16).to_be_bytes());
        fragment.extend_from_slice(&(count as u16).to_be_bytes());
        fragment.extend_from_slice(&(packet.len() as u32).to_be_bytes());
        fragment.extend_from_slice(&packet[start..end]);
        fragments.push(fragment);
    }
    Some(fragments)
}

struct Assembly {
    created: Instant,
    data: Vec<u8>,
    received: Vec<bool>,
    remaining: usize,
}

#[derive(Default)]
pub struct Reassembler {
    pending: BTreeMap<u32, Assembly>,
    memory: usize,
}

impl Reassembler {
    fn remove(&mut self, sequence: u32) {
        if let Some(assembly) = self.pending.remove(&sequence) {
            self.memory -= assembly.data.len();
        }
    }

    pub fn receive(&mut self, now: Instant, fragment: &[u8]) -> Option<Vec<u8>> {
        self.pending.retain(|_, assembly| {
            if now.saturating_duration_since(assembly.created) > LIFETIME {
                self.memory -= assembly.data.len();
                false
            } else {
                true
            }
        });
        if fragment.len() < HEADER || &fragment[..4] != MAGIC {
            return None;
        }
        let sequence = u32::from_be_bytes(fragment[4..8].try_into().ok()?);
        let index = u16::from_be_bytes(fragment[8..10].try_into().ok()?) as usize;
        let count = u16::from_be_bytes(fragment[10..12].try_into().ok()?) as usize;
        let total = u32::from_be_bytes(fragment[12..16].try_into().ok()?) as usize;
        if total > MAX_PACKET || count != total.div_ceil(CHUNK).max(1) || index >= count {
            return None;
        }
        let start = index * CHUNK;
        let end = (start + CHUNK).min(total);
        if fragment.len() - HEADER != end - start {
            return None;
        }
        if count == 1 {
            return Some(fragment[HEADER..].to_vec());
        }
        if let Some(existing) = self.pending.get(&sequence) {
            if existing.data.len() != total {
                self.remove(sequence);
                return None;
            }
        } else {
            while self.pending.len() >= MAX_PENDING || self.memory + total > MAX_MEMORY {
                let oldest = self
                    .pending
                    .iter()
                    .min_by_key(|(_, a)| a.created)
                    .map(|(id, _)| *id)?;
                self.remove(oldest);
            }
            self.memory += total;
            self.pending.insert(
                sequence,
                Assembly {
                    created: now,
                    data: vec![0; total],
                    received: vec![false; count],
                    remaining: count,
                },
            );
        }
        let assembly = self.pending.get_mut(&sequence)?;
        if assembly.received[index] {
            if assembly.data[start..end] != fragment[HEADER..] {
                self.remove(sequence);
            }
            return None;
        }
        assembly.data[start..end].copy_from_slice(&fragment[HEADER..]);
        assembly.received[index] = true;
        assembly.remaining -= 1;
        if assembly.remaining != 0 {
            return None;
        }
        let complete = self.pending.remove(&sequence)?;
        self.memory -= complete.data.len();
        Some(complete.data)
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn packets_survive_fragmentation_and_reordering() {
        for size in [0, 30, 1100, 1500, 4096, MAX_PACKET] {
            let original: Vec<u8> = (0..size).map(|i| (i * 17) as u8).collect();
            let mut receiver = Reassembler::default();
            let fragments = encode(42, &original).unwrap();
            assert!(fragments.iter().all(|f| f.len() <= CHUNK + HEADER));
            let mut received = None;
            for f in fragments.iter().rev() {
                received = receiver.receive(Instant::now(), f).or(received);
            }
            assert_eq!(received, Some(original));
            assert_eq!(receiver.memory, 0);
        }
    }

    #[test]
    fn missing_packets_expire_and_do_not_block_later_packets() {
        let now = Instant::now();
        let mut receiver = Reassembler::default();
        let fragments = encode(1, &[7; 1500]).unwrap();
        assert!(receiver.receive(now, &fragments[0]).is_none());
        assert_eq!(
            receiver.receive(now, &encode(2, b"next").unwrap()[0]),
            Some(b"next".to_vec())
        );
        assert!(
            receiver
                .receive(now + LIFETIME + Duration::from_millis(1), &fragments[1])
                .is_none()
        );
        assert!(receiver.memory <= 1500);
    }

    #[test]
    fn untrusted_lengths_and_incomplete_packets_are_bounded() {
        let now = Instant::now();
        let mut receiver = Reassembler::default();
        for sequence in 0..100 {
            let f = encode(sequence, &vec![3; MAX_PACKET]).unwrap();
            receiver.receive(now, &f[0]);
            assert!(receiver.memory <= MAX_MEMORY);
            assert!(receiver.pending.len() <= MAX_PENDING);
        }
        let mut invalid = encode(1000, b"data").unwrap().remove(0);
        invalid[12..16].copy_from_slice(&u32::MAX.to_be_bytes());
        assert!(receiver.receive(now, &invalid).is_none());
        assert!(encode(0, &vec![0; MAX_PACKET + 1]).is_none());
    }

    #[test]
    fn duplicate_fragments_cannot_complete_a_partial_packet() {
        let mut receiver = Reassembler::default();
        let fragments = encode(9, &[8; 1500]).unwrap();
        for _ in 0..10 {
            assert!(receiver.receive(Instant::now(), &fragments[0]).is_none());
        }
        assert_eq!(
            receiver.receive(Instant::now(), &fragments[1]),
            Some(vec![8; 1500])
        );
    }
}
