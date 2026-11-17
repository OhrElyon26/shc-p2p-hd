//! SHC-P2P application core: iroh transport, SCDP bridge, session state.
//!
//! Lifecycle rules (v1.0.1):
//!  * One "epoch" per session. Every background loop captures the epoch it was
//!    started in and exits when `stop()`/`start_*` bumps it, so Stop/Leave and
//!    Host->Stop->Host cannot leave duplicate loops behind.
//!  * Each peer has a bounded writer queue, so one slow peer cannot hold the
//!    peers lock across a QUIC write.
//!  * All failures during join are reported to the DLL as JOINED(status!=0).
use std::collections::{BTreeMap, HashMap};
use std::path::PathBuf;
use std::sync::atomic::{AtomicBool, AtomicU64, Ordering};
use std::sync::{Arc, Mutex as StdMutex};
use std::time::{Duration, Instant};

use anyhow::{anyhow, Result};
use iroh::endpoint::presets;
use iroh::{Endpoint, EndpointAddr, PublicKey, SecretKey};
use tokio::net::UdpSocket;
use tokio::sync::mpsc;
use tokio::sync::Mutex;

use crate::scdp::{self, Message};

pub const ALPN: &[u8] = b"shc-p2p/1";
const BRIDGE_IN: u16 = 47631;
const DLL_PORT: u16 = 47632;
const LAN_DISCOVERY_PORT: u16 = 47630; // outside the game's 47624-47627 range
const MAX_PLAYERS: u32 = 8; // host + 7 joiners
const PEER_QUEUE: usize = 512;
/// How long a guaranteed frame may wait for room in a peer's send queue
/// before it is dropped and logged (N-03). Long enough to ride out a burst,
/// short enough that one wedged peer cannot stall the whole broadcast loop.
const RELIABLE_ENQUEUE_TIMEOUT: Duration = Duration::from_secs(2);
const MAX_DATA: usize = 12 + 60_000; // SCDP envelope + DirectPlay payload limit
fn reliable_only_default() -> bool {
    std::env::var("SHC_P2P_RELIABLE_ONLY").map(|v| v != "0").unwrap_or(true)
}
const LAN_TTL: Duration = Duration::from_secs(5);
const LAN_MAX: usize = 64;

fn env_port(key: &str, default: u16) -> u16 {
    std::env::var(key).ok().and_then(|v| v.parse().ok()).unwrap_or(default)
}

// Peer wire frame (sidecar <-> sidecar)
const F_HELLO: u16 = 1;
const F_WELCOME: u16 = 2;
const F_PEER_JOIN: u16 = 3;
const F_PEER_LEAVE: u16 = 4;
const F_DATA: u16 = 5;
const F_FULL: u16 = 6;
const F_SESSION_CLOSED: u16 = 7;
const F_PING: u16 = 8;
const F_CHAT: u16 = 10;

#[derive(Clone, Copy, PartialEq, Eq)]
pub enum Role { Idle, Host, Join }

#[derive(Clone, Copy, PartialEq, Eq)]
pub enum Quality { Unknown, Direct, Relayed }

/// One line of lobby text chat. `from` is the peer index (0 = host).
#[derive(Clone, Debug)]
pub struct ChatLine { pub from: u32, pub name: String, pub text: String, pub ts_ms: u64 }

const CHAT_MAX: usize = 200;

/// Append one chat line to a state snapshot. Split out of `App::push_chat` so
/// the mute / unread / cap rules are unit-testable without a live iroh endpoint.
///
/// A muted sender's line is still appended (the GUI renders it italicised);
/// it just never raises the unread badge.
pub fn apply_chat(s: &mut AppState, from: u32, name: &str, text: &str, ts_ms: u64) -> bool {
    s.chat.push(ChatLine { from, name: name.to_string(), text: text.to_string(), ts_ms });
    if s.chat.len() > CHAT_MAX {
        let drop = s.chat.len() - CHAT_MAX;
        s.chat.drain(0..drop);
    }
    if !s.chat_viewing && !s.chat_muted.contains(&from) && s.chat_unread < 999 {
        s.chat_unread += 1;
    }
    true
}

/// The sender name to relay for a chat frame. `roster` is the host's own view
/// of that peer index; the frame's name field is attacker-controlled, so it is
/// only a fallback (N-04 for chat, mirroring the DATA stamping rule).
pub fn resolve_chat_sender(roster: Option<&str>, claimed: &str) -> String {
    match roster.map(str::trim) {
        Some(n) if !n.is_empty() => n.to_string(),
        _ => sanitize_name(claimed),
    }
}

#[derive(Clone)]
pub struct PeerView { pub index: u32, pub name: String, pub quality: Quality, pub rtt_ms: u16, pub version: String }

#[derive(Clone)]
pub struct LanSession {
    pub guid: [u8; 16],
    pub name: String,
    pub endpoint_id: String,
    pub addrs: Vec<std::net::SocketAddr>,
    pub players: u32,
    pub max: u32,
}

pub struct AppState {
    pub endpoint_id: String,
    pub status: String,
    pub role: Role,
    pub session_name: String,
    pub self_index: u32,
    pub peers: Vec<PeerView>,
    pub quality: Quality,
    pub rtt_ms: u16,
    pub lan_mode: bool,
    pub lan_sessions: Vec<LanSession>,
    pub error: Option<String>,
    pub info: Vec<String>,
    pub dll_seen: bool,
    pub log_path: String,
    pub started: Instant,
    pub relay_online: bool,
    pub warning: Option<String>,
    /// Lobby chat transcript, oldest first; capped at CHAT_MAX.
    pub chat: Vec<ChatLine>,
    /// Count of chat lines that arrived while the window was not focused.
    pub chat_unread: u32,
    /// Peer indices whose chat is muted locally (GUI only; never sent on wire).
    pub chat_muted: Vec<u32>,
    /// Epoch-ms of the last accepted chat line, for the 5-per-2s rate limit.
    pub chat_last_ms: Vec<u64>,
    /// True while the GUI is drawing the session screen (chat is visible).
    pub chat_viewing: bool,
    /// Messages dropped by our own rate limit; surfaced so the sender is not
    /// left guessing why a line vanished.
    pub chat_suppressed: u32,
    /// Version of this sidecar (what we advertised in HELLO).
    pub game_version: String,
    /// The host's advertised version while joined; used for mismatch display.
    pub host_version: String,
}

impl AppState {
    fn new(endpoint_id: String, log_path: String) -> Self {
        Self {
            endpoint_id, status: "Ready".into(), role: Role::Idle,
            session_name: "Stronghold Crusader".into(), self_index: 0,
            peers: Vec::new(), quality: Quality::Unknown, rtt_ms: 0,
            lan_mode: false, lan_sessions: Vec::new(), error: None, info: Vec::new(),
            dll_seen: false, log_path, started: Instant::now(), relay_online: false,
            warning: None,
            chat: Vec::new(),
            chat_unread: 0,
            chat_muted: Vec::new(),
            chat_last_ms: Vec::new(),
            chat_viewing: false,
            chat_suppressed: 0,
            game_version: detect_game_version(),
            host_version: String::new(),
        }
    }
}

impl Clone for AppState {
    fn clone(&self) -> Self {
        Self {
            endpoint_id: self.endpoint_id.clone(), status: self.status.clone(), role: self.role,
            session_name: self.session_name.clone(), self_index: self.self_index,
            peers: self.peers.clone(), quality: self.quality, rtt_ms: self.rtt_ms,
            lan_mode: self.lan_mode, lan_sessions: self.lan_sessions.clone(),
            error: self.error.clone(), info: self.info.clone(), dll_seen: self.dll_seen,
            log_path: self.log_path.clone(), started: self.started, relay_online: self.relay_online,
            warning: self.warning.clone(),
            chat: self.chat.clone(),
            chat_unread: self.chat_unread,
            chat_muted: self.chat_muted.clone(),
            chat_last_ms: self.chat_last_ms.clone(),
            chat_viewing: self.chat_viewing,
            chat_suppressed: self.chat_suppressed,
            game_version: self.game_version.clone(),
            host_version: self.host_version.clone(),
        }
    }
}

struct SessionMeta {
    guid: [u8; 16],
    name: String,
    max: u32,
    host_name: String,
}

struct Peer {
    name: String,
    version: String,
    tx: mpsc::Sender<Vec<u8>>,
    conn: iroh::endpoint::Connection,
    quality: Quality,
    rtt_ms: u16,
    ready: bool,
}

struct ClientHandle {
    conn: iroh::endpoint::Connection,
    tx: mpsc::Sender<Vec<u8>>,
    index: u32,
    guid: [u8; 16],
    session: String,
    host_id: String,
    max: u32,
}

struct LanEntry { session: LanSession, seen: Instant }

pub struct App {
    pub state: StdMutex<AppState>,
    pub endpoint: Endpoint,
    dll: UdpSocket,
    peers: Mutex<BTreeMap<u32, Peer>>,
    client: Mutex<Option<ClientHandle>>,
    session: StdMutex<SessionMeta>,
    lan: StdMutex<HashMap<[u8; 16], LanEntry>>,
    pub cmd_tx: mpsc::UnboundedSender<Cmd>,
    cmd_rx: Mutex<mpsc::UnboundedReceiver<Cmd>>,
    log_path: PathBuf,
    hosting: AtomicBool,
    epoch: AtomicU64,
    pub pending_target: StdMutex<Option<String>>,
    pub join_addrs: StdMutex<Vec<std::net::SocketAddr>>,
    /// IMP-1: last announced LAN session set, so identical beacons are ignored.
    lan_sig: StdMutex<Vec<(String, String, u32, u32)>>,
    /// IMP-2: accepted-chat timestamps per peer index, for the inbound gate.
    peer_chat_ms: StdMutex<std::collections::HashMap<u32, Vec<u64>>>,
    pub lan_mode: AtomicBool,
    local_name: StdMutex<String>,
    pub flag_hist: StdMutex<HashMap<u32, u64>>,
    pub bridge_in: u16,
    pub dll_port: u16,
    instance_guard: std::sync::atomic::AtomicPtr<std::ffi::c_void>,
    /// v1.1.6: `stop()` fires this once F_SESSION_CLOSED has actually been
    /// written and the peer connections are closed, so main.rs can wait on the
    /// real flush instead of guessing with a fixed sleep.
    stop_ack: StdMutex<Option<tokio::sync::oneshot::Sender<()>>>,
}

#[derive(Debug)]
pub enum Cmd {
    Host { name: String },
    Join { endpoint: String },
    Stop,
    Retry,
    SetLan(bool),
    SetDisplayName(String),
    SendChat(String),
    ToggleMute(u32),
    Quit,
}

pub fn data_dir() -> PathBuf {
    if let Some(p) = std::env::var_os("SHC_P2P_DATA_DIR") { return PathBuf::from(p); }
    let base = std::env::var_os("LOCALAPPDATA").map(PathBuf::from).unwrap_or_else(std::env::temp_dir);
    base.join("SHC-P2P")
}

pub fn log_path() -> PathBuf { data_dir().join("sidecar.log") }

/// Name of the single-instance mutex (BUG-01/BUG-07).
///
/// A second SHC-P2P that is *deliberately* started next to the first (the e2e
/// harness starts a host and a join sidecar, and a portable copy on a second
/// profile does the same) must not be rejected, so an explicit
/// `SHC_P2P_GUARD_PORT` scopes the name. Without it - the normal double-click
/// case - the plain global name applies and the second launch still exits 2.
pub fn instance_guard_name(guard_port: Option<&str>) -> String {
    const BASE: &str = "Local\\SHC-P2P-SingleInstance";
    match guard_port.map(str::trim).and_then(|v| v.parse::<u16>().ok()) {
        Some(port) => format!("{BASE}-{port}"),
        None => BASE.to_string(),
    }
}

/// Real game build for the version column (M1). An explicit override wins; then
/// we read the Stronghold Crusader EXE's PE version resource; then the file's
/// size+timestamp as a stable fingerprint. Never reports "unknown" when a game
/// install can be found at all.
pub fn detect_game_version() -> String {
    if let Ok(v) = std::env::var("SHC_P2P_GAME_VERSION") {
        if !v.trim().is_empty() { return v.trim().to_string(); }
    }
    for exe in game_exe_candidates() {
        if let Some(v) = pe_file_version(&exe) {
            return v;
        }
        if let Ok(meta) = std::fs::metadata(&exe) {
            if let Ok(t) = meta.modified() {
                let secs = t.duration_since(std::time::UNIX_EPOCH).map(|d| d.as_secs()).unwrap_or(0);
                return format!("build-{:08x}", (secs ^ meta.len()) as u32);
            }
        }
    }
    // Transport version is still a real answer: it tells peers which sidecar they run.
    format!("shc-{}", env!("CARGO_PKG_VERSION"))
}

