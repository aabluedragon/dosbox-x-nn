//! Quinn socket adapter driven by the existing C++ UDP listener. It does not
//! open, duplicate or bind any OS socket. Both ingress and egress are bounded.
use quinn::udp::{RecvMeta, Transmit};
use quinn::{AsyncUdpSocket, UdpPoller};
use std::collections::VecDeque;
use std::io::{self, IoSliceMut};
use std::net::SocketAddr;
use std::pin::Pin;
use std::sync::{Arc, Mutex};
use std::task::{Context, Poll, Waker};

const MAX_PACKETS: usize = 2048;
const MAX_BYTES: usize = 4 * 1024 * 1024;
const MAX_WIRE_PACKET: usize = 65535;

#[derive(Debug)]
pub struct WirePacket {
    pub address: SocketAddr,
    pub data: Vec<u8>,
}

#[derive(Debug, Default)]
struct Queue {
    packets: VecDeque<WirePacket>,
    bytes: usize,
    readers: Vec<Waker>,
}

impl Queue {
    fn push(&mut self, packet: WirePacket) -> bool {
        if self.packets.len() >= MAX_PACKETS || self.bytes + packet.data.len() > MAX_BYTES {
            return false;
        }
        self.bytes += packet.data.len();
        self.packets.push_back(packet);
        true
    }

    fn pop(&mut self) -> Option<WirePacket> {
        let packet = self.packets.pop_front()?;
        self.bytes -= packet.data.len();
        Some(packet)
    }

    fn register(&mut self, waker: &Waker) {
        if !self.readers.iter().any(|w| w.will_wake(waker)) {
            self.readers.push(waker.clone());
        }
    }
}

#[derive(Debug)]
pub struct SamePortSocket {
    local_address: SocketAddr,
    incoming: Mutex<Queue>,
    outgoing: Mutex<Queue>,
}

impl SamePortSocket {
    pub fn new(local_address: SocketAddr) -> Self {
        Self {
            local_address,
            incoming: Mutex::default(),
            outgoing: Mutex::default(),
        }
    }

    pub fn feed(&self, address: SocketAddr, packet: &[u8]) -> bool {
        if packet.is_empty() || packet.len() > MAX_WIRE_PACKET {
            return false;
        }
        let wake = {
            let mut queue = self.incoming.lock().unwrap();
            if !queue.push(WirePacket {
                address,
                data: packet.to_vec(),
            }) {
                return false;
            }
            std::mem::take(&mut queue.readers)
        };
        for waker in wake {
            waker.wake();
        }
        true
    }

    pub fn take_outgoing(&self) -> Option<WirePacket> {
        let (packet, wake) = {
            let mut queue = self.outgoing.lock().unwrap();
            (queue.pop(), std::mem::take(&mut queue.readers))
        };
        for waker in wake {
            waker.wake();
        }
        packet
    }

    pub fn send_wire(&self, address: SocketAddr, packet: &[u8]) -> bool {
        if packet.is_empty() || packet.len() > MAX_WIRE_PACKET {
            return false;
        }
        self.outgoing.lock().unwrap().push(WirePacket {
            address,
            data: packet.to_vec(),
        })
    }
}

#[derive(Debug)]
struct Poller(Arc<SamePortSocket>);

impl UdpPoller for Poller {
    fn poll_writable(self: Pin<&mut Self>, cx: &mut Context<'_>) -> Poll<io::Result<()>> {
        let mut queue = self.0.outgoing.lock().unwrap();
        if queue.packets.len() < MAX_PACKETS && queue.bytes + MAX_WIRE_PACKET <= MAX_BYTES {
            Poll::Ready(Ok(()))
        } else {
            queue.register(cx.waker());
            Poll::Pending
        }
    }
}

impl AsyncUdpSocket for SamePortSocket {
    fn create_io_poller(self: Arc<Self>) -> Pin<Box<dyn UdpPoller>> {
        Box::pin(Poller(self))
    }

