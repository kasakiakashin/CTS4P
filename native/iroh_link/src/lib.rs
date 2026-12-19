//! CTS4P iroh link: a tiny C ABI that tunnels the existing CTS4P TCP protocol
//! (4-byte length-prefixed frames, see native/src/net/protocol.h) over iroh.
//!
//! Why a tunnel: the C++ PeerLink already implements framing, Hello/version
//! checks, ping/pong RTT and disconnect handling for Direct TCP. iroh gives us
//! dial-by-public-key, UDP hole punching (QUIC) and a transparent fallback to
//! the public n0 relays when both players are behind strict/CGNAT. So:
//!
//!   host:  iroh accept  --QUIC bi stream-->  TCP 127.0.0.1:<host loopback listener>
//!   guest: TCP 127.0.0.1:<ephemeral> (C++ connects here)  --QUIC bi stream-->  host
//!
//! No server of ours, no port forwarding, no VPN. The invite ticket is the host's
//! EndpointId (32 bytes) + a relay hint byte, base32-encoded (~62 chars).
//!
//! Threading: one tokio multi-thread runtime owned by this library. Every
//! exported function is non-panicking (catch_unwind) and safe to call from any
//! C++ thread; long calls (host start) block the caller only, never the game's
//! simulation or render thread (the C++ side calls them from a worker thread).

use std::ffi::{c_char, CStr};
use std::net::{Ipv4Addr, SocketAddr};
use std::panic::{catch_unwind, AssertUnwindSafe};
use std::sync::{Arc, Mutex, OnceLock};
use std::time::Duration;

use iroh::endpoint::{presets, Connection};
use iroh::{Endpoint, EndpointAddr, EndpointId, RelayUrl, SecretKey, TransportAddr};
use tokio::io::{AsyncReadExt, AsyncWriteExt};
use tokio::net::{TcpListener, TcpStream};
use tokio::runtime::Runtime;
use tokio::task::JoinHandle;

const ALPN: &[u8] = b"cts4p/1";
const TICKET_PREFIX: &str = "CTS4P-I1-";
const ONLINE_TIMEOUT: Duration = Duration::from_secs(20);
const DIAL_TIMEOUT: Duration = Duration::from_secs(40);

// Relay hints: index into the n0 production relays (0xFF = unknown, rely on DNS lookup).
const RELAY_HOSTS: [&str; 4] = [
    "use1-1.relay.n0.iroh.link.",
    "usw1-1.relay.n0.iroh.link.",
    "euc1-1.relay.n0.iroh.link.",
    "aps1-1.relay.n0.iroh.link.",
];

// ------------------------------------------------------------------ logging to C++
pub type LogFn = extern "C" fn(level: i32, msg: *const c_char);
static LOGGER: Mutex<Option<LogFn>> = Mutex::new(None);

fn log(level: i32, msg: impl AsRef<str>) {
    let f = *LOGGER.lock().unwrap_or_else(|e| e.into_inner());
    if let Some(f) = f {
        let mut s = msg.as_ref().replace('\0', " ");
        s.push('\0');
        f(level, s.as_ptr() as *const c_char);
    }
}
macro_rules! info { ($($t:tt)*) => { log(1, format!($($t)*)) } }
macro_rules! warn { ($($t:tt)*) => { log(2, format!($($t)*)) } }

// ------------------------------------------------------------------ status
#[derive(Default, Clone)]
struct Status {
    state: &'static str, // idle | starting | online | dialing | connected | failed
    role: &'static str,  // host | guest
    ticket: String,
    error: String,
    peers: u32,
    path: &'static str, // direct | relay | ""
    rtt_ms: f64,
}

struct Active {
    endpoint: Endpoint,
    tasks: Vec<JoinHandle<()>>,
}

static RUNTIME: OnceLock<Runtime> = OnceLock::new();
static ACTIVE: Mutex<Option<Active>> = Mutex::new(None);
static STATUS: OnceLock<Arc<Mutex<Status>>> = OnceLock::new();
// Serializes host/join starts so two quick clicks never leak an endpoint.
static START: Mutex<()> = Mutex::new(());