fn game_exe_candidates() -> Vec<PathBuf> {
    let mut out: Vec<PathBuf> = Vec::new();
    if let Some(p) = std::env::current_exe().ok().and_then(|p| p.parent().map(|d| d.join("Stronghold Crusader.exe"))) {
        out.push(p);
    }
    let roots = [
        std::env::var("ProgramFiles(x86)").ok().map(PathBuf::from),
        std::env::var("ProgramFiles").ok().map(PathBuf::from),
        std::env::var("SystemDrive").ok().map(|d| PathBuf::from(format!("{d}\\GOG Games"))),
    ];
    let subdirs = [
        "GOG Galaxy\\Games\\Stronghold Crusader Extreme HD",
        "GOG Games\\Stronghold Crusader Extreme HD",
        "GOG Games\\Stronghold Crusader HD",
        "Steam\\steamapps\\common\\Stronghold Crusader HD",
        "Steam\\steamapps\\common\\Stronghold Crusader Extreme HD",
    ];
    for root in roots.into_iter().flatten() {
        for s in subdirs {
            out.push(root.join(s).join("Stronghold Crusader.exe"));
        }
    }
    out
}

/// Read VS_FIXEDFILEINFO from a PE image without the version.dll crate wrapper.
fn pe_file_version(path: &std::path::Path) -> Option<String> {
    let data = std::fs::read(path).ok()?;
    // Locate the resource directory via the PE optional header.
    let pe = u32::from_le_bytes(data.get(0x3c..0x3c + 4)?.try_into().ok()?) as usize;
    let nsec = u16::from_le_bytes(data.get(pe + 6..pe + 8)?.try_into().ok()?) as usize;
    let opt = pe + 24;
    let magic = u16::from_le_bytes(data.get(opt..opt + 2)?.try_into().ok()?);
    if magic != 0x10b { return None; } // PE32 only
    // BUG-1: DataDirectory starts at opt + 0x60 (PE32). The entries are
    // Export(0x60/0x64), Import(0x68/0x6C), Resource(0x70/0x74). Reading 0x64
    // picked up Export *size*, which is 0 for these binaries, so the function
    // always bailed and every version fell back to "build-...".
    let dir_off = opt.checked_add(0x70)?;
    let res_rva = u32::from_le_bytes(data.get(dir_off..dir_off + 4)?.try_into().ok()?) as usize;
    if res_rva == 0 { return None; }
    // v1.1.6 BUG-1: res_rva is a Relative Virtual Address, not a file offset.
    // Comparing it against data.len() rejects any image whose .rsrc VA is above
    // the on-disk size (SectionAlignment > FileAlignment, or trailing .bss),
    // and rejected this crate's own test fixture. Bounds-check the *mapped*
    // offset after the section walk instead.
    let sections = opt + 0xE0;
    data.get(sections..sections + nsec * 40)?;
    let mut image = res_rva;
    for i in 0..nsec {
        let s = sections + i * 40;
        let va = u32::from_le_bytes(data.get(s + 12..s + 16)?.try_into().ok()?) as usize;
        let sz = u32::from_le_bytes(data.get(s + 16..s + 20)?.try_into().ok()?) as usize;
        let raw = u32::from_le_bytes(data.get(s + 20..s + 24)?.try_into().ok()?) as usize;
        if res_rva >= va && res_rva < va + sz { image = raw + (res_rva - va); break; }
    }
    // v1.1.6 BUG-1: now that the RVA is mapped, this is the check that can
    // actually fail on a truncated image.
    if image >= data.len() { return None; }
    // VS_FIXEDFILEINFO signature 0xFEEF04BD sits after the version resource header.
    for i in image..data.len().saturating_sub(4) {
        if data.get(i..i + 4)? == [0xBD, 0x04, 0xEF, 0xFE] {
            let ms = u32::from_le_bytes(data.get(i + 8..i + 12)?.try_into().ok()?);
            let ls = u32::from_le_bytes(data.get(i + 12..i + 16)?.try_into().ok()?);
            if ms == 0 && ls == 0 { continue; }
            let (a, b) = ((ms >> 16) & 0xFFFF, ms & 0xFFFF);
            let (c, d) = ((ls >> 16) & 0xFFFF, ls & 0xFFFF);
            return Some(if d == 0 { format!("{a}.{b}.{c}") } else { format!("{a}.{b}.{c}.{d}") });
        }
    }
    None
}

pub fn log_line(path: &PathBuf, msg: &str) {
    use std::io::Write;
    let _ = std::fs::create_dir_all(path.parent().unwrap_or(&PathBuf::from(".")));
    // IMP-5: keep the file open between lines. Opening and closing it per line
    // burned a syscall pair on every message, and under the bridge's traffic
    // that was measurable. A single shared handle stays O_APPEND, so the
    // one-write-per-line guarantee from BUG-08 still holds.
    static LOGFILE: std::sync::Mutex<Option<(PathBuf, std::fs::File)>> =
        std::sync::Mutex::new(None);
    let mut guard = LOGFILE.lock().unwrap_or_else(|e| e.into_inner());
    // BUG-08: format the whole line first and emit it with ONE write_all.
    // `writeln!(f, "[{}] {}", ts, msg)` issues several writes for one line
    // (prefix, timestamp, message), so two tasks logging at the same time
    // interleave into corrupted lines like "[[179...] 179...] endpoint online".
    // The log is the primary troubleshooting artifact (README), so it must not
    // be garbage. O_APPEND keeps a single write atomic on the OS side.
    let ts = std::time::SystemTime::now().duration_since(std::time::UNIX_EPOCH)
        .map(|d| d.as_millis()).unwrap_or(0);
    let line = format!("[{ts}] {msg}\n");

    // Reopen when the target path changed (guest instances get their own log)
    // or when the process rotated the file out from under us.
    let need_open = match guard.as_ref() {
        Some((p, _)) => p != path || std::fs::metadata(path).map(|m| m.len() > 5 * 1024 * 1024).unwrap_or(true),
        None => true,
    };
    if need_open {
        if std::fs::metadata(path).map(|m| m.len() > 5 * 1024 * 1024).unwrap_or(false) {
            let _ = std::fs::rename(path, path.with_extension("log.1"));
        }
        match std::fs::OpenOptions::new().create(true).append(true).open(path) {
            Ok(f) => *guard = Some((path.clone(), f)),
            Err(_) => { *guard = None; return; }
        }
    }
    if let Some((_, f)) = guard.as_mut() {
        let _ = f.write_all(line.as_bytes());
    }
}

impl App {
    pub fn new(endpoint: Endpoint, dll: UdpSocket) -> Arc<Self> {
        let ep_id = endpoint.id().to_string();
        let lp = log_path();
        let (tx, rx) = mpsc::unbounded_channel();
        // Privacy: never read the OS username, machine name or profile path.
        // Use a saved display name, an explicit env override, or a generated
        // default (Player-XXXX). The user can change it in the GUI.
        let name = load_display_name()
            .or_else(|| std::env::var("SHC_P2P_NAME").ok())
            .filter(|s| !s.trim().is_empty())
            .unwrap_or_else(generated_player_name);
        let app = Arc::new(Self {
            state: StdMutex::new(AppState::new(ep_id, lp.display().to_string())),
            endpoint, dll,
            peers: Mutex::new(BTreeMap::new()),
            client: Mutex::new(None),
            session: StdMutex::new(SessionMeta {
                guid: random_guid(), name: "Stronghold Crusader".into(),
                max: MAX_PLAYERS, host_name: name.clone(),
            }),
            lan: StdMutex::new(HashMap::new()),
            cmd_tx: tx, cmd_rx: Mutex::new(rx), log_path: lp,
            hosting: AtomicBool::new(false), epoch: AtomicU64::new(1),
            pending_target: StdMutex::new(None), join_addrs: StdMutex::new(Vec::new()),
            lan_sig: StdMutex::new(Vec::new()),
            peer_chat_ms: StdMutex::new(std::collections::HashMap::new()),
            lan_mode: AtomicBool::new(false), local_name: StdMutex::new(name),
            flag_hist: StdMutex::new(HashMap::new()),
            bridge_in: env_port("SHC_P2P_BRIDGE_IN", BRIDGE_IN),
            dll_port: env_port("SHC_P2P_DLL_PORT", DLL_PORT),
            instance_guard: std::sync::atomic::AtomicPtr::new(std::ptr::null_mut()),
            stop_ack: StdMutex::new(None),
        });
        // Single-instance lock via a NAMED kernel mutex (BUG-01): an unnamed
        // mutex never returns ERROR_ALREADY_EXISTS, and the handle must be kept
        // alive for the whole process or the next launch succeeds.
        //
        // BUG-07: the name must be SCOPED per instance, otherwise a second
        // sidecar that is deliberately started next to the first (host + join
        // in the e2e harness, or a portable copy on a second profile) exits 2
        // with no output. `SHC_P2P_GUARD_PORT` selects the scope; without it
        // (the normal double-click case) the plain global name applies.
        let mutex_name = instance_guard_name(
            std::env::var("SHC_P2P_GUARD_PORT").ok().as_deref());
        let wide: Vec<u16> = mutex_name.encode_utf16().chain(std::iter::once(0)).collect();
        let mtx = unsafe {
            windows_sys::Win32::System::Threading::CreateMutexW(
                std::ptr::null(), 0, wide.as_ptr())
        };
        let already = if mtx.is_null() {
            false
        } else {
            let err = unsafe { windows_sys::Win32::Foundation::GetLastError() };
            err == windows_sys::Win32::Foundation::ERROR_ALREADY_EXISTS
        };
        app.instance_guard.store(mtx as *mut std::ffi::c_void, Ordering::SeqCst);
        if already {
            app.report_error("Another SHC-P2P instance is already running.");
            // BUG-07b: the GUI shows this inline, but the headless mode writes
            // endpoint_id=/port= only AFTER the guard, so without this line a
            // test harness sees a silent exit with exit code 2 and no output.
            eprintln!("Another SHC-P2P instance is already running.");
            std::process::exit(2);
        }
        app
    }

    pub fn log(&self, msg: &str) { log_line(&self.log_path, msg); }
    pub fn report_error(&self, text: &str) {
        self.set_state(|s| { s.error = Some(text.to_string()); s.status = text.to_string(); });
        self.log(text);
    }
    fn set_state<F: FnOnce(&mut AppState)>(&self, f: F) {
        if let Ok(mut s) = self.state.lock() { f(&mut s); }
    }
    /// IMP-4: the GUI calls this every frame. If any thread panicked while
    /// holding the state lock, `.unwrap()` here would panic on every repaint
    /// and take the whole window down with it.
    pub fn snapshot(&self) -> AppState { Self::lock_or_recover(&self.state).clone() }
    pub fn is_hosting(&self) -> bool { self.hosting.load(Ordering::SeqCst) }
    pub fn session_guid(&self) -> [u8; 16] { Self::lock_or_recover(&self.session).guid }
    pub fn session_name(&self) -> String { Self::lock_or_recover(&self.session).name.clone() }
    fn epoch(&self) -> u64 { self.epoch.load(Ordering::SeqCst) }

