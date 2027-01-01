//! Android Auto Wireless Bluetooth RFCOMM bootstrap, SI admission, and TCP 5277 relay.
//!
//! Runs independently of CarPlay on its own background thread:
//! - Accepts the btstack AA graft bridge on `127.0.0.1:57343` (SDP UUID
//!   `4de17a00-52cb-11e6-bdf4-0800200c9a66`).
//! - Performs the Wireless Projection Protocol (WPP) RFCOMM handshake using the
//!   existing `unit.env` hotspot credentials from `control::Config`.
//! - Listens on TCP port `5277` for the phone's Android Auto Projection (AAP)
//!   socket connection.
//! - On phone TCP connect: requests SI admission via `AAW1` on
//!   `CP_SI_CONTROL` (`/tmp/carplay_si_control.sock`) so `smartphone_integrator`
//!   spawns stock `gal` with `libgal_wifi_shim.so`, then relays bytes
//!   bidirectionally between TCP `5277` and `aa-stream.sock`.

use crate::control::Config;
use crate::{HEADER_LEN, TYPE_CONNECTED, TYPE_DATA, TYPE_DISCONNECTED};
use std::io::{self, Read, Write};
use std::net::{Shutdown, SocketAddr, TcpListener, TcpStream};
#[cfg(unix)]
use std::os::unix::net::{UnixListener, UnixStream};
use std::sync::{
    Arc, Mutex,
    atomic::{AtomicBool, Ordering},
};
use std::time::{Duration, Instant};

pub const AA_BRIDGE_ADDR: &str = "127.0.0.1:57343";
pub const AA_DEFAULT_TCP_PORT: u16 = 5277;
pub const AA_DEFAULT_STREAM_SOCK: &str = "/ramdisk/var/run/pcm4-wireless/aa-stream.sock";
const AA_MAX_BRIDGE_PAYLOAD: usize = 1024;
const AA_MAX_RFCOMM_BUF: usize = 16 * 1024;
const AA_FRAME_HEADER_LEN: usize = 4;

// AAW1 control protocol to libsi_adapter.so (separate from CarPlay's SIW2 epoch).
const AA_OP_ACTIVATE: u8 = 1;
const AA_OP_STOP: u8 = 2;
const SI_OK: u32 = 0;
const SI_BUSY: u32 = 3;

// WPP Bluetooth RFCOMM Message IDs (u16 big-endian)
pub const MSG_WIFI_START_REQUEST: u16 = 1;
pub const MSG_WIFI_INFO_REQUEST: u16 = 2;
pub const MSG_WIFI_INFO_RESPONSE: u16 = 3;
pub const MSG_WIFI_VERSION_REQUEST: u16 = 4;
pub const MSG_WIFI_VERSION_RESPONSE: u16 = 5;
pub const MSG_WIFI_CONNECT_STATUS: u16 = 6;
pub const MSG_WIFI_START_RESPONSE: u16 = 7;
pub const MSG_WIFI_PING_REQUEST: u16 = 8;
pub const MSG_WIFI_PING_RESPONSE: u16 = 9;
pub const MSG_WIFI_SETUP_INFO: u16 = 11;

pub const SECURITY_MODE_WPA2_PERSONAL: u64 = 8;
pub const ACCESS_POINT_TYPE_STATIC: u64 = 0;

#[derive(Debug, Clone)]
pub struct AaConfig {
    pub ip_address: String,
    pub tcp_port: u16,
    pub ssid: String,
    pub passphrase: String,
    pub bssid: String,
    pub si_socket: String,
    pub stream_socket: String,
}

impl AaConfig {
    pub fn from_carplay_config(config: &Config) -> Self {
        let tcp_port = std::env::var("CP_AA_PORT")
            .ok()
            .and_then(|v| v.parse::<u16>().ok())
            .filter(|&p| p > 0)
            .unwrap_or(AA_DEFAULT_TCP_PORT);
        let si_socket = std::env::var("CP_SI_CONTROL")
            .ok()
            .filter(|s| !s.trim().is_empty())
            .unwrap_or_else(|| "/tmp/carplay_si_control.sock".into());
        let stream_socket = std::env::var("AA_STREAM_SOCKET")
            .ok()
            .filter(|s| !s.trim().is_empty())
            .unwrap_or_else(|| AA_DEFAULT_STREAM_SOCK.into());
        Self {
            ip_address: config.ip_address.clone(),
            tcp_port,
            ssid: config.ssid.clone(),
            passphrase: config.passphrase.clone(),
            bssid: config.device_id.trim().to_ascii_uppercase(),
            si_socket,
            stream_socket,
        }
    }
}

fn encode_varint(out: &mut Vec<u8>, mut value: u64) {
    loop {
        let byte = (value & 0x7f) as u8;
        value >>= 7;
        if value == 0 {
            out.push(byte);
            break;
        } else {
            out.push(byte | 0x80);
        }
    }
}

fn encode_varint_field(out: &mut Vec<u8>, field_num: u32, value: u64) {
    encode_varint(out, u64::from(field_num) << 3);
    encode_varint(out, value);
}

fn encode_string_field(out: &mut Vec<u8>, field_num: u32, value: &str) {
    encode_varint(out, (u64::from(field_num) << 3) | 2);
    encode_varint(out, value.len() as u64);
    out.extend_from_slice(value.as_bytes());
}