fn rt() -> &'static Runtime {
    RUNTIME.get_or_init(|| {
        tokio::runtime::Builder::new_multi_thread()
            .worker_threads(2)
            .thread_name("cts4p-iroh")
            .enable_all()
            .build()
            .expect("tokio runtime")
    })
}

fn status() -> Arc<Mutex<Status>> {
    STATUS
        .get_or_init(|| Arc::new(Mutex::new(Status { state: "idle", ..Default::default() })))
        .clone()
}

fn set_status(f: impl FnOnce(&mut Status)) {
    let st = status();
    let mut g = st.lock().unwrap_or_else(|e| e.into_inner());
    f(&mut g);
    // Keep the JSON well under the C++ buffer so it never gets cut mid-object.
    if g.error.chars().count() > 300 {
        g.error = g.error.chars().take(300).collect::<String>() + "...";
    }
}

// ------------------------------------------------------------------ ticket
const B32: &[u8; 32] = b"abcdefghijklmnopqrstuvwxyz234567";

fn b32_encode(data: &[u8]) -> String {
    let mut out = String::new();
    let (mut buf, mut bits) = (0u32, 0u32);
    for &b in data {
        buf = (buf << 8) | b as u32;
        bits += 8;
        while bits >= 5 {
            bits -= 5;
            out.push(B32[((buf >> bits) & 31) as usize] as char);
        }
    }
    if bits > 0 {
        out.push(B32[((buf << (5 - bits)) & 31) as usize] as char);
    }
    out
}

fn b32_decode(s: &str) -> Option<Vec<u8>> {
    let mut out = Vec::new();
    let (mut buf, mut bits) = (0u32, 0u32);
    for c in s.bytes() {
        let v = match c {
            b'a'..=b'z' => c - b'a',
            b'A'..=b'Z' => c - b'A',
            b'2'..=b'7' => c - b'2' + 26,
            _ => return None,
        } as u32;
        buf = (buf << 5) | v;
        bits += 5;
        if bits >= 8 {
            bits -= 8;
            out.push((buf >> bits) as u8);
        }
    }
    Some(out)
}

pub fn encode_ticket(id: &EndpointId, relay_hint: u8) -> String {
    let mut raw = id.as_bytes().to_vec();
    raw.push(relay_hint);
    format!("{TICKET_PREFIX}{}", b32_encode(&raw))
}

pub fn decode_ticket(text: &str) -> Result<(EndpointId, Option<RelayUrl>), String> {
    // Accept the ticket inside a chat message ("entra aí: CTS4P-I1-... valeu").
    let upper = text.to_ascii_uppercase();
    let body: String = if let Some(pos) = upper.find(TICKET_PREFIX) {
        text[pos + TICKET_PREFIX.len()..]
            .chars()
            .take_while(|c| c.is_ascii_alphanumeric())
            .collect()
    } else if upper.contains("CTS4P-") {
        return Err("Esse não é um convite rápido (CTS4P-I1-...). Use o modo de conexão certo.".into());
    } else {
        text.chars().filter(|c| !c.is_whitespace()).collect()
    };
    let raw = b32_decode(&body).ok_or("Convite inválido (caracteres estranhos). Copie de novo.")?;
    if raw.len() != 33 {
        return Err("Convite incompleto. Copie o convite inteiro.".into());
    }
    let mut key = [0u8; 32];
    key.copy_from_slice(&raw[..32]);
    let id = EndpointId::from_bytes(&key).map_err(|_| "Convite inválido (chave).".to_string())?;
    let relay = RELAY_HOSTS
        .get(raw[32] as usize)
        .and_then(|h| format!("https://{h}").parse::<RelayUrl>().ok());
    Ok((id, relay))
}