    fn try_send(&self, transmit: &Transmit<'_>) -> io::Result<()> {
        let size = transmit.segment_size.unwrap_or(transmit.contents.len());
        if size == 0 || size > MAX_WIRE_PACKET {
            return Err(io::Error::new(
                io::ErrorKind::InvalidInput,
                "invalid UDP packet length",
            ));
        }
        let count = transmit.contents.len().div_ceil(size);
        let mut queue = self.outgoing.lock().unwrap();
        if queue.packets.len() + count > MAX_PACKETS
            || queue.bytes + transmit.contents.len() > MAX_BYTES
        {
            return Err(io::ErrorKind::WouldBlock.into());
        }
        for data in transmit.contents.chunks(size) {
            // Prechecked as a batch: never accept only part of a transmit.
            let inserted = queue.push(WirePacket {
                address: transmit.destination,
                data: data.to_vec(),
            });
            debug_assert!(inserted);
        }
        Ok(())
    }

    fn poll_recv(
        &self,
        cx: &mut Context<'_>,
        bufs: &mut [IoSliceMut<'_>],
        meta: &mut [RecvMeta],
    ) -> Poll<io::Result<usize>> {
        let mut queue = self.incoming.lock().unwrap();
        let mut received = 0;
        for (buffer, metadata) in bufs.iter_mut().zip(meta.iter_mut()) {
            let packet = loop {
                let Some(packet) = queue.pop() else {
                    break None;
                };
                // Never present a truncated encrypted QUIC datagram as valid.
                if packet.data.len() <= buffer.len() {
                    break Some(packet);
                }
            };
            let Some(packet) = packet else {
                break;
            };
            buffer[..packet.data.len()].copy_from_slice(&packet.data);
            *metadata = RecvMeta {
                addr: packet.address,
                len: packet.data.len(),
                stride: packet.data.len(),
                ecn: None,
                dst_ip: Some(self.local_address.ip()),
            };
            received += 1;
        }
        if received != 0 {
            return Poll::Ready(Ok(received));
        }
        queue.register(cx.waker());
        Poll::Pending
    }

    fn local_addr(&self) -> io::Result<SocketAddr> {
        Ok(self.local_address)
    }
    fn may_fragment(&self) -> bool {
        false
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn queue_socket_preserves_original_listener_port_and_peer_address() {
        let local = "127.0.0.1:2130".parse().unwrap();
        let peer = "127.0.0.1:50321".parse().unwrap();
        let socket = SamePortSocket::new(local);
        assert_eq!(socket.local_addr().unwrap(), local);
        assert!(socket.feed(peer, b"quic packet"));
        let mut data = [0; 128];
        let mut buffers = [IoSliceMut::new(&mut data)];
        let mut metadata = [RecvMeta::default()];
        let mut cx = Context::from_waker(Waker::noop());
        assert!(matches!(
            socket.poll_recv(&mut cx, &mut buffers, &mut metadata),
            Poll::Ready(Ok(1))
        ));
        assert_eq!(metadata[0].addr, peer);
        assert_eq!(&data[..metadata[0].len], b"quic packet");
        socket
            .try_send(&Transmit {
                destination: peer,
                ecn: None,
                contents: b"reply",
                segment_size: None,
                src_ip: None,
            })
            .unwrap();
        let response = socket.take_outgoing().unwrap();
        assert_eq!(response.address, peer);
        assert_eq!(response.data, b"reply");
    }

    #[test]
    fn full_queues_apply_backpressure_and_recover_after_drain() {
        let socket = Arc::new(SamePortSocket::new("127.0.0.1:2130".parse().unwrap()));
        let data = [0; 1500];
        let transmit = Transmit {
            destination: "127.0.0.1:50000".parse().unwrap(),
            ecn: None,
            contents: &data,
            segment_size: None,
            src_ip: None,
        };
        for _ in 0..MAX_PACKETS {
            socket.try_send(&transmit).unwrap();
        }
        assert_eq!(
            socket.try_send(&transmit).unwrap_err().kind(),
            io::ErrorKind::WouldBlock
        );
        let mut poller = socket.clone().create_io_poller();
        let mut cx = Context::from_waker(Waker::noop());
        assert!(poller.as_mut().poll_writable(&mut cx).is_pending());
        assert!(socket.take_outgoing().is_some());
        assert!(poller.as_mut().poll_writable(&mut cx).is_ready());
        socket.try_send(&transmit).unwrap();
    }
}