fn decode_varint(input: &[u8]) -> Option<(u64, usize)> {
    let mut result = 0u64;
    let mut shift = 0u32;
    for (idx, &b) in input.iter().enumerate() {
        if shift >= 64 {
            return None;
        }
        result |= u64::from(b & 0x7f) << shift;
        if (b & 0x80) == 0 {
            return Some((result, idx + 1));
        }
        shift += 7;
    }
    None
}

/// Extract the first varint value for `target_field` from a protobuf message.
pub fn decode_varint_field(mut input: &[u8], target_field: u32) -> Option<u64> {
    while !input.is_empty() {
        let (tag, used) = decode_varint(input)?;
        input = &input[used..];
        let field_num = (tag >> 3) as u32;
        let wire_type = (tag & 0x07) as u8;
        match wire_type {
            0 => {
                let (val, n) = decode_varint(input)?;
                input = &input[n..];
                if field_num == target_field {
                    return Some(val);
                }
            }
            1 => {
                if input.len() < 8 {
                    return None;
                }
                input = &input[8..];
            }
            2 => {
                let (len, n) = decode_varint(input)?;
                input = &input[n..];
                let len = len as usize;
                if input.len() < len {
                    return None;
                }
                input = &input[len..];
            }
            5 => {
                if input.len() < 4 {
                    return None;
                }
                input = &input[4..];
            }
            _ => return None,
        }
    }
    None
}

pub fn encode_wifi_start_request(ip_address: &str, port: u16) -> Vec<u8> {
    let mut out = Vec::with_capacity(ip_address.len() + 8);
    encode_string_field(&mut out, 1, ip_address);
    encode_varint_field(&mut out, 2, u64::from(port));
    out
}

pub fn encode_wifi_info_response(
    ssid: &str,
    key: &str,
    bssid: &str,
    security_mode: u64,
    access_point_type: u64,
) -> Vec<u8> {
    let mut out = Vec::with_capacity(ssid.len() + key.len() + bssid.len() + 16);
    encode_string_field(&mut out, 1, ssid);
    encode_string_field(&mut out, 2, key);
    encode_string_field(&mut out, 3, bssid);
    encode_varint_field(&mut out, 4, security_mode);
    encode_varint_field(&mut out, 5, access_point_type);
    out
}

pub fn encode_wifi_version_response(major: u32, minor: u32, status: u32) -> Vec<u8> {
    let mut out = Vec::with_capacity(12);
    encode_varint_field(&mut out, 1, u64::from(major));
    encode_varint_field(&mut out, 2, u64::from(minor));
    encode_varint_field(&mut out, 4, u64::from(status));
    out
}

pub fn pack_aa_frame(msg_id: u16, payload: &[u8]) -> Vec<u8> {
    let len = payload.len() as u16;
    let mut frame = Vec::with_capacity(AA_FRAME_HEADER_LEN + payload.len());
    frame.extend_from_slice(&len.to_be_bytes());
    frame.extend_from_slice(&msg_id.to_be_bytes());
    frame.extend_from_slice(payload);
    frame
}

#[derive(Default)]
pub struct AaFrameParser {
    buf: Vec<u8>,
}

impl AaFrameParser {
    pub fn clear(&mut self) {
        self.buf.clear();
    }

    pub fn push(&mut self, data: &[u8]) -> Vec<(u16, Vec<u8>)> {
        self.buf.extend_from_slice(data);
        let mut frames = Vec::new();
        while self.buf.len() >= AA_FRAME_HEADER_LEN {
            let len = u16::from_be_bytes([self.buf[0], self.buf[1]]) as usize;
            if len > AA_MAX_RFCOMM_BUF {
                eprintln!("[aa-bt] invalid RFCOMM frame length={len}; clearing buffer");
                self.buf.clear();
                break;
            }
            if self.buf.len() < AA_FRAME_HEADER_LEN + len {
                break;
            }
            let msg_id = u16::from_be_bytes([self.buf[2], self.buf[3]]);
            let payload = self.buf[AA_FRAME_HEADER_LEN..AA_FRAME_HEADER_LEN + len].to_vec();
            self.buf.drain(..AA_FRAME_HEADER_LEN + len);
            frames.push((msg_id, payload));
        }
        if self.buf.len() > AA_MAX_RFCOMM_BUF {
            self.buf.clear();
        }
        frames
    }
}

fn msg_name(id: u16) -> &'static str {
    match id {
        MSG_WIFI_START_REQUEST => "WifiStartRequest",
        MSG_WIFI_INFO_REQUEST => "WifiInfoRequest",
        MSG_WIFI_INFO_RESPONSE => "WifiInfoResponse",
        MSG_WIFI_VERSION_REQUEST => "WifiVersionRequest",
        MSG_WIFI_VERSION_RESPONSE => "WifiVersionResponse",
        MSG_WIFI_CONNECT_STATUS => "WifiConnectStatus",
        MSG_WIFI_START_RESPONSE => "WifiStartResponse",
        MSG_WIFI_PING_REQUEST => "WifiPingRequest",
        MSG_WIFI_PING_RESPONSE => "WifiPingResponse",
        MSG_WIFI_SETUP_INFO => "WifiSetupInfo",
        _ => "Unknown",
    }
}