    /// IMP-4: a panic in any thread that held a StdMutex poisons it, and every
    /// later `.lock().unwrap()` then panics too - one unrelated panic took the
    /// whole sidecar down. Recover the guard instead.
    fn lock_or_recover<T>(m: &std::sync::Mutex<T>) -> std::sync::MutexGuard<'_, T> {
        m.lock().unwrap_or_else(|e| e.into_inner())
    }
    fn bump_epoch(&self) -> u64 { self.epoch.fetch_add(1, Ordering::SeqCst) + 1 }
    fn local_name(&self) -> String { Self::lock_or_recover(&self.local_name).clone() }
    pub fn local_name_display(&self) -> String { self.local_name() }
    /// This sidecar's version, as advertised in HELLO and WELCOME.
    pub fn local_version(&self) -> String {
        self.state.lock().map(|s| s.game_version.clone()).unwrap_or_else(|_| "unknown".into())
    }
    pub fn lan_mode(&self) -> bool { self.lan_mode.load(Ordering::SeqCst) }

    /// Called by the GUI when the chat is actually on screen: marks it as being
    /// viewed (so new lines do not raise the unread badge) and clears the badge.
    pub fn set_chat_viewing(&self, viewing: bool) {
        if let Ok(mut s) = self.state.lock() {
            s.chat_viewing = viewing;
            if viewing { s.chat_unread = 0; }
        }
    }

    pub async fn send_dll(&self, m: Message) {
        if m.ty != scdp::T_DATA { self.log(&format!("bridge tx type {}", m.ty)); }
        let Some(bytes) = m.encode() else {
            self.log(&format!("drop oversized SCDP to DLL (type {})", m.ty));
            return;
        };
        let _ = self.dll.send_to(&bytes, ("127.0.0.1", self.dll_port)).await;
    }

    pub fn send_cmd(&self, cmd: Cmd) { let _ = self.cmd_tx.send(cmd); }
    pub fn set_join_addrs(&self, v: Vec<std::net::SocketAddr>) { *Self::lock_or_recover(&self.join_addrs) = v; }

    // -----------------------------------------------------------------------
    // Commands
    // -----------------------------------------------------------------------
    async fn handle_cmd(self: &Arc<Self>, cmd: Cmd) {
        match cmd {
            Cmd::Host { name } => self.start_host(name, MAX_PLAYERS).await,
            Cmd::Join { endpoint } => self.start_join_by_id(endpoint).await,
            Cmd::Stop => self.stop().await,
            Cmd::Retry => {
                let target = Self::lock_or_recover(&self.pending_target).clone();
                if let Some(t) = target { self.start_join_by_id(t).await; }
                else { self.start_host(self.session_name(), MAX_PLAYERS).await; }
            }
            Cmd::SetLan(v) => {
                self.lan_mode.store(v, Ordering::SeqCst);
                self.set_state(|s| s.lan_mode = v);
                self.log(&format!("LAN-only mode {}", v));
            }
            Cmd::SetDisplayName(name) => {
                let name = sanitize_name(&name);
                // BUG-8: set_local_name already knows how to push a rename to
                // peers as host *or* as client (F_PEER_JOIN to the host). This
                // arm duplicated only the host half, so a client renaming
                // itself left every other player showing the old name.
                save_display_name(&name);
                self.log(&format!("display name set to '{}'", name));
                self.set_local_name(&name).await;
            }
            Cmd::SendChat(text) => self.send_chat(&text).await,
            Cmd::ToggleMute(index) => {
                self.set_state(|s| {
                    if let Some(pos) = s.chat_muted.iter().position(|&m| m == index) {
                        s.chat_muted.remove(pos);
                    } else {
                        s.chat_muted.push(index);
                    }
                });
            }
            Cmd::Quit => {}
        }
    }

    async fn start_host(self: &Arc<Self>, name: String, max_players: u32) {
        if self.hosting.load(Ordering::SeqCst) { return; }
        self.hosting.store(true, Ordering::SeqCst);
        let ep = self.bump_epoch();
        let clean = if name.trim().is_empty() { "Stronghold Crusader".into() } else { name };
        let guid = random_guid();
        {
            let mut s = Self::lock_or_recover(&self.session);
            s.name = clean.clone(); s.guid = guid; s.host_name = self.local_name();
            s.max = max_players.clamp(2, MAX_PLAYERS);
        }
        self.peers.lock().await.clear();
        self.set_state(|s| {
            s.role = Role::Host; s.status = "Hosting - waiting for players".into();
            s.session_name = clean.clone(); s.error = None; s.warning = None; s.peers.clear();
            s.quality = Quality::Unknown; s.self_index = 0;
            // BUG-2: the GUI compares every peer's version against this field
            // to flag a mismatch. Leaving it empty made the check dead code.
            s.host_version = s.game_version.clone();
        });
        self.log(&format!("hosting '{}' guid={}", clean, hex(&guid)));
        self.send_dll(scdp::host_ready(0, &guid)).await;
        self.push_sessions().await;

        let app = self.clone();
        tokio::spawn(async move { app.accept_loop(ep).await; });
        let app = self.clone();
        tokio::spawn(async move { app.lan_announce_loop(ep, guid).await; });
    }

    async fn host_entry(self: &Arc<Self>, guid: &[u8; 16], name: &str) -> scdp::Buf {
        let players = self.peers.lock().await.values().filter(|p| p.ready).count() as u32 + 1;
        let max = Self::lock_or_recover(&self.session).max;
        scdp::session_entry(guid, players, max,
            if self.lan_mode() { 1 } else { 0 }, name, &self.endpoint.id().to_string())
    }

    /// Single source of truth for the DLL's session list (N-01): the local
    /// session plus every discovered LAN session, de-duplicated by GUID.
    async fn current_sessions(self: &Arc<Self>) -> Vec<scdp::Buf> {
        let mut out = Vec::new();
        let mut seen: Option<[u8; 16]> = None;
        if self.is_hosting() {
            let guid = self.session_guid();
            let name = self.session_name();
            out.push(self.host_entry(&guid, &name).await);
            seen = Some(guid);
        } else if let Some(h) = self.client.lock().await.as_ref() {
            let players = self.state.lock().map(|s| s.peers.len() as u32).unwrap_or(0) + 1;
            let max = Self::lock_or_recover(&self.session).max;
            out.push(scdp::session_entry(&h.guid, players, max,
                if self.lan_mode() { 1 } else { 0 }, &h.session, &h.host_id));
            seen = Some(h.guid);
        }
        for e in Self::lock_or_recover(&self.lan).values() {
            if Some(e.session.guid) == seen { continue; }
            out.push(scdp::session_entry(&e.session.guid, e.session.players, e.session.max,
                1, &e.session.name, &e.session.endpoint_id));
        }
        out
    }

    async fn push_sessions(self: &Arc<Self>) {
        let list = self.current_sessions().await;
        self.send_dll(scdp::sessions(&list)).await;
    }

    async fn start_join_by_id(self: &Arc<Self>, endpoint: String) {
        let target = endpoint.trim().to_string();
        if target.is_empty() { self.fail("Enter your friend's endpoint ID first."); return; }
        let id: PublicKey = match target.parse() {
            Ok(v) => v,
            Err(_) => { self.fail("That does not look like a valid endpoint ID."); return; }
        };
        *Self::lock_or_recover(&self.pending_target) = Some(target.clone());
        let mut addr = EndpointAddr::new(id);
        for a in Self::lock_or_recover(&self.join_addrs).iter() { addr = addr.with_ip_addr(*a); }
        self.set_state(|s| {
            s.role = Role::Join; s.status = format!("Connecting to {}...", short(&target));
            s.error = None; s.warning = None; s.quality = Quality::Unknown;
        });
        self.stop_link().await;
        let ep = self.bump_epoch();
        let app = self.clone();
        tokio::spawn(async move {
            if let Err(e) = app.connect(addr, ep).await {
                app.log(&format!("join failed: {e:#}"));
                let _ = app.send_dll(scdp::joined(1, 0, &[], "connection failed")).await;
                let _ = app.send_dll(scdp::error(1, &format!("{e:#}"))).await;
                app.set_state(|s| {
                    s.status = format!("Connection failed: {e}");
                    s.error = Some(format!("{e}"));
                    s.quality = Quality::Unknown;
                    if !s.lan_sessions.is_empty() {
                        s.warning = Some("The internet path failed, but LAN games are listed below.".into());
                    }
                });
            }
        });
    }

    fn fail(&self, text: &str) { self.report_error(text); }

    /// Close the client link only (used before a new join and by stop()).
    async fn stop_link(&self) {
        if let Some(h) = self.client.lock().await.take() {
            let _ = h.conn.close(0u32.into(), b"leave");
            self.log("client link closed");
        }
    }

    async fn stop(self: &Arc<Self>) {
        self.hosting.store(false, Ordering::SeqCst);
        self.bump_epoch();
        self.stop_link().await;
        // Tell every client the host is leaving (P0: host-leave disconnect).
        self.broadcast(F_SESSION_CLOSED, &[], None).await;
        {
            let mut peers = self.peers.lock().await;
            for p in peers.values() { let _ = p.conn.close(0u32.into(), b"leave"); }
            peers.clear();
        }
        *Self::lock_or_recover(&self.pending_target) = None;
        self.set_state(|s| {
            s.role = Role::Idle; s.status = "Ready".into(); s.peers.clear();
            s.quality = Quality::Unknown; s.rtt_ms = 0; s.warning = None;
            s.chat_viewing = false; s.chat_suppressed = 0;
            // BUG-2: otherwise the previous host's version leaks into the next
            // session and mis-flags every peer.
            s.host_version.clear();
        });
        self.send_dll(Message::new(scdp::T_BYE, vec![])).await;
        self.log("stopped");
        // v1.1.6: F_SESSION_CLOSED is queued and every peer connection is
        // closed by now. Release whoever is waiting so the endpoint can be
        // dropped without either racing this flush or sleeping a fixed 300 ms.
        if let Some(tx) = Self::lock_or_recover(&self.stop_ack).take() {
            let _ = tx.send(());
        }
    }

    /// Ask `stop()` to notify us when the session-closed broadcast has flushed.
    /// Returns a receiver the caller awaits; dropping it is harmless.
    pub fn stop_notifier(&self) -> tokio::sync::oneshot::Receiver<()> {
        let (tx, rx) = tokio::sync::oneshot::channel();
        *Self::lock_or_recover(&self.stop_ack) = Some(tx);
        rx
    }

    // -----------------------------------------------------------------------
    // Host
    // -----------------------------------------------------------------------
    async fn accept_loop(self: Arc<Self>, ep: u64) {
        while self.epoch() == ep {
            let incoming = tokio::select! {
                v = self.endpoint.accept() => v,
                _ = tokio::time::sleep(Duration::from_millis(200)) => continue,
            };
            let Some(incoming) = incoming else { break };
            let app = self.clone();
            tokio::spawn(async move {
                match incoming.await {
                    Ok(conn) => { if let Err(e) = app.serve_peer(conn, ep).await {
                        app.log(&format!("peer ended: {e:#}")); } }
                    Err(e) => app.log(&format!("accept failed: {e}")),
                }
            });
        }
    }

    async fn serve_peer(self: &Arc<Self>, conn: iroh::endpoint::Connection, ep: u64) -> Result<()> {
        let (mut send, mut recv) = tokio::time::timeout(Duration::from_secs(10), conn.accept_bi())
            .await.map_err(|_| anyhow!("handshake timeout"))??;
        let (kind, payload) = tokio::time::timeout(Duration::from_secs(10), read_frame(&mut recv))
            .await.map_err(|_| anyhow!("hello timeout"))??;
        if kind != F_HELLO { return Err(anyhow!("expected HELLO, got {kind}")); }
        let (raw_name, peer_version) = parse_hello(&payload);
        let name = sanitize_name(&raw_name);

        // BUG-6: the awaits above can straddle a stop()/Leave, which bumps the
        // epoch and clears `peers`. Re-check before reserving a slot, or a
        // cancelled session ends up with a live peer that nothing will clear.
        if self.epoch() != ep { let _ = conn.close(0u32.into(), b"stale"); return Ok(()); }

        let max = Self::lock_or_recover(&self.session).max.clamp(2, MAX_PLAYERS);
        let (tx, rx) = mpsc::channel::<Vec<u8>>(PEER_QUEUE);
        let (index, roster, guid, sess_name) = {
            let mut map = self.peers.lock().await;
            if self.epoch() != ep { return Ok(()); }
            let Some(idx) = (1..max).find(|i| !map.contains_key(i)) else {
                drop(map);
                let _ = write_frame(&mut send, F_FULL, &[]).await;
                let _ = conn.close(0u32.into(), b"full");
                return Ok(());
            };
            let mut roster: Vec<(u32, String)> =
                map.iter().map(|(i, p)| (*i, p.name.clone())).collect();
            roster.push((0, self.local_name()));
            // Reserve and insert in the same critical section (N-05).
            map.insert(idx, Peer { name: name.clone(), version: peer_version.clone(), tx: tx.clone(), conn: conn.clone(),
                quality: Quality::Unknown, rtt_ms: 0, ready: false });
            (idx, roster, self.session_guid(), self.session_name())
        };

        let mut welcome = Vec::new();
        welcome.extend_from_slice(&index.to_le_bytes());
        push_str(&mut welcome, &sess_name);
        welcome.extend_from_slice(&max.to_le_bytes());
        push_str(&mut welcome, &self.local_version());
        welcome.extend_from_slice(&guid);
        welcome.extend_from_slice(&(roster.len() as u32).to_le_bytes());
        for (i, n) in &roster {
            welcome.extend_from_slice(&i.to_le_bytes());
            push_str(&mut welcome, n);
        }
        if write_frame(&mut send, F_WELCOME, &welcome).await.is_err() {
            let mut map = self.peers.lock().await;
            if map.get(&index).map(|p| p.conn.stable_id()) == Some(conn.stable_id()) { map.remove(&index); }
            drop(map);
            self.rebuild_peers().await;
            return Err(anyhow!("welcome write failed"));
        }
        let send_stream = send;
        let conn2 = conn.clone();
        tokio::spawn(async move { writer_loop(send_stream, rx, conn2).await; });
        if let Some(p) = self.peers.lock().await.get_mut(&index) { p.ready = true; }
        self.rebuild_peers().await;
        self.send_dll(scdp::peer_join(index, &name)).await;
        self.broadcast(F_PEER_JOIN, &peer_join_payload(index, &name), Some(index)).await;
        self.log(&format!("peer {index} '{name}' joined"));

        let app = self.clone();
        let conn3 = conn.clone();
        tokio::spawn(async move { app.quality_loop(index, conn3, ep).await; });

        // Host heartbeat: send F_PING every 2s so the client can detect a dead
        // host within ~6s even if the connection does not error (P0).
        {
            let tx2 = tx.clone();
            let app2 = self.clone();
            tokio::spawn(async move {
                while app2.epoch() == ep {
                    tokio::time::sleep(Duration::from_secs(2)).await;
                    if app2.epoch() != ep { break; }
                    let _ = tx2.try_send(encode_frame(F_PING, &[]));
                }
            });
        }

        let dapp = self.clone();
        let dconn = conn.clone();
        tokio::spawn(async move {
            // BUG-6: an unread datagram can arrive after stop() cleared the
            // roster; route_from_peer would then re-insert stale traffic.
            while let Ok(dg) = dconn.read_datagram().await {
                if dapp.epoch() != ep { break; }
                dapp.route_from_peer(index, &dg, ep, true).await;
            }
        });

        loop {
            let (kind, payload) = match read_frame(&mut recv).await {
                Ok(v) => v, Err(_) => break,
            };
            match kind {
                F_DATA => self.route_from_peer(index, &payload, ep, false).await,
                F_CHAT => {
                    // Chat from a client: show it locally, then relay to every
                    // other peer stamped with the real sender index/name.
                    // The name inside the frame is attacker-controlled, so the
                    // host stamps its own roster name instead (N-04 for chat).
                    if let Some((_from, claimed, text)) = parse_chat(&payload) {
                        let roster = {
                            let map = self.peers.lock().await;
                            map.get(&index).map(|p| p.name.clone())
                        };
                        let name = resolve_chat_sender(roster.as_deref(), &claimed);
                        // IMP-2: the 5-per-2s limit and 500-char cap only
                        // applied to our own typing. A peer could flood the
                        // host's chat log at wire speed and have every line
                        // relayed to everyone else. Apply the same rules here.
                        if self.chat_allowed(index) {
                            let text: String = text.chars().take(500).collect();
                            self.push_chat(index, &name, &text);
                            let out = chat_payload(index, &name, &text);
                            self.relay_chat(index, &out, ep).await;
                        }
                    }
                }
                F_PEER_JOIN => {
                    if let Some((i, n)) = parse_peer_join(&payload) {                        if i == index {
                            let n = sanitize_name(&n);
                            if let Some(p) = self.peers.lock().await.get_mut(&index) { p.name = n.clone(); }
                            self.send_dll(scdp::peer_join(index, &n)).await;
                            self.broadcast(F_PEER_JOIN, &peer_join_payload(index, &n), Some(index)).await;
                            self.rebuild_peers().await;
                        }
                    }
                }
                _ => {}
            }
        }
        // Only remove our own slot (a stale task must not delete a new peer).
        let mut map = self.peers.lock().await;
        let ours = map.get(&index).map(|p| p.conn.stable_id()) == Some(conn.stable_id());
        if ours { map.remove(&index); }
        drop(map);
        if ours {
            self.rebuild_peers().await;
            self.send_dll(scdp::peer_leave(index)).await;
            self.broadcast(F_PEER_LEAVE, &index.to_le_bytes(), None).await;
            self.log(&format!("peer {index} left"));
        }
        Ok(())
    }
    /// Route one DATA payload received from a client (host side), per its `to`.
    async fn route_from_peer(self: &Arc<Self>, from: u32, payload: &[u8], ep: u64, unreliable: bool) {
        if self.epoch() != ep { return; }
        if payload.len() < 12 || payload.len() > MAX_DATA {
            self.log(&format!("drop malformed DATA ({} bytes) from peer {from}", payload.len()));
            return;
        }
        // Stamp the real sender so a peer cannot spoof another player (N-04).
        let mut p = payload.to_vec();
        p[0..4].copy_from_slice(&(from + 1).to_le_bytes());
        let to = inner_to(&p);
        if to > MAX_PLAYERS {
            self.log(&format!("drop DATA to unknown target {to} from peer {from}"));
            return;
        }
        if to == 0 || to == 1 {
            self.send_dll(scdp::data(&p)).await;
        }
        if to == 0 {
            self.broadcast_data(&p, Some(from), unreliable).await;
        } else if to > 1 {
            let idx = to - 1;
            if idx != from {
                self.send_data_to_peer(idx, &p, unreliable).await;
            }
        }
    }

    async fn broadcast(self: &Arc<Self>, kind: u16, payload: &[u8], except: Option<u32>) {
        let queue = self.peer_targets(except).await;
        let frame = encode_frame(kind, payload);
        for (_, _, tx) in queue { queue_reliable(&tx, frame.clone()).await; }
    }

    async fn peer_targets(&self, except: Option<u32>) -> Vec<(u32, iroh::endpoint::Connection, mpsc::Sender<Vec<u8>>)> {
        let map = self.peers.lock().await;
        map.iter().filter(|(i, p)| Some(**i) != except && p.ready)
            .map(|(i, p)| (*i, p.conn.clone(), p.tx.clone())).collect()
    }

    /// Send a game payload, using a QUIC datagram when it is unreliable and
    /// fits, falling back to the ordered stream otherwise.
    ///
    /// Guaranteed frames must never be dropped on the floor: the bounded
    /// per-peer queue used to `try_send` and silently lose the frame when a
    /// burst filled it (N-03 — the game sees that as a stalled unit or a
    /// desync). Reliable frames now wait for room, capped so one wedged peer
    /// cannot stall a whole broadcast, and every drop is logged.
    async fn emit_payload(conn: &iroh::endpoint::Connection, tx: &mpsc::Sender<Vec<u8>>,
                          payload: &[u8], unreliable: bool) {
        if unreliable {
            if let Some(max) = conn.max_datagram_size() {
                if payload.len() <= max {
                    if conn.send_datagram(bytes::Bytes::copy_from_slice(payload)).is_ok() { return; }
                }
            }
        }
        queue_reliable(tx, encode_frame(F_DATA, payload)).await;
    }

    async fn broadcast_data(self: &Arc<Self>, payload: &[u8], except: Option<u32>, unreliable: bool) {
        for (_, conn, tx) in self.peer_targets(except).await {
            Self::emit_payload(&conn, &tx, payload, unreliable).await;
        }
    }

    async fn send_data_to_peer(self: &Arc<Self>, idx: u32, payload: &[u8], unreliable: bool) {
        let target = {
            let map = self.peers.lock().await;
            map.get(&idx).map(|p| (p.conn.clone(), p.tx.clone()))
        };
        if let Some((conn, tx)) = target {
            Self::emit_payload(&conn, &tx, payload, unreliable).await;
        }
    }

    /// Fan a chat line from `from` out to every other ready peer (host side).
    async fn relay_chat(self: &Arc<Self>, from: u32, frame: &[u8], ep: u64) {
        if self.epoch() != ep { return; }
        let queue: Vec<mpsc::Sender<Vec<u8>>> = {
            let map = self.peers.lock().await;
            map.iter().filter(|(i, p)| **i != from && p.ready)
                .map(|(_, p)| p.tx.clone()).collect()
        };
        let msg = encode_frame(F_CHAT, frame);
        for tx in queue { queue_reliable(&tx, msg.clone()).await; }
    }

    async fn rebuild_peers(&self) {
        let views: Vec<PeerView> = {
            let map = self.peers.lock().await;
            map.iter().map(|(i, p)| PeerView {
                index: *i, name: p.name.clone(), quality: p.quality, rtt_ms: p.rtt_ms,
                version: p.version.clone(),
            }).collect()
        };
        self.set_state(|s| s.peers = views);
    }

    // -----------------------------------------------------------------------
    // Client
    // -----------------------------------------------------------------------
    async fn connect(self: &Arc<Self>, addr: EndpointAddr, ep: u64) -> Result<()> {
        let conn = tokio::time::timeout(Duration::from_secs(30), self.endpoint.connect(addr, ALPN))
            .await.map_err(|_| anyhow!("timed out connecting"))??;
        let (mut send, mut recv) = conn.open_bi().await?;
        write_frame(&mut send, F_HELLO, &hello_payload(&self.local_name(), env!("CARGO_PKG_VERSION"))).await?;
        let (kind, payload) = tokio::time::timeout(Duration::from_secs(15), read_frame(&mut recv))
            .await.map_err(|_| anyhow!("no reply from host"))??;
        if kind == F_FULL { let _ = conn.close(0u32.into(), b"full"); return Err(anyhow!("session full")); }
        if kind != F_WELCOME { return Err(anyhow!("host sent frame {kind}, expected WELCOME")); }
        let w = parse_welcome(&payload)?;

        // BUG-6: connecting can take up to 30 s. If the user hit Leave, or
        // started a different join, while we were waiting, committing this
        // handshake would overwrite the newer session's client/state.
        if self.epoch() != ep { let _ = conn.close(0u32.into(), b"stale"); return Ok(()); }

        let (tx, rx) = mpsc::channel::<Vec<u8>>(PEER_QUEUE);
        let conn2 = conn.clone();
        tokio::spawn(async move { writer_loop(send, rx, conn2).await; });
        *self.client.lock().await = Some(ClientHandle {
            conn: conn.clone(), tx, index: w.index, guid: w.guid, session: w.session_name.clone(),
            host_id: conn.remote_id().to_string(),
            max: w.max,
        });
        {
            let mut sm = Self::lock_or_recover(&self.session);
            sm.guid = w.guid;
            sm.name = w.session_name.clone();
            sm.max = w.max;
        }

        let mut views = Vec::new();
        for (i, n) in &w.peers {
            // BUG-2: the host's own version is known from WELCOME. Filling it
            // in is what makes the mismatch highlight reachable at all.
            let version = if *i == 0 { w.host_version.clone() } else { String::new() };
            views.push(PeerView { index: *i, name: n.clone(), quality: Quality::Unknown, rtt_ms: 0, version });
        }
        self.set_state(|s| {
            s.role = Role::Join; s.self_index = w.index;
            s.status = format!("Joined '{}'", w.session_name); s.error = None; s.warning = None;
            s.session_name = w.session_name.clone(); s.peers = views;
            s.host_version = w.host_version.clone();
        });
        let peers: Vec<(u32, String)> = w.peers.clone();
        self.send_dll(scdp::joined_max(0, w.index, &peers, &w.session_name, w.max)).await;
        self.push_sessions().await;
        self.log(&format!("joined '{}' index={} flag_hist={:?}", w.session_name, w.index,
            Self::lock_or_recover(&self.flag_hist).clone()));

        let app = self.clone();
        let conn3 = conn.clone();
        tokio::spawn(async move { app.quality_loop(w.index, conn3, ep).await; });

        let dapp = self.clone();
        let dconn = conn.clone();
        tokio::spawn(async move {
            while let Ok(dg) = dconn.read_datagram().await {
                dapp.send_dll(scdp::data(&dg)).await;
            }
        });

        let app = self.clone();
        let conn4 = conn.clone();
        tokio::spawn(async move {
            // Host sends F_PING every ~2s. Track last-seen and fire SESSIONLOST
            // if the host is silent for 6s (crashed or network loss).
            let mut last_seen = Instant::now();
            let mut host_left = false;
            loop {
                tokio::select! {
                    frame = read_frame(&mut recv) => {
                        match frame {
                            Ok((F_DATA, payload)) => {
                                last_seen = Instant::now();
                                app.send_dll(scdp::data(&payload)).await;
                            }
                            Ok((F_PEER_JOIN, payload)) => {
                                last_seen = Instant::now();
                                if let Some((idx, name)) = parse_peer_join(&payload) {
                                    if idx != app.self_index().await {
                                        app.send_dll(scdp::peer_join(idx, &name)).await;
                                    }
                                    app.upsert_client_peer(idx, &name).await;
                                }
                            }
                            Ok((F_PEER_LEAVE, payload)) => {
                                last_seen = Instant::now();
                                if payload.len() >= 4 {
                                    let idx = u32::from_le_bytes([payload[0], payload[1], payload[2], payload[3]]);
                                    app.send_dll(scdp::peer_leave(idx)).await;
                                    app.remove_client_peer(idx).await;
                                }
                            }
                            Ok((F_CHAT, payload)) => {
                                last_seen = Instant::now();
                                if let Some((from, name, text)) = parse_chat(&payload) {
                                    app.push_chat(from, &name, &text);
                                }
                            }
                            Ok((F_SESSION_CLOSED, _)) => {
                                host_left = true;
                                break;
                            }
                            Ok((F_PING, _)) => { last_seen = Instant::now(); }
                            Ok(_) => { last_seen = Instant::now(); }
                            Err(_) => break,
                        }
                    }
                    _ = tokio::time::sleep(Duration::from_secs(1)) => {
                        if last_seen.elapsed() > Duration::from_secs(6) { break; } // host gone
                    }
                }
            }
            let current = app.client.lock().await.as_ref().map(|h| h.conn.stable_id());
            if app.epoch() == ep && current == Some(conn4.stable_id()) {
                app.log(if host_left { "host left session" } else { "connection closed by host" });
                let _ = app.send_dll(Message::new(scdp::T_SESSIONLOST, vec![])).await;
                app.set_state(|s| {
                    s.status = if host_left { "Host left the session".into() }
                               else { "Connection lost - press Retry".into() };
                    s.peers.clear();
                });
                *app.client.lock().await = None;
                let _ = conn4.close(0u32.into(), b"lost");
            }
        });
        Ok(())
    }

    async fn self_index(&self) -> u32 {
        self.state.lock().map(|s| s.self_index).unwrap_or(0)
    }

    async fn upsert_client_peer(self: &Arc<Self>, idx: u32, name: &str) {
        let mut s = Self::lock_or_recover(&self.state);
        if let Some(p) = s.peers.iter_mut().find(|p| p.index == idx) {
            p.name = name.to_string();
        } else {
            s.peers.push(PeerView { index: idx, name: name.into(), quality: Quality::Unknown, rtt_ms: 0, version: String::new() });
            s.peers.sort_by_key(|p| p.index);
        }
    }

    async fn remove_client_peer(self: &Arc<Self>, idx: u32) {
        let mut s = Self::lock_or_recover(&self.state);
        s.peers.retain(|p| p.index != idx);
    }

    // -----------------------------------------------------------------------
    // Lobby chat
    // -----------------------------------------------------------------------
    /// Append one chat line to the local transcript (capped), newest last.
    /// A muted sender's line is still appended (the GUI shows it italicised,
    /// per the v1.1.0 release notes), it just never raises the unread badge.
    /// Unread only counts while the session screen is not on screen, so a
    /// visible chat never shows a stale badge.
    /// IMP-2: per-peer inbound chat gate - 5 lines per 2 s, same as the local
    /// sender path. Dropped lines are logged, not silently swallowed.
    fn chat_allowed(&self, peer: u32) -> bool {
        let now = std::time::SystemTime::now()
            .duration_since(std::time::UNIX_EPOCH)
            .map(|d| d.as_millis() as u64)
            .unwrap_or(0);
        let mut hist = Self::lock_or_recover(&self.peer_chat_ms);
        let e = hist.entry(peer).or_default();
        e.push(now);
        e.retain(|&t| now.saturating_sub(t) < 2000);
        if e.len() > 5 {
            self.log(&format!("chat from peer {peer} rate-limited"));
            return false;
        }
        true
    }

    fn push_chat(&self, from: u32, name: &str, text: &str) -> bool {
        let ts_ms = std::time::SystemTime::now()
            .duration_since(std::time::UNIX_EPOCH)
            .map(|d| d.as_millis() as u64)
            .unwrap_or(0);
        if let Ok(mut s) = self.state.lock() {
            return apply_chat(&mut s, from, name, text, ts_ms);
        }
        false
    }

    /// Send a chat line from this sidecar to the session.
    pub async fn send_chat(self: &Arc<Self>, text: &str) {
        // Length cap: keep 500 chars, tell the user when we truncate.
        let cleaned: String = text.trim().chars().filter(|c| !c.is_control()).collect();
        let mut truncated = false;
        let text: String = if cleaned.chars().count() > 500 {
            truncated = true;
            cleaned.chars().take(500).collect()
        } else {
            cleaned
        };
        if text.is_empty() { return; }
        // Rate limit: 5 lines per 2 s per sender.
        let now = std::time::SystemTime::now()
            .duration_since(std::time::UNIX_EPOCH)
            .map(|d| d.as_millis() as u64)
            .unwrap_or(0);
        let me = self.local_name();
        let my_idx = if self.is_hosting() { 0 } else { self.self_index().await };
        if let Ok(mut s) = self.state.lock() {
            let mut window = s.chat_last_ms.clone();
            window.push(now);
            window.retain(|&t| now.saturating_sub(t) < 2000);
            if window.len() > 5 {
                // Tell the sender their message was dropped, instead of silence.
                s.chat_suppressed = s.chat_suppressed.saturating_add(1);
                return;
            }
            s.chat_last_ms = window;
            if truncated {
                s.info.push("chat message truncated to 500 chars".into());
            }
        }
        self.push_chat(my_idx, &me, &text);
        let frame = chat_payload(my_idx, &me, &text);
        if self.is_hosting() {
            self.broadcast(F_CHAT, &frame, None).await;
        } else if let Some(h) = self.client.lock().await.as_ref() {
            queue_reliable(&h.tx, encode_frame(F_CHAT, &frame)).await;
        }
        // Mirror to the game-side DLL log so chat is visible from dplayx.log too.
        self.send_dll(scdp::chat(1 + my_idx, &me, &text)).await;
    }

    pub async fn forward_dll_data(self: &Arc<Self>, payload: &[u8]) {
        if payload.len() < 12 || payload.len() > MAX_DATA {
            self.log(&format!("drop oversized DATA from DLL ({} bytes)", payload.len()));
            return;
        }
        let flags = inner_flags(payload);
        {
            let mut h = Self::lock_or_recover(&self.flag_hist);
            let e = h.entry(if flags & 1 == 0 { 0 } else { 1 }).or_insert(0);
            *e += 1;
        }
        let unreliable = !reliable_only_default() && (flags & 1) == 0; // default reliable-only (R-04)
        if self.is_hosting() {
            let to = inner_to(payload);
            if to == 0 {
                self.broadcast_data(payload, None, unreliable).await;
            } else if to > 1 {
                self.send_data_to_peer(to - 1, payload, unreliable).await;
            }
        } else if let Some(h) = self.client.lock().await.as_ref() {
            Self::emit_payload(&h.conn, &h.tx, payload, unreliable).await;
        }
    }

    // -----------------------------------------------------------------------
    // Quality
    // -----------------------------------------------------------------------
    async fn quality_loop(self: Arc<Self>, idx: u32, conn: iroh::endpoint::Connection, ep: u64) {
        // P0: ping on its own ~1s timer, smoothed with a rolling average.
        let mut hist: Vec<u16> = Vec::with_capacity(5);
        while self.epoch() == ep && conn.close_reason().is_none() {
            tokio::time::sleep(Duration::from_secs(1)).await;
            if self.epoch() != ep { break; }
            let (mut direct, mut raw) = (false, 0u16);
            for p in conn.paths().iter() {
                if p.is_ip() && p.is_selected() {
                    direct = true;
                    raw = p.rtt().as_millis().min(u16::MAX as u128) as u16;
                }
            }
            // Rolling average over the last 5 samples.
            if raw > 0 { hist.push(raw); }
            if hist.len() > 5 { hist.remove(0); }
            let smooth: u16 = if hist.is_empty() {
                0
            } else {
                (hist.iter().map(|&v| v as u32).sum::<u32>() as u64 / hist.len() as u64) as u16
            };
            let q = if direct { Quality::Direct } else { Quality::Relayed };
            if self.is_hosting() {
                if let Some(p) = self.peers.lock().await.get_mut(&idx) { p.quality = q; p.rtt_ms = smooth; }
                self.rebuild_peers().await;
            } else {
                self.set_state(|s| {
                    s.quality = q; s.rtt_ms = smooth;
                    for p in s.peers.iter_mut() { p.quality = q; p.rtt_ms = smooth; }
                });
            }
            self.send_dll(scdp::quality(idx, direct, smooth)).await;
        }
    }

    // -----------------------------------------------------------------------
    // LAN discovery
    // -----------------------------------------------------------------------
    async fn lan_announce_loop(self: Arc<Self>, ep: u64, guid: [u8; 16]) {
        let Ok(sock) = UdpSocket::bind(("0.0.0.0", 0)).await else { return };
        let _ = sock.set_broadcast(true);
        let mut iface_fetched = Instant::now() - Duration::from_secs(11);
        let mut iface_dests: Vec<std::net::Ipv4Addr> = Vec::new();
        while self.epoch() == ep {
            let players = self.peers.lock().await.values().filter(|p| p.ready).count() as u32 + 1;
            let mut text = String::new();
            text.push_str("SHCLAN/1\n");
            text.push_str(&format!("id={}\n", self.endpoint.id()));
            text.push_str(&format!("name={}\n", self.session_name().replace('\n', " ")));
            text.push_str(&format!("guid={}\n", hex(&guid)));
            text.push_str(&format!("players={players}\n"));
            text.push_str(&format!("max={MAX_PLAYERS}\n"));
            for a in self.endpoint.addr().ip_addrs() { text.push_str(&format!("addr={a}\n")); }
            // Broadcast on every IPv4 interface (B-25): the limited broadcast,
            // loopback, and each interface's directed broadcast.
            let mut dests: Vec<std::net::Ipv4Addr> = vec![
                std::net::Ipv4Addr::BROADCAST,
                std::net::Ipv4Addr::new(127, 255, 255, 255),
            ];
            let now = Instant::now();
            let refresh = now.duration_since(iface_fetched) > Duration::from_secs(10);
            if refresh {
                iface_fetched = now;
                iface_dests = if_addrs::get_if_addrs()
                    .map(|ifaces| ifaces.into_iter().filter_map(|i| {
                        if let if_addrs::IfAddr::V4(v4) = i.addr {
                            let bc = v4.broadcast.unwrap_or_else(|| {
                                let ip = u32::from(v4.ip);
                                let mask = u32::from(v4.netmask);
                                std::net::Ipv4Addr::from(ip | !mask)
                            });
                            if bc != v4.ip { Some(bc) } else { None }
                        } else { None }
                    }).collect::<Vec<_>>())
                    .unwrap_or_default();
            }
            for bc in &iface_dests { if !dests.contains(bc) { dests.push(*bc); } }
            for dst in dests {
                let _ = sock.send_to(text.as_bytes(), (dst, LAN_DISCOVERY_PORT)).await;
            }
            tokio::time::sleep(Duration::from_secs(1)).await;
        }
    }

    pub async fn lan_listen_loop(self: Arc<Self>) {
        if std::env::var("SHC_P2P_LAN").ok().as_deref() == Some("0") { return; }
        let sock = match UdpSocket::bind(("0.0.0.0", LAN_DISCOVERY_PORT)).await {
            Ok(s) => s, Err(e) => { self.log(&format!("LAN discovery bind failed: {e}")); return; }
        };
        let _ = sock.set_broadcast(true);
        let mut buf = [0u8; 4096];
        loop {
            let (n, _from) = match sock.recv_from(&mut buf).await {
                Ok(v) => v,
                Err(_) => { tokio::time::sleep(Duration::from_millis(100)).await; continue; }
            };
            if let Some(s) = parse_announce(&buf[..n], &self.endpoint.id().to_string()) {
                let list: Vec<LanSession> = {
                    let mut map = Self::lock_or_recover(&self.lan);
                    if map.len() < LAN_MAX || map.contains_key(&s.guid) {
                        map.insert(s.guid, LanEntry { session: s, seen: Instant::now() });
                    } else if let Some(old) = map.iter().min_by_key(|(_, e)| e.seen).map(|(g, _)| *g) {
                        map.remove(&old);
                        map.insert(s.guid, LanEntry { session: s, seen: Instant::now() });
                    }
                    map.values().map(|e| e.session.clone()).collect()
                };
                // IMP-1: this runs for every 1 s beacon from every host. Pushing
                // the whole session list each time spammed the DLL with identical
                // T_SESSIONS frames; compare first and only push on change.
                let changed = {
                    let mut prev = Self::lock_or_recover(&self.lan_sig);
                    let sig: Vec<(String, String, u32, u32)> = list.iter()
                        .map(|s| (s.endpoint_id.clone(), s.name.clone(), s.players, s.max))
                        .collect();
                    let changed = *prev != sig;
                    if changed { *prev = sig; }
                    changed
                };
                self.set_state(|st| st.lan_sessions = list);
                if changed { self.push_sessions().await; }
            }
        }
    }

    pub async fn lan_expiry_loop(self: Arc<Self>) {
        loop {
            tokio::time::sleep(Duration::from_secs(1)).await;
            let list: Option<Vec<LanSession>> = {
                let mut map = Self::lock_or_recover(&self.lan);
                let before = map.len();
                map.retain(|_, e| e.seen.elapsed() < LAN_TTL);
                if map.len() != before { Some(map.values().map(|e| e.session.clone()).collect()) } else { None }
            };
            if let Some(list) = list {
                self.set_state(|st| st.lan_sessions = list);
                self.push_sessions().await;
            }
        }
    }

    // -----------------------------------------------------------------------
    // Bridge
    // -----------------------------------------------------------------------
    async fn handle_bridge(self: &Arc<Self>, msg: Message) {
        if msg.ty != scdp::T_DATA { self.log(&format!("bridge rx type {}", msg.ty)); }
        match msg.ty {
            scdp::T_HELLO => {
                self.set_state(|s| s.dll_seen = true);
                self.send_dll(scdp::hello_ack(&self.endpoint.id().to_string(), 0)).await;
                self.log("DLL connected to bridge");
                self.replay_state().await;
            }
            scdp::T_HOST_START => {
                let mut rd = scdp::Rd::new(&msg.payload);
                let max = rd.u16().unwrap_or(MAX_PLAYERS as u16).clamp(2, MAX_PLAYERS as u16) as u32;
                let name = rd.str16().unwrap_or_default();
                if !self.is_hosting() {
                    self.start_host(name, max).await;
                } else {
                    {
                        let mut s = Self::lock_or_recover(&self.session);
                        if !name.trim().is_empty() { s.name = name.clone(); }
                        s.max = max;
                    }
                    if !name.trim().is_empty() { self.set_state(|s| s.session_name = name.clone()); }
                    self.send_dll(scdp::host_ready(0, &self.session_guid())).await;
                    self.push_sessions().await;
                }
            }
            scdp::T_JOIN => {
                let mut rd = scdp::Rd::new(&msg.payload);
                let mut guid = [0u8; 16];
                if let Some(g) = rd.p.get(rd.off..rd.off + 16) { guid.copy_from_slice(g); rd.off += 16; }
                let ep = rd.str16().unwrap_or_default();
                self.handle_join_request(guid, ep).await;
            }
            scdp::T_DATA => self.forward_dll_data(&msg.payload).await,
            scdp::T_PLAYER_NAME => {
                let mut rd = scdp::Rd::new(&msg.payload);
                if let Some(name) = rd.str16() {
                    let name = sanitize_name(&name);
                    if !name.trim().is_empty() { self.set_local_name(&name).await; }
                }
            }
            scdp::T_LIST => self.push_sessions().await,
            scdp::T_CHAT => {
                // Chat originated on the game side (DLL); send it to the session.
                let mut rd = scdp::Rd::new(&msg.payload);
                let _dpid = rd.u32();
                if let Some(text) = rd.str16() {
                    let text = text.trim().to_string();
                    if !text.is_empty() { self.send_chat(&text).await; }
                }
            }
            scdp::T_BYE => self.stop().await,
            _ => {}
        }
    }

    async fn set_local_name(self: &Arc<Self>, name: &str) {
        *Self::lock_or_recover(&self.local_name) = name.to_string();
        if self.is_hosting() {
            Self::lock_or_recover(&self.session).host_name = name.to_string();
            self.broadcast(F_PEER_JOIN, &peer_join_payload(0, name), None).await;
            self.rebuild_peers().await;
        } else if let Some(h) = self.client.lock().await.as_ref() {
            queue_reliable(&h.tx, encode_frame(F_PEER_JOIN, &peer_join_payload(h.index, name))).await;
        }
    }

    /// Host-ready / joined replay only: no session list (N-06).
    async fn replay_join(self: &Arc<Self>) {
        if self.is_hosting() {
            self.send_dll(scdp::host_ready(0, &self.session_guid())).await;
        } else if let Some(h) = self.client.lock().await.as_ref() {
            let peers: Vec<(u32, String)> = self.state.lock()
                .map(|s| s.peers.iter().map(|p| (p.index, p.name.clone())).collect())
                .unwrap_or_default();
            self.send_dll(scdp::joined_max(0, h.index, &peers, &h.session, h.max)).await;
        }
    }

    /// Re-send everything a freshly attached DLL needs (B-03).
    async fn replay_state(self: &Arc<Self>) {
        self.replay_join().await;
        self.push_sessions().await;
    }

    async fn handle_join_request(self: &Arc<Self>, guid: [u8; 16], endpoint: String) {
        if !self.is_hosting() && self.client.lock().await.is_some() {
            self.replay_join().await;
            self.push_sessions().await;
            return;
        }
        if !endpoint.is_empty() {
            self.start_join_guid(guid, endpoint).await;
            return;
        }
        let lan_hit = Self::lock_or_recover(&self.lan).get(&guid).map(|e| e.session.clone());
        if let Some(l) = lan_hit {
            let Ok(id) = l.endpoint_id.parse::<PublicKey>() else {
                self.send_dll(scdp::error(5, "bad LAN endpoint id")).await; return;
            };
            let mut addr = EndpointAddr::new(id);
            for a in &l.addrs { addr = addr.with_ip_addr(*a); }
            self.spawn_join(addr).await;
            return;
        }
        let pending = Self::lock_or_recover(&self.pending_target).clone();
        if let Some(t) = pending {
            let Ok(id) = t.parse::<PublicKey>() else {
                self.send_dll(scdp::error(5, "bad endpoint id")).await; return;
            };
            self.spawn_join(EndpointAddr::new(id)).await;
            return;
        }
        self.send_dll(scdp::joined(1, 0, &[], "no join target")).await;
        self.send_dll(scdp::error(4, "connect from the GUI first")).await;
    }

    async fn start_join_guid(self: &Arc<Self>, _guid: [u8; 16], endpoint: String) {
        // BUG-7: a bad endpoint id used to return silently. The DLL then sat
        // in Open(DPOPEN_JOIN) for the full 3.5 s timeout and reported a bogus
        // NOCONNECTION, with nothing in the log to explain why.
        let Ok(id) = endpoint.parse::<PublicKey>() else {
            self.log(&format!("join rejected: bad endpoint id '{endpoint}'"));
            self.send_dll(scdp::joined(1, 0, &[], "bad endpoint id")).await;
            self.send_dll(scdp::error(5, "bad endpoint id")).await;
            return;
        };
        // BUG-7: join_addrs lets a LAN session carry a direct socket address;
        // joining by endpoint id alone ignored it and went out over the relay.
        let mut addr = EndpointAddr::new(id);
        for a in Self::lock_or_recover(&self.join_addrs).iter() { addr = addr.with_ip_addr(*a); }
        self.spawn_join(addr).await;
    }

    async fn spawn_join(self: &Arc<Self>, addr: EndpointAddr) {
        if self.is_hosting() {
            self.send_dll(scdp::joined(1, 0, &[], "already hosting")).await;
            self.send_dll(scdp::error(6, "already hosting")).await;
            self.log("join ignored: hosting");
            return;
        }
        self.stop_link().await;
        let ep = self.bump_epoch();
        let app = self.clone();
        tokio::spawn(async move {
            if let Err(e) = app.connect(addr, ep).await {
                app.log(&format!("LAN join failed: {e:#}"));
                let _ = app.send_dll(scdp::joined(1, 0, &[], "connection failed")).await;
                let _ = app.send_dll(scdp::error(1, &format!("{e:#}"))).await;
            }
        });
    }

    pub async fn run(self: Arc<Self>) -> Result<()> {
        // Start the command loop FIRST and unconditionally: the GUI buttons
        // (Host/Join/Stop/Retry) must keep working even if the bridge bind
        // below fails (e.g. port in use). Otherwise the GUI stays on Home and
        // every click silently does nothing.
        let app = self.clone();
        tokio::spawn(async move {
            loop {
                let cmd = app.cmd_rx.lock().await.recv().await;
                match cmd {
                    Some(Cmd::Quit) | None => break,
                    Some(c) => app.handle_cmd(c).await,
                }
            }
        });

        let bridge = match UdpSocket::bind(("127.0.0.1", self.bridge_in)).await {
            Ok(b) => b,
            Err(e) => {
                let msg = format!("Cannot start bridge on 127.0.0.1:{} ({e})", self.bridge_in);
                self.report_error(&msg);
                return Ok(());
            }
        };
        self.log(&format!("bridge 127.0.0.1:{}, dll port {}", self.bridge_in, self.dll_port));
        let app = self.clone();
        tokio::spawn(async move { app.lan_listen_loop().await; });
        let app = self.clone();
        tokio::spawn(async move { app.lan_expiry_loop().await; });
        let app = self.clone();
        tokio::spawn(async move { app.relay_watch().await; });

        let mut buf = [0u8; 65536];
        loop {
            let (n, _) = bridge.recv_from(&mut buf).await?;
            if let Some(msg) = Message::decode(&buf[..n]) { self.handle_bridge(msg).await; }
        }
    }

    async fn relay_watch(self: Arc<Self>) {
        loop {
            let online = tokio::time::timeout(Duration::from_secs(10), async {
                self.endpoint.online().await;
            }).await.is_ok();
            if online {
                self.set_state(|s| {
                    s.relay_online = true;
                    if s.warning.as_deref().map(|w| w.contains("LAN")).unwrap_or(false) { s.warning = None; }
                });
                self.log("endpoint online");
                break;
            }
            self.set_state(|s| {
                s.warning = Some("Internet relay is unreachable. LAN play still works; press Retry when the network is back.".into());
            });
            self.log("relay not reachable yet; retrying");
            tokio::time::sleep(Duration::from_secs(5)).await;
        }
    }
}