fn relay_hint(endpoint: &Endpoint) -> u8 {
    let addr = endpoint.addr();
    let Some(url) = addr.relay_urls().next() else { return 0xFF };
    let host = url.host_str().unwrap_or_default().trim_end_matches('.').to_string();
    RELAY_HOSTS
        .iter()
        .position(|h| h.trim_end_matches('.') == host)
        .map(|i| i as u8)
        .unwrap_or(0xFF)
}

// ------------------------------------------------------------------ core
async fn bind_endpoint(accept: bool) -> Result<Endpoint, String> {
    let mut b = Endpoint::builder(presets::N0).secret_key(SecretKey::generate());
    if accept {
        b = b.alpns(vec![ALPN.to_vec()]);
    }
    b.bind().await.map_err(|e| format!("Falha ao abrir a rede iroh: {e}"))
}

/// Copies bytes between the QUIC stream and the local TCP socket until either side ends.
async fn pump(conn: Connection, mut send: iroh::endpoint::SendStream, mut recv: iroh::endpoint::RecvStream, tcp: TcpStream) {
    let _ = tcp.set_nodelay(true);
    let (mut tr, mut tw) = tcp.into_split();
    let up = async {
        let mut buf = vec![0u8; 64 * 1024];
        loop {
            match tr.read(&mut buf).await {
                Ok(0) | Err(_) => break,
                Ok(n) => {
                    if send.write_all(&buf[..n]).await.is_err() {
                        break;
                    }
                }
            }
        }
        // Local side ended: flush what is queued and let the peer read it before closing.
        let _ = send.finish();
        let _ = tokio::time::timeout(Duration::from_secs(3), send.stopped()).await;
    };
    let down = async {
        let _ = tokio::io::copy(&mut recv, &mut tw).await;
        let _ = tw.shutdown().await;
    };
    tokio::select! { _ = up => {}, _ = down => {} }
    conn.close(0u32.into(), b"bye");
}

/// Publishes path type (direct/relay) and RTT while the connection lives.
fn spawn_path_watch(conn: Connection) -> JoinHandle<()> {
    rt().spawn(async move {
        loop {
            {
                let paths = conn.paths();
                if let Some(p) = paths.iter().find(|p| p.is_selected()) {
                    let path = if p.is_relay() { "relay" } else { "direct" };
                    let rtt = p.rtt().as_secs_f64() * 1000.0;
                    set_status(|s| {
                        s.path = path;
                        s.rtt_ms = rtt;
                    });
                }
            }
            tokio::select! {
                _ = conn.closed() => break,
                _ = tokio::time::sleep(Duration::from_secs(1)) => {}
            }
        }
    })
}

async fn host_handle(conn: Connection, local_port: u16) {
    let remote = conn.remote_id();
    info!("iroh: conexão de {}", remote.fmt_short());
    let (send, recv) = match tokio::time::timeout(DIAL_TIMEOUT, conn.accept_bi()).await {
        Ok(Ok(s)) => s,
        _ => {
            warn!("iroh: convidado {} não abriu o canal", remote.fmt_short());
            return;
        }
    };
    let tcp = match TcpStream::connect((Ipv4Addr::LOCALHOST, local_port)).await {
        Ok(t) => t,
        Err(e) => {
            warn!("iroh: não consegui ligar ao servidor local :{local_port}: {e}");
            conn.close(1u32.into(), b"host local closed");
            return;
        }
    };
    set_status(|s| {
        s.peers += 1;
        s.state = "connected";
    });
    let watch = spawn_path_watch(conn.clone());
    pump(conn, send, recv, tcp).await;
    watch.abort();
    set_status(|s| {
        s.peers = s.peers.saturating_sub(1);
        if s.peers == 0 {
            s.state = "online";
            s.path = "";
            s.rtt_ms = 0.0;
        }
    });
    info!("iroh: convidado {} desconectou", remote.fmt_short());
}