fn peer_key_from_bytes(data: &[u8]) -> String {
    if data.len() == 6 && data.iter().any(|&b| b != 0) {
        let mut s = String::with_capacity(15);
        s.push_str("aa:");
        for b in data.iter().rev() {
            use std::fmt::Write as _;
            let _ = write!(&mut s, "{b:02X}");
        }
        s
    } else {
        "aa:000000000001".into()
    }
}

fn write_bridge_frame(
    stream: &mut impl Write,
    kind: u8,
    generation: u32,
    data: &[u8],
) -> io::Result<()> {
    let mut header = [0u8; HEADER_LEN];
    header[0] = kind;
    header[1] = 0;
    let len = data.len() as u16;
    header[2..4].copy_from_slice(&len.to_le_bytes());
    header[4..8].copy_from_slice(&generation.to_le_bytes());
    stream.write_all(&header)?;
    if !data.is_empty() {
        stream.write_all(data)?;
    }
    Ok(())
}

fn send_aa_message(
    stream: &mut impl Write,
    generation: u32,
    msg_id: u16,
    payload: &[u8],
) -> io::Result<()> {
    let raw = pack_aa_frame(msg_id, payload);
    for chunk in raw.chunks(AA_MAX_BRIDGE_PAYLOAD) {
        write_bridge_frame(stream, TYPE_DATA, generation, chunk)?;
    }
    Ok(())
}

fn handle_aa_frame(
    stream: &mut impl Write,
    generation: u32,
    config: &AaConfig,
    msg_id: u16,
    payload: &[u8],
) -> io::Result<()> {
    match msg_id {
        MSG_WIFI_INFO_REQUEST => {
            let reply = encode_wifi_info_response(
                &config.ssid,
                &config.passphrase,
                &config.bssid,
                SECURITY_MODE_WPA2_PERSONAL,
                ACCESS_POINT_TYPE_STATIC,
            );
            eprintln!(
                "[aa-bt] rx WifiInfoRequest -> tx WifiInfoResponse (ssid_len={} key_len={} bssid_len={} sec=WPA2_PERSONAL ap=STATIC)",
                config.ssid.len(),
                config.passphrase.len(),
                config.bssid.len()
            );
            send_aa_message(stream, generation, MSG_WIFI_INFO_RESPONSE, &reply)?;
        }
        MSG_WIFI_VERSION_REQUEST => {
            let major = decode_varint_field(payload, 1).unwrap_or(0);
            let minor = decode_varint_field(payload, 2).unwrap_or(0);
            let reply = encode_wifi_version_response(1, 1, 0);
            eprintln!(
                "[aa-bt] rx WifiVersionRequest ({major}.{minor}) -> tx WifiVersionResponse (1.1 status=0)"
            );
            send_aa_message(stream, generation, MSG_WIFI_VERSION_RESPONSE, &reply)?;
        }
        MSG_WIFI_START_RESPONSE => {
            let status = decode_varint_field(payload, 1);
            eprintln!(
                "[aa-bt] rx WifiStartResponse status={:?} (len={})",
                status,
                payload.len()
            );
        }
        MSG_WIFI_CONNECT_STATUS => {
            let status = decode_varint_field(payload, 1);
            eprintln!(
                "[aa-bt] rx WifiConnectStatus status={:?} (len={})",
                status,
                payload.len()
            );
        }
        MSG_WIFI_PING_REQUEST => {
            eprintln!("[aa-bt] rx WifiPingRequest (len={}) -> tx WifiPingResponse", payload.len());
            send_aa_message(stream, generation, MSG_WIFI_PING_RESPONSE, payload)?;
        }
        _ => {
            eprintln!(
                "[aa-bt] rx {} (id={} len={})",
                msg_name(msg_id),
                msg_id,
                payload.len()
            );
        }
    }
    Ok(())
}

fn format_hex_preview(bytes: &[u8]) -> String {
    let mut out = String::with_capacity(bytes.len() * 3);
    for (i, b) in bytes.iter().take(24).enumerate() {
        if i > 0 {
            out.push(' ');
        }
        use std::fmt::Write as _;
        let _ = write!(&mut out, "{b:02x}");
    }
    out
}

#[cfg(unix)]
fn send_aa_si_request(si_socket: &str, op: u8, key: &str, name: &str) -> io::Result<(u32, u32, u32)> {
    let mut frame = [0u8; 128];
    frame[0..4].copy_from_slice(b"AAW1");
    frame[4] = op;
    let kb = key.as_bytes();
    let klen = kb.len().min(31);
    frame[5..5 + klen].copy_from_slice(&kb[..klen]);
    let nb = name.as_bytes();
    let nlen = nb.len().min(90);
    frame[37..37 + nlen].copy_from_slice(&nb[..nlen]);

    let mut sock = UnixStream::connect(si_socket)?;
    sock.set_read_timeout(Some(Duration::from_secs(3)))?;
    sock.set_write_timeout(Some(Duration::from_secs(2)))?;
    sock.write_all(&frame)?;
    let mut reply = [0u8; 64];
    sock.read_exact(&mut reply)?;
    if &reply[0..4] != b"AAR1" {
        return Err(io::Error::new(io::ErrorKind::InvalidData, "bad AAR1 reply magic"));
    }
    let result = u32::from_le_bytes([reply[8], reply[9], reply[10], reply[11]]);
    let device_id = u32::from_le_bytes([reply[12], reply[13], reply[14], reply[15]]);
    let child_pid = u32::from_le_bytes([reply[28], reply[29], reply[30], reply[31]]);
    Ok((result, device_id, child_pid))
}