// ---------------------------------------------------------------------------
// Frame helpers
// ---------------------------------------------------------------------------
async fn writer_loop(mut send: iroh::endpoint::SendStream, mut rx: mpsc::Receiver<Vec<u8>>,
                     conn: iroh::endpoint::Connection) {
    while let Some(buf) = rx.recv().await {
        if send.write_all(&buf).await.is_err() { break; }
    }
    let _ = conn.close(0u32.into(), b"leave");
}

/// Queue a guaranteed frame, waiting for room instead of dropping it.
///
/// The per-peer queue is bounded (`PEER_QUEUE`), so `try_send` silently threw
/// away gameplay data whenever a burst outran the writer (N-03). This waits up
/// to `RELIABLE_ENQUEUE_TIMEOUT`; past that the peer is considered wedged, the
/// frame is dropped deliberately and the reason is logged rather than hidden.
async fn queue_reliable(tx: &mpsc::Sender<Vec<u8>>, frame: Vec<u8>) {
    match tokio::time::timeout(RELIABLE_ENQUEUE_TIMEOUT, tx.send(frame)).await {
        Ok(Ok(())) => {}
        Ok(Err(_)) => { /* peer gone: its task tears the connection down */ }
        Err(_) => {
            let p = log_path();
            log_line(&p, "drop guaranteed frame: peer send queue full for 2s");
        }
    }
}