fn host_start(local_port: u16) -> Result<String, String> {
    let _start = START.lock().unwrap_or_else(|e| e.into_inner());
    stop();
    set_status(|s| *s = Status { state: "starting", role: "host", ..Default::default() });
    let endpoint = rt().block_on(async {
        let ep = bind_endpoint(true).await?;
        if tokio::time::timeout(ONLINE_TIMEOUT, ep.online()).await.is_err() {
            ep.close().await;
            return Err("Sem resposta dos relays do iroh. Verifique sua internet/firewall.".to_string());
        }
        Ok(ep)
    })?;
    let ticket = encode_ticket(&endpoint.id(), relay_hint(&endpoint));
    info!("iroh: host online, id {} relay {:?}", endpoint.id().fmt_short(), endpoint.addr().relay_urls().next());

    let ep = endpoint.clone();
    let accept_task = rt().spawn(async move {
        while let Some(incoming) = ep.accept().await {
            let Ok(accepting) = incoming.accept() else { continue };
            tokio::spawn(async move {
                match accepting.await {
                    Ok(conn) if conn.alpn() == ALPN => host_handle(conn, local_port).await,
                    Ok(conn) => conn.close(2u32.into(), b"wrong alpn"),
                    Err(e) => warn!("iroh: handshake falhou: {e}"),
                }
            });
        }
    });
    set_status(|s| {
        s.state = "online";
        s.ticket = ticket.clone();
    });
    *ACTIVE.lock().unwrap_or_else(|e| e.into_inner()) = Some(Active { endpoint, tasks: vec![accept_task] });
    Ok(ticket)
}

fn join_start(ticket: &str) -> Result<u16, String> {
    let (id, relay) = decode_ticket(ticket)?;
    let _start = START.lock().unwrap_or_else(|e| e.into_inner());
    stop();
    set_status(|s| *s = Status { state: "starting", role: "guest", ..Default::default() });
    let (endpoint, listener) = rt().block_on(async {
        let ep = bind_endpoint(false).await?;
        let l = TcpListener::bind((Ipv4Addr::LOCALHOST, 0))
            .await
            .map_err(|e| format!("Falha ao abrir porta local: {e}"))?;
        Ok::<_, String>((ep, l))
    })?;
    let port = listener.local_addr().map(|a: SocketAddr| a.port()).unwrap_or(0);
    let addr = match relay {
        Some(r) => EndpointAddr::from_parts(id, [TransportAddr::Relay(r)]),
        None => EndpointAddr::from(id),
    };

    let ep = endpoint.clone();
    let task = rt().spawn(async move {
        // Dial while the C++ side connects to the loopback port.
        set_status(|s| s.state = "dialing");
        info!("iroh: conectando a {}", id.fmt_short());
        let dial = tokio::time::timeout(DIAL_TIMEOUT, ep.connect(addr, ALPN));
        let (dial, local) = tokio::join!(dial, listener.accept());
        let tcp = match local {
            Ok((t, _)) => t,
            Err(e) => {
                warn!("iroh: socket local falhou: {e}");
                return;
            }
        };
        let conn = match dial {
            Ok(Ok(c)) => c,
            Ok(Err(e)) => {
                let msg = format!("Não foi possível alcançar o host: {e}");
                warn!("iroh: {msg}");
                set_status(|s| {
                    s.state = "failed";
                    s.error = msg;
                });
                return; // dropping tcp closes the C++ link
            }
            Err(_) => {
                set_status(|s| {
                    s.state = "failed";
                    s.error = "Tempo esgotado procurando o host. Ele ainda está com a sala aberta?".into();
                });
                return;
            }
        };
        let (send, recv) = match conn.open_bi().await {
            Ok(s) => s,
            Err(e) => {
                set_status(|s| {
                    s.state = "failed";
                    s.error = format!("Canal recusado pelo host: {e}");
                });
                return;
            }
        };
        set_status(|s| {
            s.state = "connected";
            s.peers = 1;
        });
        info!("iroh: conectado ao host");
        let watch = spawn_path_watch(conn.clone());
        pump(conn, send, recv, tcp).await;
        watch.abort();
        set_status(|s| {
            // A normal end (host closed the room) is not an error: C++ shows its own message.
            if s.state == "connected" {
                s.state = "closed";
            }
            s.peers = 0;
            s.path = "";
        });
    });
    *ACTIVE.lock().unwrap_or_else(|e| e.into_inner()) = Some(Active { endpoint, tasks: vec![task] });
    Ok(port)
}