#[cfg(unix)]
fn relay_session(
    mut phone_tcp: TcpStream,
    peer: SocketAddr,
    config: AaConfig,
    peer_key: String,
    active_flag: Arc<AtomicBool>,
) {
    struct ClearActive(Arc<AtomicBool>);
    impl Drop for ClearActive {
        fn drop(&mut self) {
            self.0.store(false, Ordering::Release);
        }
    }
    let _guard = ClearActive(active_flag);

    let _ = phone_tcp.set_nodelay(true);
    let _ = phone_tcp.set_read_timeout(Some(Duration::from_secs(3)));
    eprintln!(
        "[aa-wifi] phone connected on TCP {} (peer_port={})",
        phone_tcp.local_addr().map(|a| a.port()).unwrap_or(AA_DEFAULT_TCP_PORT),
        peer.port()
    );

    // Capture and buffer the phone's first AAP frame bytes so diagnostics work
    // even before gal connects, without losing any bytes during handoff.
    let mut initial = [0u8; 64];
    let initial_len = match phone_tcp.read(&mut initial) {
        Ok(0) => {
            eprintln!("[aa-wifi] peer closed before sending AAP header");
            return;
        }
        Ok(n) => {
            let preview = format_hex_preview(&initial[..n]);
            eprintln!("[aa-wifi] phase1 probe SUCCESS: rx {n} bytes AAP header=[{preview}]");
            n
        }
        Err(e)
            if matches!(
                e.kind(),
                io::ErrorKind::WouldBlock | io::ErrorKind::TimedOut
            ) =>
        {
            eprintln!("[aa-wifi] no initial AAP bytes within 3s; continuing to SI");
            0
        }
        Err(e) => {
            eprintln!("[aa-wifi] initial read failed: {e}");
            return;
        }
    };

    if std::env::var_os("CP_AA_PROBE_ONLY").as_deref() == Some(std::ffi::OsStr::new("1")) {
        eprintln!("[aa-wifi] CP_AA_PROBE_ONLY=1; skipping SI GAL launch");
        return;
    }

    // Bind aa-stream.sock BEFORE asking SI to launch gal so the shim connects immediately.
    let _ = std::fs::remove_file(&config.stream_socket);
    if let Some(parent) = std::path::Path::new(&config.stream_socket).parent() {
        let _ = std::fs::create_dir_all(parent);
    }
    let stream_listener = match UnixListener::bind(&config.stream_socket) {
        Ok(l) => {
            let _ = l.set_nonblocking(true);
            #[cfg(unix)]
            {
                use std::os::unix::fs::PermissionsExt;
                let _ = std::fs::set_permissions(
                    &config.stream_socket,
                    std::fs::Permissions::from_mode(0o666),
                );
            }
            l
        }
        Err(e) => {
            eprintln!("[aa-wifi] bind {} failed: {e}", config.stream_socket);
            return;
        }
    };

    // Admit & launch wireless GAL via libsi_adapter.so (retries while HMI settles).
    let start = Instant::now();
    let mut admitted = false;
    while start.elapsed() < Duration::from_secs(15) {
        match send_aa_si_request(&config.si_socket, AA_OP_ACTIVATE, &peer_key, "Android Auto") {
            Ok((SI_OK, dev_id, pid)) => {
                eprintln!("[aa-si] GAL admitted device={dev_id} child_pid={pid}");
                admitted = true;
                break;
            }
            Ok((SI_BUSY, dev_id, _)) => {
                eprintln!("[aa-si] GAL settling/busy device={dev_id}; retrying in 500ms");
                std::thread::sleep(Duration::from_millis(500));
            }
            Ok((res, dev_id, _)) => {
                eprintln!("[aa-si] GAL activate refused result={res} device={dev_id}");
                break;
            }
            Err(e) => {
                eprintln!("[aa-si] AAW1 connect failed ({}): {e}", config.si_socket);
                break;
            }
        }
    }
    if !admitted {
        let _ = std::fs::remove_file(&config.stream_socket);
        return;
    }

    // Wait up to 15s for libgal_wifi_shim.so inside stock gal to connect.
    let wait_start = Instant::now();
    let mut gal_sock = loop {
        match stream_listener.accept() {
            Ok((s, _)) => break s,
            Err(e) if e.kind() == io::ErrorKind::WouldBlock => {
                if wait_start.elapsed() >= Duration::from_secs(15) {
                    eprintln!("[aa-wifi] timed out waiting for gal shim on {}", config.stream_socket);
                    let _ = send_aa_si_request(&config.si_socket, AA_OP_STOP, &peer_key, "Android Auto");
                    let _ = std::fs::remove_file(&config.stream_socket);
                    return;
                }
                std::thread::sleep(Duration::from_millis(50));
            }
            Err(e) => {
                eprintln!("[aa-wifi] aa-stream.sock accept error: {e}");
                let _ = send_aa_si_request(&config.si_socket, AA_OP_STOP, &peer_key, "Android Auto");
                let _ = std::fs::remove_file(&config.stream_socket);
                return;
            }
        }
    };
    drop(stream_listener);
    let _ = gal_sock.set_nonblocking(false);
    let _ = gal_sock.set_read_timeout(None);
    let _ = phone_tcp.set_read_timeout(None);
    eprintln!("[aa-wifi] gal shim connected -> starting bidirectional AAP relay");

    if initial_len > 0 {
        if let Err(e) = gal_sock.write_all(&initial[..initial_len]) {
            eprintln!("[aa-wifi] failed forwarding initial AAP header to gal: {e}");
            let _ = send_aa_si_request(&config.si_socket, AA_OP_STOP, &peer_key, "Android Auto");
            let _ = std::fs::remove_file(&config.stream_socket);
            return;
        }
    }

    let mut tcp_tx = match phone_tcp.try_clone() {
        Ok(s) => s,
        Err(e) => {
            eprintln!("[aa-wifi] tcp clone failed: {e}");
            let _ = send_aa_si_request(&config.si_socket, AA_OP_STOP, &peer_key, "Android Auto");
            let _ = std::fs::remove_file(&config.stream_socket);
            return;
        }
    };
    let mut gal_rx = match gal_sock.try_clone() {
        Ok(s) => s,
        Err(e) => {
            eprintln!("[aa-wifi] gal socket clone failed: {e}");
            let _ = send_aa_si_request(&config.si_socket, AA_OP_STOP, &peer_key, "Android Auto");
            let _ = std::fs::remove_file(&config.stream_socket);
            return;
        }
    };

    // Thread A: phone TCP 5277 -> gal shim
    let t_p2g = std::thread::Builder::new().name("aa-p2g".into()).spawn(move || {
        let mut buf = vec![0u8; 16384];
        let mut total: u64 = initial_len as u64;
        let mut next_log: u64 = 512 * 1024;
        loop {
            match phone_tcp.read(&mut buf) {
                Ok(0) => {
                    eprintln!("[aa-wifi] phone->gal EOF (total={total} bytes)");
                    break;
                }
                Ok(n) => {
                    if let Err(e) = gal_sock.write_all(&buf[..n]) {
                        eprintln!("[aa-wifi] phone->gal write error: {e} (total={total})");
                        break;
                    }
                    total += n as u64;
                    if total >= next_log {
                        eprintln!("[aa-wifi] relay phone->gal total={total} bytes");
                        next_log += 512 * 1024;
                    }
                }
                Err(e) if e.kind() == io::ErrorKind::Interrupted => continue,
                Err(e) => {
                    eprintln!("[aa-wifi] phone->gal read error: {e} (total={total})");
                    break;
                }
            }
        }
        let _ = gal_sock.shutdown(Shutdown::Both);
        let _ = phone_tcp.shutdown(Shutdown::Both);
    });

    // Thread B: gal shim -> phone TCP 5277
    let mut buf = vec![0u8; 16384];
    let mut total: u64 = 0;
    let mut next_log: u64 = 512 * 1024;
    loop {
        match gal_rx.read(&mut buf) {
            Ok(0) => {
                eprintln!("[aa-wifi] gal->phone EOF (total={total} bytes)");
                break;
            }
            Ok(n) => {
                if let Err(e) = tcp_tx.write_all(&buf[..n]) {
                    eprintln!("[aa-wifi] gal->phone write error: {e} (total={total})");
                    break;
                }
                total += n as u64;
                if total >= next_log {
                    eprintln!("[aa-wifi] relay gal->phone total={total} bytes");
                    next_log += 512 * 1024;
                }
            }
            Err(e) if e.kind() == io::ErrorKind::Interrupted => continue,
            Err(e) => {
                eprintln!("[aa-wifi] gal->phone read error: {e} (total={total})");
                break;
            }
        }
    }
    let _ = tcp_tx.shutdown(Shutdown::Both);
    let _ = gal_rx.shutdown(Shutdown::Both);
    if let Ok(h) = t_p2g {
        let _ = h.join();
    }

    let _ = send_aa_si_request(&config.si_socket, AA_OP_STOP, &peer_key, "Android Auto");
    let _ = std::fs::remove_file(&config.stream_socket);
    eprintln!("[aa-wifi] session ended cleanly");
}