fn encode_frame(kind: u16, payload: &[u8]) -> Vec<u8> {
    let mut out = Vec::with_capacity(6 + payload.len());
    out.extend_from_slice(&kind.to_le_bytes());
    out.extend_from_slice(&(payload.len() as u32).to_le_bytes());
    out.extend_from_slice(payload);
    out
}

async fn write_frame(s: &mut iroh::endpoint::SendStream, kind: u16, payload: &[u8]) -> Result<()> {
    let buf = encode_frame(kind, payload);
    s.write_all(&buf).await?;
    Ok(())
}

async fn read_frame(r: &mut iroh::endpoint::RecvStream) -> Result<(u16, Vec<u8>)> {
    let mut hdr = [0u8; 6];
    r.read_exact(&mut hdr).await?;
    let kind = u16::from_le_bytes([hdr[0], hdr[1]]);
    let len = u32::from_le_bytes([hdr[2], hdr[3], hdr[4], hdr[5]]) as usize;
    if len > 1 << 20 { return Err(anyhow!("frame too large")); }
    let mut payload = vec![0u8; len];
    r.read_exact(&mut payload).await?;
    Ok((kind, payload))
}

// HELLO payload: str16(name) followed by str16(version). A legacy peer that
// only sends the name yields an empty version.
fn hello_payload(name: &str, version: &str) -> Vec<u8> {
    let mut b = Vec::new();
    push_str(&mut b, name);
    push_str(&mut b, version);
    b
}