fn stop() {
    let active = ACTIVE.lock().unwrap_or_else(|e| e.into_inner()).take();
    if let Some(a) = active {
        for t in &a.tasks {
            t.abort();
        }
        let ep = a.endpoint;
        rt().spawn(async move { let _ = tokio::time::timeout(Duration::from_secs(2), ep.close()).await; });
        info!("iroh: parado");
    }
    set_status(|s| *s = Status { state: "idle", ..Default::default() });
}

// ------------------------------------------------------------------ C ABI helpers
fn write_cstr(dst: *mut c_char, cap: usize, s: &str) {
    if dst.is_null() || cap == 0 {
        return;
    }
    let bytes = s.as_bytes();
    let mut n = bytes.len().min(cap - 1);
    while n > 0 && !s.is_char_boundary(n) {
        n -= 1;
    }
    unsafe {
        std::ptr::copy_nonoverlapping(bytes.as_ptr(), dst as *mut u8, n);
        *dst.add(n) = 0;
    }
}

fn guard<T>(err: *mut c_char, err_cap: usize, fallback: T, f: impl FnOnce() -> Result<T, String>) -> T {
    match catch_unwind(AssertUnwindSafe(f)) {
        Ok(Ok(v)) => v,
        Ok(Err(e)) => {
            write_cstr(err, err_cap, &e);
            fallback
        }
        Err(_) => {
            write_cstr(err, err_cap, "Erro interno no módulo iroh.");
            fallback
        }
    }
}

fn json_escape(s: &str) -> String {
    let mut o = String::with_capacity(s.len());
    for c in s.chars() {
        match c {
            '"' => o.push_str("\\\""),
            '\\' => o.push_str("\\\\"),
            c if (c as u32) < 0x20 => o.push_str(&format!("\\u{:04x}", c as u32)),
            c => o.push(c),
        }
    }
    o
}

// ------------------------------------------------------------------ exported C ABI
#[no_mangle]
pub extern "C" fn cts4p_iroh_set_logger(f: Option<LogFn>) {
    *LOGGER.lock().unwrap_or_else(|e| e.into_inner()) = f;
}

/// Host: brings an iroh endpoint online (blocks up to ~20s) and tunnels every
/// incoming guest to 127.0.0.1:`local_port`. Writes the invite ticket. Returns 1 on success.
#[no_mangle]
pub extern "C" fn cts4p_iroh_host(local_port: u16, ticket: *mut c_char, ticket_cap: usize, err: *mut c_char, err_cap: usize) -> i32 {
    guard(err, err_cap, 0, || {
        let t = host_start(local_port).inspect_err(|e| {
            set_status(|s| {
                s.state = "failed";
                s.error = e.clone();
            })
        })?;
        write_cstr(ticket, ticket_cap, &t);
        Ok(1)
    })
}

/// Guest: validates the ticket, opens a loopback TCP port for the C++ PeerLink to
/// connect to, and dials the host in the background. Returns 1 on success.
#[no_mangle]
pub extern "C" fn cts4p_iroh_join(ticket: *const c_char, local_port: *mut u16, err: *mut c_char, err_cap: usize) -> i32 {
    guard(err, err_cap, 0, || {
        if ticket.is_null() || local_port.is_null() {
            return Err("argumento nulo".into());
        }
        let t = unsafe { CStr::from_ptr(ticket) }.to_string_lossy().into_owned();
        let port = join_start(&t)?;
        unsafe { *local_port = port };
        Ok(1)
    })
}