#[cfg(not(unix))]
fn relay_session(
    _phone_tcp: TcpStream,
    _peer: SocketAddr,
    _config: AaConfig,
    _peer_key: String,
    active_flag: Arc<AtomicBool>,
) {
    active_flag.store(false, Ordering::Release);
}

struct BridgeReader {
    buf: Vec<u8>,
}

impl BridgeReader {
    fn new() -> Self {
        Self {
            buf: Vec::with_capacity(2048),
        }
    }

    fn read_available(&mut self, stream: &mut TcpStream) -> io::Result<Option<Vec<(u8, u32, Vec<u8>)>>> {
        let mut tmp = [0u8; 1024];
        match stream.read(&mut tmp) {
            Ok(0) => return Ok(None),
            Ok(n) => self.buf.extend_from_slice(&tmp[..n]),
            Err(e)
                if matches!(
                    e.kind(),
                    io::ErrorKind::WouldBlock | io::ErrorKind::TimedOut | io::ErrorKind::Interrupted
                ) => {}
            Err(e) => return Err(e),
        }
        let mut out = Vec::new();
        while self.buf.len() >= HEADER_LEN {
            let kind = self.buf[0];
            let reserved = self.buf[1];
            let len = u16::from_le_bytes([self.buf[2], self.buf[3]]) as usize;
            let generation = u32::from_le_bytes([self.buf[4], self.buf[5], self.buf[6], self.buf[7]]);
            if reserved != 0 || len > AA_MAX_BRIDGE_PAYLOAD {
                return Err(io::Error::new(
                    io::ErrorKind::InvalidData,
                    format!("bad AA bridge header kind={kind} reserved={reserved} len={len}"),
                ));
            }
            if self.buf.len() < HEADER_LEN + len {
                break;
            }
            let data = self.buf[HEADER_LEN..HEADER_LEN + len].to_vec();
            self.buf.drain(..HEADER_LEN + len);
            out.push((kind, generation, data));
        }
        Ok(Some(out))
    }
}