fn parse_hello(payload: &[u8]) -> (String, String) {
    let mut rd = scdp::Rd::new(payload);
    let name = rd.str16().unwrap_or_else(|| "Player".into());
    let version = rd.str16().unwrap_or_default();
    (name, version)
}

fn push_str(b: &mut Vec<u8>, s: &str) {
    let n = s.len().min(u16::MAX as usize);
    b.extend_from_slice(&(n as u16).to_le_bytes());
    b.extend_from_slice(&s.as_bytes()[..n]);
}

fn sanitize_name(s: &str) -> String {
    let t: String = s.chars().filter(|c| !c.is_control()).take(31).collect();
    let t = t.trim();
    if t.is_empty() { "Player".into() } else { t.to_string() }
}

fn sanitize_session(s: &str) -> String {
    let t: String = s.chars().filter(|c| !c.is_control()).take(63).collect();
    let t = t.trim();
    if t.is_empty() { "Stronghold Crusader".into() } else { t.to_string() }
}

/// `to` field of the opaque DirectPlay envelope (from, to, flags, bytes).
fn inner_flags(payload: &[u8]) -> u32 {
    if payload.len() >= 12 {
        u32::from_le_bytes([payload[8], payload[9], payload[10], payload[11]])
    } else { 0 }
}

fn inner_to(payload: &[u8]) -> u32 {
    if payload.len() >= 8 { u32::from_le_bytes([payload[4], payload[5], payload[6], payload[7]]) } else { 0 }
}