/// Returns 1 if `ticket` parses as a CTS4P iroh invite.
#[no_mangle]
pub extern "C" fn cts4p_iroh_ticket_valid(ticket: *const c_char) -> i32 {
    if ticket.is_null() {
        return 0;
    }
    catch_unwind(|| decode_ticket(&unsafe { CStr::from_ptr(ticket) }.to_string_lossy()).is_ok() as i32).unwrap_or(0)
}

#[no_mangle]
pub extern "C" fn cts4p_iroh_stop() {
    let _ = catch_unwind(stop);
}

/// Writes a JSON status object: state, role, ticket, error, peers, path, rtt_ms.
#[no_mangle]
pub extern "C" fn cts4p_iroh_status(buf: *mut c_char, cap: usize) -> i32 {
    let r = catch_unwind(|| {
        let s = status().lock().unwrap_or_else(|e| e.into_inner()).clone();
        format!(
            r#"{{"state":"{}","role":"{}","ticket":"{}","error":"{}","peers":{},"path":"{}","rtt_ms":{:.1}}}"#,
            s.state,
            s.role,
            json_escape(&s.ticket),
            json_escape(&s.error),
            s.peers,
            s.path,
            s.rtt_ms
        )
    });
    match r {
        Ok(j) => {
            write_cstr(buf, cap, &j);
            1
        }
        Err(_) => 0,
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn ticket_roundtrip() {
        let id = SecretKey::generate().public();
        let t = encode_ticket(&id, 2);
        assert!(t.starts_with(TICKET_PREFIX));
        assert_eq!(t.len(), TICKET_PREFIX.len() + 53);
        let (back, relay) = decode_ticket(&format!("  {}\n", t.to_lowercase())).unwrap();
        assert_eq!(back, id);
        assert!(relay.unwrap().as_str().contains("euc1-1"));
        let (_, none) = decode_ticket(&encode_ticket(&id, 0xFF)).unwrap();
        assert!(none.is_none());
        let (back2, _) = decode_ticket(&format!("entra aí: {t}\nvaleu")).unwrap();
        assert_eq!(back2, id);
        assert!(decode_ticket("CTS4P-O2-abc").is_err());
        assert!(decode_ticket("CTS4P-I1-abc").is_err());
    }

    /// Full loopback: host tunnel <-> guest tunnel through real iroh endpoints.
    /// Needs internet (relays/DNS); run with `cargo test -- --ignored`.
    #[test]
    #[ignore]
    fn tunnel_end_to_end() {
        let echo = std::net::TcpListener::bind("127.0.0.1:0").unwrap();
        let echo_port = echo.local_addr().unwrap().port();
        std::thread::spawn(move || {
            use std::io::{Read, Write};
            let (mut s, _) = echo.accept().unwrap();
            let mut b = [0u8; 5];
            s.read_exact(&mut b).unwrap();
            s.write_all(&b).unwrap();
        });
        // Host and guest share this process' single "active" slot, so run the host
        // in-process and the guest via a second endpoint directly.
        let ticket = host_start(echo_port).unwrap();
        let (id, relay) = decode_ticket(&ticket).unwrap();
        rt().block_on(async move {
            let ep = bind_endpoint(false).await.unwrap();
            let addr = match relay {
                Some(r) => EndpointAddr::from_parts(id, [TransportAddr::Relay(r)]),
                None => EndpointAddr::from(id),
            };
            let conn = ep.connect(addr, ALPN).await.unwrap();
            let (mut send, mut recv) = conn.open_bi().await.unwrap();
            send.write_all(b"hello").await.unwrap();
            let mut b = [0u8; 5];
            recv.read_exact(&mut b).await.unwrap();
            assert_eq!(&b, b"hello");
            // Hole punching should upgrade the relay path to a direct one within a few seconds.
            let mut direct = false;
            for _ in 0..20 {
                direct = conn.paths().iter().any(|p| p.is_selected() && p.is_ip());
                if direct { break; }
                tokio::time::sleep(Duration::from_millis(500)).await;
            }
            println!("selected path direct: {direct}");
            assert!(direct, "never upgraded from relay to a direct path");
        });
        stop();
    }
}