pub fn run_loop(
    bridge_listener: TcpListener,
    tcp_listener: Option<TcpListener>,
    config: AaConfig,
    stop: Arc<AtomicBool>,
) {
    let _ = bridge_listener.set_nonblocking(true);
    if let Some(ref l) = tcp_listener {
        let _ = l.set_nonblocking(true);
    }

    let mut bridge: Option<(TcpStream, BridgeReader)> = None;
    let mut active_gen: Option<u32> = None;
    let mut parser = AaFrameParser::default();
    let last_peer_key = Arc::new(Mutex::new("aa:000000000001".to_string()));
    let session_active = Arc::new(AtomicBool::new(false));

    while !stop.load(Ordering::Acquire) {
        if let Some(ref l) = tcp_listener {
            match l.accept() {
                Ok((stream, peer)) => {
                    if session_active.compare_exchange(false, true, Ordering::AcqRel, Ordering::Acquire).is_ok() {
                        let cfg = config.clone();
                        let pkey = last_peer_key.lock().map(|g| g.clone()).unwrap_or_else(|_| "aa:000000000001".into());
                        let flag = Arc::clone(&session_active);
                        if std::thread::Builder::new()
                            .name("aa-session".into())
                            .spawn(move || relay_session(stream, peer, cfg, pkey, flag))
                            .is_err()
                        {
                            session_active.store(false, Ordering::Release);
                        }
                    } else {
                        eprintln!("[aa-wifi] rejecting extra TCP 5277 connection while session active");
                        drop(stream);
                    }
                }
                Err(e) if e.kind() == io::ErrorKind::WouldBlock => {}
                Err(e) => {
                    eprintln!("[aa-wifi] TCP accept error: {e}");
                }
            }
        }

        if bridge.is_none() {
            match bridge_listener.accept() {
                Ok((stream, _)) => {
                    let _ = stream.set_nodelay(true);
                    let _ = stream.set_nonblocking(true);
                    eprintln!("[aa-bt] graft bridge connected");
                    active_gen = None;
                    parser.clear();
                    bridge = Some((stream, BridgeReader::new()));
                }
                Err(e) if e.kind() == io::ErrorKind::WouldBlock => {}
                Err(e) => {
                    eprintln!("[aa-bt] bridge accept error: {e}");
                }
            }
        }

        if let Some((ref mut stream, ref mut reader)) = bridge {
            match reader.read_available(stream) {
                Ok(None) => {
                    eprintln!("[aa-bt] graft bridge closed");
                    bridge = None;
                    active_gen = None;
                    parser.clear();
                }
                Err(e) => {
                    eprintln!("[aa-bt] graft bridge error: {e}");
                    bridge = None;
                    active_gen = None;
                    parser.clear();
                }
                Ok(Some(frames)) => {
                    let mut failed = false;
                    for (kind, generation, data) in frames {
                        match kind {
                            TYPE_CONNECTED => {
                                active_gen = Some(generation);
                                parser.clear();
                                let pkey = peer_key_from_bytes(&data);
                                if let Ok(mut g) = last_peer_key.lock() {
                                    *g = pkey;
                                }
                                eprintln!(
                                    "[aa-bt] rfcomm connected gen={generation} peer_len={} -> tx WifiStartRequest (port={})",
                                    data.len(),
                                    config.tcp_port
                                );
                                let req = encode_wifi_start_request(&config.ip_address, config.tcp_port);
                                if let Err(e) = send_aa_message(
                                    stream,
                                    generation,
                                    MSG_WIFI_START_REQUEST,
                                    &req,
                                ) {
                                    eprintln!("[aa-bt] failed sending WifiStartRequest: {e}");
                                    failed = true;
                                    break;
                                }
                            }
                            TYPE_DISCONNECTED => {
                                eprintln!("[aa-bt] rfcomm disconnected gen={generation}");
                                if active_gen == Some(generation) {
                                    active_gen = None;
                                    parser.clear();
                                }
                            }
                            TYPE_DATA => {
                                if active_gen != Some(generation) {
                                    continue;
                                }
                                for (msg_id, payload) in parser.push(&data) {
                                    if let Err(e) = handle_aa_frame(
                                        stream,
                                        generation,
                                        &config,
                                        msg_id,
                                        &payload,
                                    ) {
                                        eprintln!("[aa-bt] failed replying to msg {msg_id}: {e}");
                                        failed = true;
                                        break;
                                    }
                                }
                                if failed {
                                    break;
                                }
                            }
                            _ => {}
                        }
                    }
                    if failed {
                        bridge = None;
                        active_gen = None;
                        parser.clear();
                    }
                }
            }
        }

        std::thread::sleep(Duration::from_millis(20));
    }
}

