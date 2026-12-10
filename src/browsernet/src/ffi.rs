//! Small, versioned C ABI. IP integers are in host byte order (127.0.0.1 is
//! 0x7f000001); the C++ adapter converts SDL_net's network-order addresses.
use crate::transport::{Engine, Mode};
use std::cell::RefCell;
use std::ffi::{CStr, CString, c_char};
use std::net::{Ipv4Addr, SocketAddr};
use std::ptr;
use std::sync::OnceLock;
use tokio::runtime::Runtime;

static RUNTIME: OnceLock<Result<Runtime, String>> = OnceLock::new();
thread_local! { static ERROR: RefCell<CString> = RefCell::new(CString::default()); }

fn error(message: &str) {
    ERROR.with(|e| *e.borrow_mut() = CString::new(message.replace('\0', " ")).unwrap_or_default());
}

#[unsafe(no_mangle)]
pub extern "C" fn nnweb_api_version() -> u32 {
    1
}

#[unsafe(no_mangle)]
pub extern "C" fn nnweb_last_error() -> *const c_char {
    ERROR.with(|e| e.borrow().as_ptr())
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn nnweb_create(port: u16, mode: u32, origins: *const c_char) -> *mut Engine {
    let mode = match mode {
        0 => Mode::Ipx,
        1 => Mode::Streamnet,
        2 => Mode::Rollback,
        3 => Mode::Serial,
        _ => {
            error("unknown browser network mode");
            return ptr::null_mut();
        }
    };
    let origins = if origins.is_null() {
        vec![]
    } else {
        unsafe { CStr::from_ptr(origins) }
            .to_string_lossy()
            .split(',')
            .map(str::trim)
            .filter(|s| !s.is_empty())
            .map(String::from)
            .collect()
    };
    let runtime = RUNTIME.get_or_init(|| {
        tokio::runtime::Builder::new_multi_thread()
            .worker_threads(2)
            .enable_all()
            .build()
            .map_err(|e| e.to_string())
    });
    let runtime = match runtime {
        Ok(r) => r,
        Err(e) => {
            error(e);
            return ptr::null_mut();
        }
    };
    let _guard = runtime.enter();
    match Engine::new(
        SocketAddr::from((Ipv4Addr::UNSPECIFIED, port)),
        mode,
        origins,
    ) {
        Ok(engine) => Box::into_raw(Box::new(engine)),
        Err(e) => {
            error(&e);
            ptr::null_mut()
        }
    }
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn nnweb_destroy(engine: *mut Engine) {
    if !engine.is_null() {
        drop(unsafe { Box::from_raw(engine) });
    }
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn nnweb_certificate_hash(engine: *const Engine, out: *mut u8) {
    if !engine.is_null() && !out.is_null() {
        unsafe {
            ptr::copy_nonoverlapping((*engine).certificate_hash.as_ptr(), out, 32);
        }
    }
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn nnweb_feed(
    engine: *const Engine,
    host: u32,
    port: u16,
    data: *const u8,
    size: usize,
) -> i32 {
    if engine.is_null() || data.is_null() || size > 65535 {
        return 0;
    }
    let source = SocketAddr::from((Ipv4Addr::from(host), port));
    unsafe { (*engine).feed(source, std::slice::from_raw_parts(data, size)) as i32 }
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn nnweb_network_receive(
    engine: *const Engine,
    host: *mut u32,
    port: *mut u16,
    out: *mut u8,
    capacity: usize,
) -> i32 {
    if engine.is_null() || host.is_null() || port.is_null() || out.is_null() {
        return -1;
    }
    let Some(packet) = (unsafe { &*engine }).socket.take_outgoing() else {
        return 0;
    };
    let SocketAddr::V4(address) = packet.address else {
        return -1;
    };
    if packet.data.len() > capacity {
        return -1;
    }
    unsafe {
        *host = u32::from(*address.ip());
        *port = address.port();
        ptr::copy_nonoverlapping(packet.data.as_ptr(), out, packet.data.len());
    }
    packet.data.len() as i32
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn nnweb_receive(
    engine: *const Engine,
    peer: *mut u32,
    out: *mut u8,
    capacity: usize,
) -> i32 {
    if engine.is_null() || peer.is_null() || out.is_null() {
        return -1;
    }
    let Some(packet) = (unsafe { &*engine }).receive() else {
        return 0;
    };
    if packet.data.len() > capacity {
        return -1;
    }
    unsafe {
        *peer = packet.peer;
        ptr::copy_nonoverlapping(packet.data.as_ptr(), out, packet.data.len());
    }
    packet.data.len() as i32
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn nnweb_send(
    engine: *const Engine,
    peer: u32,
    data: *const u8,
    size: usize,
) -> i32 {
    if engine.is_null() || data.is_null() || size > crate::framing::MAX_PACKET {
        return 0;
    }
    unsafe { (*engine).send(peer, std::slice::from_raw_parts(data, size)) as i32 }
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn nnweb_accept(engine: *const Engine) -> u32 {
    if engine.is_null() {
        return 0;
    }
    unsafe { (*engine).accept().unwrap_or(0) }
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn nnweb_alive(engine: *const Engine, peer: u32) -> i32 {
    if engine.is_null() {
        return 0;
    }
    unsafe { (*engine).alive(peer) as i32 }
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn nnweb_disconnect(engine: *const Engine, peer: u32) {
    if !engine.is_null() {
        unsafe {
            (*engine).disconnect(peer);
        }
    }
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn nnweb_peer_address(
    engine: *const Engine,
    peer: u32,
    host: *mut u32,
    port: *mut u16,
) -> i32 {
    if engine.is_null() || host.is_null() || port.is_null() {
        return 0;
    }
    let Some(address) = (unsafe { &*engine }).peer_address(peer) else {
        return 0;
    };
    let (ip, p) = match address {
        SocketAddr::V4(a) => (*a.ip(), a.port()),
        SocketAddr::V6(a) => {
            let Some(ip) = a.ip().to_ipv4_mapped() else {
                return 0;
            };
            (ip, a.port())
        }
    };
    unsafe {
        *host = u32::from(ip);
        *port = p;
    }
    1
}