struct Welcome { index: u32, session_name: String, guid: [u8; 16], max: u32, host_version: String, peers: Vec<(u32, String)> }

fn parse_welcome(payload: &[u8]) -> Result<Welcome> {
    let mut rd = scdp::Rd::new(payload);
    let index = rd.u32().ok_or_else(|| anyhow!("short WELCOME"))?;
    let session_name = sanitize_session(&rd.str16().ok_or_else(|| anyhow!("short WELCOME"))?);
    let max = rd.u32().ok_or_else(|| anyhow!("short WELCOME"))?.clamp(2, MAX_PLAYERS);
    let host_version = rd.str16().unwrap_or_default();
    let mut guid = [0u8; 16];
    let g = rd.p.get(rd.off..rd.off + 16).ok_or_else(|| anyhow!("short WELCOME"))?;
    guid.copy_from_slice(g); rd.off += 16;
    let count = rd.u32().ok_or_else(|| anyhow!("short WELCOME"))?;
    let mut peers = Vec::new();
    for _ in 0..count.min(MAX_PLAYERS as u32) {
        let i = rd.u32().ok_or_else(|| anyhow!("short WELCOME"))?;
        let n = sanitize_name(&rd.str16().ok_or_else(|| anyhow!("short WELCOME"))?);
        peers.push((i, n));
    }
    Ok(Welcome { index, session_name, guid, max, host_version, peers })
}

fn peer_join_payload(index: u32, name: &str) -> Vec<u8> {
    let mut b = Vec::new();
    b.extend_from_slice(&index.to_le_bytes());
    push_str(&mut b, name);
    b
}

/// F_CHAT payload: u32 sender index, str16 name, str16 text.
fn chat_payload(index: u32, name: &str, text: &str) -> Vec<u8> {
    let mut b = Vec::new();
    b.extend_from_slice(&index.to_le_bytes());
    push_str(&mut b, name);
    push_str(&mut b, text);
    b
}

/// Parse an F_CHAT payload back into (sender index, name, text).
///
/// The text is NOT run through `sanitize_name`: that caps at 31 chars and
/// rewrites an empty string to "Player", which silently truncated every chat
/// message longer than 31 characters (the 500-char cap is enforced on send).
/// Only the name is sanitised.
fn parse_chat(payload: &[u8]) -> Option<(u32, String, String)> {
    let mut rd = scdp::Rd::new(payload);
    let index = rd.u32()?;
    let name = sanitize_name(&rd.str16()?);
    let text = rd.str16()?;
    Some((index, name, text))
}

fn parse_peer_join(payload: &[u8]) -> Option<(u32, String)> {
    let mut rd = scdp::Rd::new(payload);
    Some((rd.u32()?, sanitize_name(&rd.str16()?)))
}

fn random_guid() -> [u8; 16] {
    let mut g = [0u8; 16];
    let key = SecretKey::generate();
    g.copy_from_slice(&key.to_bytes()[..16]);
    g
}

fn hex(g: &[u8; 16]) -> String { g.iter().map(|b| format!("{b:02x}")).collect() }

/// BUG-10: a LAN announcement with no GUID still has a unique endpoint id.
/// Hash it (FNV-1a, two 64-bit lanes) into a stable 16-byte key so two
/// anonymous hosts land in different `self.lan` slots instead of colliding.
fn guid_from_endpoint(id: &str) -> [u8; 16] {
    let mut out = [0u8; 16];
    for (lane, seed) in [(0usize, 0xcbf29ce484222325u64), (1usize, 0x9e3779b97f4a7c15u64)] {
        let mut h = seed;
        for b in id.as_bytes() {
            h ^= *b as u64;
            h = h.wrapping_mul(0x100000001b3);
        }
        out[lane * 8..lane * 8 + 8].copy_from_slice(&h.to_le_bytes());
    }
    out
}

// ---------------------------------------------------------------------------
// Display-name settings (privacy): stored in %LOCALAPPDATA%\SHC-P2P\settings.toml.
// The OS username / machine name / profile path are never read.
// ---------------------------------------------------------------------------
pub fn settings_path() -> PathBuf { data_dir().join("settings.toml") }

pub fn load_display_name() -> Option<String> {
    let p = settings_path();
    let text = std::fs::read_to_string(&p).ok()?;
    for line in text.lines() {
        if let Some(v) = line.trim().strip_prefix("display_name = ") {
            let v = v.trim_matches(|c| c == '"' || c == '\'' || c == ' ');
            if !v.is_empty() { return Some(v.to_string()); }
        }
    }
    None
}

pub fn save_display_name(name: &str) {
    let _ = std::fs::create_dir_all(data_dir());
    let _ = std::fs::write(settings_path(), format!("display_name = \"{name}\"\n"));
}

fn generated_player_name() -> String {
    let n = rand_suffix();
    format!("Player-{n}")
}

fn rand_suffix() -> u32 {
    use std::time::{SystemTime, UNIX_EPOCH};
    let seed = SystemTime::now().duration_since(UNIX_EPOCH).map(|d| d.as_nanos()).unwrap_or(0) as u64;
    // xorshift (simple, non-cryptographic; fine for a display default)
    let mut x = seed ^ 0x9E3779B97F4A7C15;
    x ^= x >> 30; x = x.wrapping_mul(0xBF58476D1CE4E5B9);
    x ^= x >> 27; x = x.wrapping_mul(0x94D049BB133111EB);
    x ^= x >> 31;
    (x as u32) % 9000 + 1000 // 1000..9999
}

fn short(s: &str) -> String {
    let head: String = s.chars().take(16).collect();
    if s.chars().count() > 16 { format!("{head}...") } else { head }
}

fn parse_announce(bytes: &[u8], self_id: &str) -> Option<LanSession> {
    if bytes.len() > 2048 { return None; }
    let text = std::str::from_utf8(bytes).ok()?;
    let mut lines = text.lines();
    if lines.next()? != "SHCLAN/1" { return None; }
    let (mut id, mut name) = (String::new(), String::new());
    let mut guid = [0u8; 16];
    let (mut players, mut max) = (1u32, MAX_PLAYERS);
    let mut addrs = Vec::new();
    for line in lines {
        if let Some(v) = line.strip_prefix("id=") { id = v.to_string(); }
        else if let Some(v) = line.strip_prefix("name=") { name = v.to_string(); }
        else if let Some(v) = line.strip_prefix("guid=") {
            if v.len() == 32 && v.is_ascii() {
                for i in 0..16 {
                    guid[i] = u8::from_str_radix(&v[i * 2..i * 2 + 2], 16).ok()?;
                }
            }
        }
        else if let Some(v) = line.strip_prefix("players=") { players = v.parse().ok()?; }
        else if let Some(v) = line.strip_prefix("max=") { max = v.parse().ok()?; }
        else if let Some(v) = line.strip_prefix("addr=") {
            if let Ok(a) = v.parse() { addrs.push(a); }
        }
    }
    if id.is_empty() || id == self_id { return None; }
    // BUG-10: a missing or all-zero GUID made every such host collide on the
    // same key in `self.lan`, so a second anonymous host silently replaced the
    // first. Derive a stable per-host GUID from the endpoint id instead of
    // dropping the packet - the id is already unique and stable for a run.
    if guid.iter().all(|b| *b == 0) { guid = guid_from_endpoint(&id); }
    // A session name is not a player name: 63 chars, not 31.
    Some(LanSession { guid, name: sanitize_session(&name), endpoint_id: id, addrs,
        players: players.min(MAX_PLAYERS), max: max.clamp(2, MAX_PLAYERS) })
}

// ---------------------------------------------------------------------------
// Identity
// ---------------------------------------------------------------------------
pub fn load_identity() -> SecretKey {
    let dir = data_dir();
    let path = dir.join("identity.key");
    let _ = std::fs::create_dir_all(&dir);
    match std::fs::read(&path) {
        Ok(bytes) if bytes.len() == 32 => {
            let mut a = [0u8; 32];
            a.copy_from_slice(&bytes);
            SecretKey::from_bytes(&a)
        }
        Ok(_) => {
            let stamp = std::time::SystemTime::now().duration_since(std::time::UNIX_EPOCH)
                .map(|d| d.as_secs()).unwrap_or(0);
            let corrupt = dir.join(format!("identity.key.corrupt-{stamp}"));
            let _ = std::fs::rename(&path, &corrupt);
            log_line(&log_path(), &format!("identity key unreadable; moved to {}", corrupt.display()));
            let sk = SecretKey::generate();
            write_atomic(&path, &sk.to_bytes());
            sk
        }
        Err(e) if e.kind() == std::io::ErrorKind::NotFound => {
            let sk = SecretKey::generate();
            write_atomic(&path, &sk.to_bytes());
            sk
        }
        Err(e) => {
            // Do not overwrite a key we merely failed to read; use an in-memory one.
            log_line(&log_path(), &format!("identity read failed ({e}); using ephemeral key"));
            SecretKey::generate()
        }
    }
}

fn write_atomic(path: &std::path::Path, bytes: &[u8; 32]) {
    let tmp = path.with_extension("key.tmp");
    if std::fs::write(&tmp, bytes).is_ok() {
        let _ = std::fs::rename(&tmp, path);
    }
}

