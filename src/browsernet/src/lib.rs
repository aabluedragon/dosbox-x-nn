//! Browser transports for existing DOSBox-X-NN UDP listeners.
//!
//! The transport engine accepts and emits UDP packets through the caller. It
//! must never bind a second socket: native UDP, HTTP/3 WebTransport and WebRTC
//! share the listener and its externally visible port.

pub mod demux;
mod ffi;
pub mod framing;
pub mod rtc;
pub mod socket;
pub mod transport;

pub mod signaling;