pub fn start_background(config: &Config) {
    if std::env::var_os("CP_AA_WIRELESS_DISABLED").as_deref() == Some(std::ffi::OsStr::new("1")) {
        eprintln!("[aa-bt] disabled by CP_AA_WIRELESS_DISABLED=1");
        return;
    }
    let aa_config = AaConfig::from_carplay_config(config);
    let bridge_listener = match TcpListener::bind(AA_BRIDGE_ADDR) {
        Ok(l) => {
            eprintln!("[aa-bt] listening on {AA_BRIDGE_ADDR}");
            l
        }
        Err(e) => {
            eprintln!("[aa-bt] bind {AA_BRIDGE_ADDR} failed (AA wireless inactive): {e}");
            return;
        }
    };
    let tcp_addr = format!("0.0.0.0:{}", aa_config.tcp_port);
    let tcp_listener = match TcpListener::bind(&tcp_addr) {
        Ok(l) => {
            eprintln!("[aa-wifi] listening on {tcp_addr}");
            Some(l)
        }
        Err(e) => {
            eprintln!("[aa-wifi] bind {tcp_addr} failed (continuing with BT handshake only): {e}");
            None
        }
    };
    let stop = Arc::new(AtomicBool::new(false));
    if let Err(e) = std::thread::Builder::new()
        .name("aa-wireless".into())
        .spawn(move || run_loop(bridge_listener, tcp_listener, aa_config, stop))
    {
        eprintln!("[aa-bt] failed to spawn aa-wireless thread: {e}");
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn encodes_wifi_start_request_wire_format() {
        let payload = encode_wifi_start_request("10.173.189.1", 5277);
        let mut expected = vec![0x0a, 12];
        expected.extend_from_slice(b"10.173.189.1");
        expected.extend_from_slice(&[0x10, 0x9d, 0x29]);
        assert_eq!(payload, expected);
    }

    #[test]
    fn encodes_wifi_info_response_wire_format() {
        let payload = encode_wifi_info_response(
            "PCM4_AP",
            "secret123",
            "AA:BB:CC:DD:EE:FF",
            SECURITY_MODE_WPA2_PERSONAL,
            ACCESS_POINT_TYPE_STATIC,
        );
        let mut expected = Vec::new();
        expected.extend_from_slice(&[0x0a, 7]);
        expected.extend_from_slice(b"PCM4_AP");
        expected.extend_from_slice(&[0x12, 9]);
        expected.extend_from_slice(b"secret123");
        expected.extend_from_slice(&[0x1a, 17]);
        expected.extend_from_slice(b"AA:BB:CC:DD:EE:FF");
        expected.extend_from_slice(&[0x20, 8]);
        expected.extend_from_slice(&[0x28, 0]);
        assert_eq!(payload, expected);
    }

    #[test]
    fn decodes_status_varint_field() {
        assert_eq!(decode_varint_field(&[0x08, 0x00], 1), Some(0));
        assert_eq!(decode_varint_field(&[0x08, 0x03], 1), Some(3));
        assert_eq!(decode_varint_field(&[0x0a, 0x02, b'o', b'k', 0x10, 0x2a], 2), Some(42));
    }

    #[test]
    fn reassembles_fragmented_rfcomm_frames() {
        let f1 = pack_aa_frame(MSG_WIFI_INFO_REQUEST, &[]);
        let f2 = pack_aa_frame(MSG_WIFI_START_RESPONSE, &[0x08, 0x00]);
        let mut stream = Vec::new();
        stream.extend_from_slice(&f1);
        stream.extend_from_slice(&f2);

        let mut parser = AaFrameParser::default();
        let mut parsed = Vec::new();
        for b in &stream {
            parsed.extend(parser.push(&[*b]));
        }
        assert_eq!(
            parsed,
            vec![
                (MSG_WIFI_INFO_REQUEST, vec![]),
                (MSG_WIFI_START_RESPONSE, vec![0x08, 0x00]),
            ]
        );
    }

    #[test]
    fn formats_peer_key_with_aa_prefix() {
        assert_eq!(peer_key_from_bytes(&[0x11, 0x22, 0x33, 0x44, 0x55, 0x66]), "aa:665544332211");
        assert_eq!(peer_key_from_bytes(&[]), "aa:000000000001");
    }

    #[cfg(unix)]
    #[test]
    fn end_to_end_mock_graft_si_and_bidirectional_relay() {
        let tag = std::time::SystemTime::now()
            .duration_since(std::time::UNIX_EPOCH)
            .unwrap()
            .as_nanos();
        let si_path = format!("/tmp/test-aa-si-{tag}.sock");
        let stream_path = format!("/tmp/test-aa-stream-{tag}.sock");
        let _ = std::fs::remove_file(&si_path);
        let _ = std::fs::remove_file(&stream_path);

        // Mock SI AAW1 server: returns SI_BUSY once (HMI settle), then SI_OK, then handles STOP.
        let si_listener = UnixListener::bind(&si_path).unwrap();
        let si_thread = std::thread::spawn(move || {
            let mut activates = 0u32;
            let mut stopped = false;
            while !stopped {
                let (mut s, _) = si_listener.accept().unwrap();
                let mut req = [0u8; 128];
                s.read_exact(&mut req).unwrap();
                assert_eq!(&req[0..4], b"AAW1");
                let op = req[4];
                let mut rep = [0u8; 64];
                rep[0..4].copy_from_slice(b"AAR1");
                rep[4] = op;
                let res = if op == AA_OP_ACTIVATE {
                    activates += 1;
                    assert!(req[5..8].eq(b"aa:"));
                    if activates == 1 { SI_BUSY } else { SI_OK }
                } else {
                    stopped = true;
                    SI_OK
                };
                rep[8..12].copy_from_slice(&res.to_le_bytes());
                rep[12..16].copy_from_slice(&7u32.to_le_bytes());
                s.write_all(&rep).unwrap();
            }
            activates
        });

        let bridge_listener = TcpListener::bind("127.0.0.1:0").unwrap();
        let bridge_addr = bridge_listener.local_addr().unwrap();
        let tcp_listener = TcpListener::bind("127.0.0.1:0").unwrap();
        let tcp_addr = tcp_listener.local_addr().unwrap();

        let cfg = AaConfig {
            ip_address: "127.0.0.1".into(),
            tcp_port: tcp_addr.port(),
            ssid: "Porsche_WLAN_TEST".into(),
            passphrase: "test-password".into(),
            bssid: "11:22:33:44:55:66".into(),
            si_socket: si_path.clone(),
            stream_socket: stream_path.clone(),
        };
        let stop = Arc::new(AtomicBool::new(false));
        let stop_bg = Arc::clone(&stop);
        let handle = std::thread::spawn(move || {
            run_loop(bridge_listener, Some(tcp_listener), cfg, stop_bg);
        });

        // BT RFCOMM handshake
        let mut graft = TcpStream::connect(bridge_addr).unwrap();
        graft.set_read_timeout(Some(Duration::from_secs(2))).unwrap();
        write_bridge_frame(&mut graft, TYPE_CONNECTED, 1, &[1, 2, 3, 4, 5, 6]).unwrap();

        let mut hdr = [0u8; HEADER_LEN];
        graft.read_exact(&mut hdr).unwrap();
        let blen = u16::from_le_bytes([hdr[2], hdr[3]]) as usize;
        let mut bdata = vec![0u8; blen];
        graft.read_exact(&mut bdata).unwrap();
        let mut phone_parser = AaFrameParser::default();
        assert_eq!(phone_parser.push(&bdata)[0].0, MSG_WIFI_START_REQUEST);

        let info_req = pack_aa_frame(MSG_WIFI_INFO_REQUEST, &[]);
        write_bridge_frame(&mut graft, TYPE_DATA, 1, &info_req).unwrap();
        graft.read_exact(&mut hdr).unwrap();
        let blen = u16::from_le_bytes([hdr[2], hdr[3]]) as usize;
        let mut bdata = vec![0u8; blen];
        graft.read_exact(&mut bdata).unwrap();
        assert_eq!(phone_parser.push(&bdata)[0].0, MSG_WIFI_INFO_RESPONSE);

        // Phone connects TCP 5277 and sends initial AAP VersionRequest
        let mut phone_tcp = TcpStream::connect(tcp_addr).unwrap();
        phone_tcp.set_read_timeout(Some(Duration::from_secs(5))).unwrap();
        let aap_req = [0x00, 0x03, 0x00, 0x06, 0x00, 0x01, 0x00, 0x01, 0x00, 0x06];
        phone_tcp.write_all(&aap_req).unwrap();

        // Mock gal shim connects to aa-stream.sock after SI activates it
        let mut gal = loop {
            match UnixStream::connect(&stream_path) {
                Ok(s) => break s,
                Err(_) => std::thread::sleep(Duration::from_millis(50)),
            }
        };
        gal.set_read_timeout(Some(Duration::from_secs(5))).unwrap();
        let mut rx = [0u8; 10];
        gal.read_exact(&mut rx).unwrap();
        assert_eq!(rx, aap_req);

        // Gal replies back to phone
        let aap_rep = b"GAL-REPLY!";
        gal.write_all(aap_rep).unwrap();
        let mut p_rx = [0u8; 10];
        phone_tcp.read_exact(&mut p_rx).unwrap();
        assert_eq!(&p_rx, aap_rep);

        // Close streams -> daemon must send AA_OP_STOP
        drop(gal);
        drop(phone_tcp);
        let activates = si_thread.join().unwrap();
        assert_eq!(activates, 2);

        write_bridge_frame(&mut graft, TYPE_DISCONNECTED, 1, &[]).unwrap();
        drop(graft);
        stop.store(true, Ordering::Release);
        handle.join().unwrap();
        let _ = std::fs::remove_file(&si_path);
        let _ = std::fs::remove_file(&stream_path);
    }
}