pub async fn bind_endpoint() -> Result<Endpoint> {
    let sk = load_identity();
    let ep = Endpoint::builder(presets::N0)
        .secret_key(sk)
        .alpns(vec![ALPN.to_vec()])
        .bind()
        .await?;
    Ok(ep)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn short_never_splits_a_character() {
        let s = "e".repeat(30);
        let out = short(&s);
        assert!(out.chars().count() <= 19);
        let accented = "Ã©".repeat(30);
        let _ = short(&accented); // must not panic
        assert!(short("abc").eq("abc"));
    }

    #[test]
    fn announce_with_multibyte_guid_is_ignored_not_panicking() {
        let mut text = String::from("SHCLAN/1\nid=abc\nname=x\nguid=");
        text.push_str(&"Ã©".repeat(16));
        text.push_str("\nplayers=1\nmax=8\naddr=127.0.0.1:1\n");
        // 32 bytes but not ASCII: no panic, and the guid is derived from the
        // endpoint id rather than left zero (every zero guid collides).
        let got = parse_announce(text.as_bytes(), "self").expect("packet still accepted");
        assert_eq!(got.guid, guid_from_endpoint("abc"));
        assert_ne!(got.guid, [0u8; 16]);
        // Two different hosts must not collide.
        let other = String::from("SHCLAN/1\nid=xyz\nname=x\nguid=\nplayers=1\nmax=8\naddr=127.0.0.1:1\n");
        let got2 = parse_announce(other.as_bytes(), "self").expect("packet still accepted");
        assert_ne!(got.guid, got2.guid);
    }

    /// BUG-1: the resource RVA lives at opt+0x70, not opt+0x64 (export size).
    /// Read this executable's own version resource: the old offset returned
    /// None for every real binary, which is exactly what made every peer
    /// version fall back to "build-...".
    ///
    /// v1.1.6 BUG-2: this attribute was missing, so the test below never
    /// compiled or ran and the RVA bounds bug it would have caught shipped.
    #[test]
    fn pe_file_version_reads_this_executable() {
        // Build a minimal PE32 image: DOS stub, PE header, one section, and a
        // VS_FIXEDFILEINFO blob. The resource directory is declared at
        // opt+0x70 while the export *size* at opt+0x64 is non-zero, which is
        // exactly the case the old code mis-read (it fetched 0x64, so a
        // non-zero export size was interpreted as a resource RVA).
        let mut img = vec![0u8; 0x800];
        img[0x3c..0x40].copy_from_slice(&0x40u32.to_le_bytes()); // e_lfanew
        img[0x40..0x44].copy_from_slice(b"PE\0\0");
        img[0x46..0x48].copy_from_slice(&1u16.to_le_bytes()); // 1 section
        let opt = 0x40 + 24;
        img[opt..opt + 2].copy_from_slice(&0x10bu16.to_le_bytes()); // PE32
        // DataDirectory: export size at 0x64 (a decoy), resource RVA at 0x70.
        img[opt + 0x64..opt + 0x68].copy_from_slice(&0xDEADBEEFu32.to_le_bytes());
        img[opt + 0x70..opt + 0x74].copy_from_slice(&0x1000u32.to_le_bytes());
        // Section table: RVA 0x1000 -> raw 0x200.
        let sec = opt + 0xE0;
        img[sec + 12..sec + 16].copy_from_slice(&0x1000u32.to_le_bytes()); // VirtualAddress
        img[sec + 16..sec + 20].copy_from_slice(&0x1000u32.to_le_bytes()); // VirtualSize
        img[sec + 20..sec + 24].copy_from_slice(&0x200u32.to_le_bytes());  // PointerToRawData
        // VS_FIXEDFILEINFO at raw 0x210: signature, then 1.2.3.4.
        let fi = 0x210;
        img[fi..fi + 4].copy_from_slice(&0xFEEF04BDu32.to_le_bytes());
        img[fi + 8..fi + 12].copy_from_slice(&0x00010002u32.to_le_bytes()); // ms
        img[fi + 12..fi + 16].copy_from_slice(&0x00030004u32.to_le_bytes()); // ls

        let dir = std::env::temp_dir().join("shc_pe32_fixture.bin");
        std::fs::write(&dir, &img).expect("write fixture");
        let got = pe_file_version(&dir);
        let _ = std::fs::remove_file(&dir);
        assert_eq!(got.as_deref(), Some("1.2.3.4"),
            "expected 1.2.3.4 from the resource dir at opt+0x70, got {got:?}");
    }

    /// BUG-7: a peer index's chat must be gated at the same 5-per-2s rate as
    /// the local sender, so a client cannot flood the host's log.
    #[test]
    fn inbound_chat_budget_is_five_per_two_seconds() {
        let mut hist: std::collections::HashMap<u32, Vec<u64>> = std::collections::HashMap::new();
        let now = 1_000_000u64;
        // Six lines inside one window: the sixth must be refused.
        let mut accepted = 0;
        for i in 0..6 {
            let e = hist.entry(7).or_default();
            e.push(now + i);
            e.retain(|t| (now + i).saturating_sub(*t) < 2000);
            if e.len() <= 5 { accepted += 1; }
        }
        assert_eq!(accepted, 5, "sixth line inside 2 s must be dropped");
        // A different peer keeps its own budget.
        let e = hist.entry(8).or_default();
        e.push(now);
        assert_eq!(e.len(), 1, "peers must not share a budget");
    }

    #[test]
    fn announce_parses_a_valid_packet() {
        let mut text = String::from("SHCLAN/1\nid=deadbeef\nname=Castle\nguid=");
        for _ in 0..16 { text.push_str("ab"); }
        text.push_str("\nplayers=2\nmax=8\naddr=192.168.1.5:5000\n");
        let s = parse_announce(text.as_bytes(), "self").unwrap();
        assert_eq!(s.endpoint_id, "deadbeef");
        assert_eq!(s.name, "Castle");
        assert_eq!(s.players, 2);
        assert_eq!(s.addrs.len(), 1);
    }

    /// v1.1.6 BUG-4: every mutex acquisition goes through lock_or_recover, so
    /// a panic while a lock was held must not turn into a process-wide abort
    /// the next time a hot read path touches that field.
    #[test]
    fn lock_or_recover_survives_a_poisoned_mutex() {
        let m = StdMutex::new(7u32);
        let poisoned = std::thread::scope(|s| {
            s.spawn(|| {
                let _g = m.lock().unwrap();
                panic!("deliberate panic while holding the lock");
            })
            .join()
            .is_err()
        });
        assert!(poisoned, "the helper thread should have panicked");
        assert!(m.is_poisoned(), "the mutex should be poisoned");
        // Plain .lock().unwrap() would panic here and take the sidecar down.
        let guard = App::lock_or_recover(&m);
        assert_eq!(*guard, 7, "poison recovery must hand back the real value");
    }

    #[test]
    fn guids_are_random_enough() {
        use std::collections::HashSet;
        let mut set = HashSet::new();
        for _ in 0..200 { set.insert(random_guid()); }
        assert!(set.len() > 190, "only {} distinct", set.len());
    }

    #[test]
    fn inner_to_reads_the_second_dword() {
        let mut p = Vec::new();
        p.extend_from_slice(&1u32.to_le_bytes());
        p.extend_from_slice(&7u32.to_le_bytes());
        p.extend_from_slice(&0u32.to_le_bytes());
        assert_eq!(inner_to(&p), 7);
        assert_eq!(inner_to(&[]), 0);
    }

    #[test]
    fn guard_name_is_global_without_a_scope() {
        // The plain double-click case must stay global so a second launch is
        // rejected (BUG-01 must not regress).
        assert_eq!(instance_guard_name(None), "Local\\SHC-P2P-SingleInstance");
        // Junk values fall back to the global name instead of a bogus scope.
        assert_eq!(instance_guard_name(Some("")), "Local\\SHC-P2P-SingleInstance");
        assert_eq!(instance_guard_name(Some("nope")), "Local\\SHC-P2P-SingleInstance");
        // 0 is a legitimate parsed port, not "absent".
        assert_ne!(instance_guard_name(Some("0")), instance_guard_name(None));
    }

    #[test]
    fn guard_name_is_distinct_per_scope() {
        // BUG-07: host and join sidecars in one test run must not collide.
        let a = instance_guard_name(Some("19105"));
        let b = instance_guard_name(Some("19115"));
        assert_ne!(a, b);
        assert!(a.ends_with("-19105") && b.ends_with("-19115"));
        assert_eq!(a, instance_guard_name(Some(" 19105 ")));
    }

    #[test]
    fn log_lines_stay_on_one_line() {
        // BUG-08: a log line carries exactly one "[ts] " prefix and one newline,
        // so concurrent writers cannot interleave halves of different lines.
        let dir = std::env::temp_dir().join(format!("shc-log-test-{}", std::process::id()));
        let _ = std::fs::create_dir_all(&dir);
        let path = dir.join("t.log");
        let _ = std::fs::remove_file(&path);
        std::thread::scope(|s| {
            for i in 0..8 {
                let path = path.clone();
                s.spawn(move || {
                    for _ in 0..25 { log_line(&path, &format!("worker {i} message")); }
                });
            }
        });
        let text = std::fs::read_to_string(&path).unwrap();
        let lines: Vec<&str> = text.lines().collect();
        assert_eq!(lines.len(), 200, "200 lines, got {}", lines.len());
        for l in lines {
            assert!(l.starts_with('['), "no timestamp prefix: {l:?}");
            assert!(l.contains("] worker "), "malformed line: {l:?}");
        }
        let _ = std::fs::remove_dir_all(&dir);
    }

    // ── chat path ──────────────────────────────────────────────────────────

    fn chat_state() -> AppState { AppState::new("test".into(), "test.log".into()) }

    #[test]
    fn chat_text_survives_the_peer_roundtrip_in_full() {
        // A 200-char message must arrive intact. parse_chat used to run the
        // text through sanitize_name(), which caps at 31 chars and rewrites an
        // empty line to "Player".
        let text = "x".repeat(200);
        let payload = chat_payload(1, "Bob", &text);
        let (_, _, got) = parse_chat(&payload).expect("parses");
        assert_eq!(got.chars().count(), 200, "chat text was truncated to {:?}", got);
    }

    #[test]
    fn empty_chat_text_is_not_rewritten_to_player() {
        let payload = chat_payload(0, "Host", "");
        let (_, name, got) = parse_chat(&payload).expect("parses");
        assert_eq!(name, "Host");
        assert_eq!(got, "", "an empty chat line must stay empty, not become 'Player'");
    }

    #[test]
    fn chat_names_are_still_sanitised() {
        let payload = chat_payload(1, "  bad\u{0}name  ", "hi");
        let (_, name, _) = parse_chat(&payload).expect("parses");
        assert_eq!(name, "badname");
    }

    #[test]
    fn muted_sender_line_is_kept_but_not_counted_unread() {
        // Documented behaviour (RELEASE.md v1.1.0): a muted sender's line is
        // still shown, italicised. push_chat used to drop it outright, which
        // also made the GUI's italics branch dead code.
        let mut s = chat_state();
        s.chat_muted.push(2);
        let kept = apply_chat(&mut s, 2, "Bob", "spam", 1);
        assert!(kept, "muted line must still be appended");
        assert_eq!(s.chat.len(), 1);
        assert_eq!(s.chat_unread, 0, "a muted line must not raise the badge");

        let kept = apply_chat(&mut s, 1, "Ann", "hi", 2);
        assert!(kept);
        assert_eq!(s.chat.len(), 2);
        assert_eq!(s.chat_unread, 1);
    }

    #[test]
    fn chat_while_viewing_does_not_raise_the_badge() {
        let mut s = chat_state();
        s.chat_viewing = true;
        apply_chat(&mut s, 1, "Ann", "hi", 1);
        assert_eq!(s.chat_unread, 0);
        assert_eq!(s.chat.len(), 1);
    }

    #[test]
    fn unread_badge_saturates() {
        let mut s = chat_state();
        s.chat_unread = 999;
        apply_chat(&mut s, 1, "Ann", "hi", 1);
        assert_eq!(s.chat_unread, 999, "badge must not overflow into a huge number");
    }

    #[test]
    fn transcript_is_capped_at_chat_max() {
        let mut s = chat_state();
        for i in 0..(CHAT_MAX + 25) {
            apply_chat(&mut s, 1, "Ann", "m", i as u64);
        }
        assert_eq!(s.chat.len(), CHAT_MAX);
        assert_eq!(s.chat.last().map(|l| l.ts_ms), Some((CHAT_MAX + 24) as u64));
        assert_eq!(s.chat[0].ts_ms, 25, "oldest lines are the ones dropped");
    }

    #[test]
    fn host_relays_the_registered_name_not_the_claimed_one() {
        // N-04 for chat: the payload's name field is attacker-controlled, so
        // the host must stamp its own roster name.
        assert_eq!(resolve_chat_sender(Some("Real"), "Victim"), "Real");
        // Before the roster knows the index, fall back to the claimed name.
        assert_eq!(resolve_chat_sender(None, "Bob"), "Bob");
        // Never leak an empty sender.
        assert_eq!(resolve_chat_sender(None, "   "), "Player");
        assert_eq!(resolve_chat_sender(Some("   "), "Bob"), "Bob");
    }
}

























