//! SCDP ? the loopback bridge protocol between dplayx.dll and the sidecar.
//!
//! One UDP datagram = one SCDP message. The header is exactly 16 bytes and is
//! mirrored byte-for-byte in `dll/dplayx.cpp`; see PROJECT.md ?5.3.
//!
//!   offset  size  field
//!   0       4     magic "SCDP"
//!   4       1     version (1)
//!   5       1     type
//!   6       2     flags
//!   8       2     payload length
//!   10      2     reserved
//!   12      4     session

pub const MAGIC: [u8; 4] = *b"SCDP";
pub const VERSION: u8 = 1;
pub const HEADER_LEN: usize = 16;

pub const T_HELLO: u8 = 1;
pub const T_HELLO_ACK: u8 = 2;
pub const T_HOST_START: u8 = 3;
pub const T_HOST_READY: u8 = 4;
pub const T_JOIN: u8 = 5;
pub const T_JOINED: u8 = 6;
pub const T_SESSIONS: u8 = 7;
pub const T_PEER_JOIN: u8 = 8;
pub const T_PEER_LEAVE: u8 = 9;
pub const T_DATA: u8 = 10;
pub const T_QUALITY: u8 = 11;
pub const T_ERROR: u8 = 12;
pub const T_BYE: u8 = 13;
pub const T_PLAYER_NAME: u8 = 16;
pub const T_LIST: u8 = 17;
pub const T_SESSIONLOST: u8 = 18;
/// Lobby text chat, DLL <-> sidecar. Payload: u32 sender_dpid, str16 name, str16 text.
pub const T_CHAT: u8 = 19;

#[derive(Debug, Clone)]
pub struct Message {
    pub ty: u8,
    pub flags: u16,
    pub session: u32,
    pub payload: Vec<u8>,
}

impl Message {
    pub fn new(ty: u8, payload: Vec<u8>) -> Self {
        Self { ty, flags: 0, session: 0, payload }
    }

    pub fn encode(&self) -> Option<Vec<u8>> {
        if self.payload.len() > u16::MAX as usize {
            return None; // caller must drop+log, never wrap (R-08)
        }
        let mut out = Vec::with_capacity(HEADER_LEN + self.payload.len());
        out.extend_from_slice(&MAGIC);
        out.push(VERSION);
        out.push(self.ty);
        out.extend_from_slice(&self.flags.to_le_bytes());
        out.extend_from_slice(&(self.payload.len() as u16).to_le_bytes());
        out.extend_from_slice(&0u16.to_le_bytes());
        out.extend_from_slice(&self.session.to_le_bytes());
        out.extend_from_slice(&self.payload);
        Some(out)
    }

    pub fn decode(buf: &[u8]) -> Option<Self> {
        if buf.len() < HEADER_LEN || &buf[0..4] != MAGIC || buf[4] != VERSION {
            return None;
        }
        let ty = buf[5];
        let flags = u16::from_le_bytes([buf[6], buf[7]]);
        let len = u16::from_le_bytes([buf[8], buf[9]]) as usize;
        let session = u32::from_le_bytes([buf[12], buf[13], buf[14], buf[15]]);
        if buf.len() < HEADER_LEN + len {
            return None;
        }
        Some(Self { ty, flags, session, payload: buf[HEADER_LEN..HEADER_LEN + len].to_vec() })
    }
}

// ---------------------------------------------------------------------------
// Payload builder / reader (little-endian, matching the C++ side)
// ---------------------------------------------------------------------------
#[derive(Default)]
pub struct Buf(pub Vec<u8>);

impl Buf {
    pub fn u8(&mut self, v: u8) -> &mut Self { self.0.push(v); self }
    pub fn u16(&mut self, v: u16) -> &mut Self { self.0.extend_from_slice(&v.to_le_bytes()); self }
    pub fn u32(&mut self, v: u32) -> &mut Self { self.0.extend_from_slice(&v.to_le_bytes()); self }
    pub fn raw(&mut self, v: &[u8]) -> &mut Self { self.0.extend_from_slice(v); self }
    pub fn str16(&mut self, s: &str) -> &mut Self {
        let b = s.as_bytes();
        let n = b.len().min(u16::MAX as usize);
        self.u16(n as u16);
        self.raw(&b[..n])
    }
}

pub struct Rd<'a> {
    pub p: &'a [u8],
    pub off: usize,
}

#[allow(dead_code)]
impl<'a> Rd<'a> {
    pub fn new(p: &'a [u8]) -> Self { Self { p, off: 0 } }
    pub fn u8(&mut self) -> Option<u8> {
        let v = *self.p.get(self.off)?;
        self.off += 1;
        Some(v)
    }
    pub fn u16(&mut self) -> Option<u16> {
        let b = self.p.get(self.off..self.off + 2)?;
        self.off += 2;
        Some(u16::from_le_bytes([b[0], b[1]]))
    }
    pub fn u32(&mut self) -> Option<u32> {
        let b = self.p.get(self.off..self.off + 4)?;
        self.off += 4;
        Some(u32::from_le_bytes([b[0], b[1], b[2], b[3]]))
    }
    pub fn str16(&mut self) -> Option<String> {
        let n = self.u16()? as usize;
        let b = self.p.get(self.off..self.off + n)?;
        self.off += n;
        Some(String::from_utf8_lossy(b).into_owned())
    }
    pub fn remaining(&self) -> &'a [u8] { &self.p[self.off..] }
}

// ---------------------------------------------------------------------------
// High-level constructors
// ---------------------------------------------------------------------------
pub fn hello_ack(endpoint_id: &str, status: u32) -> Message {
    let mut b = Buf::default();
    b.u32(status).str16(endpoint_id);
    Message::new(T_HELLO_ACK, b.0)
}

pub fn host_ready(status: u32, guid: &[u8; 16]) -> Message {
    let mut b = Buf::default();
    b.u32(status).raw(guid);
    Message::new(T_HOST_READY, b.0)
}

pub fn joined(status: u32, self_index: u32, peers: &[(u32, String)], session: &str) -> Message {
    joined_max(status, self_index, peers, session, 8)
}

pub fn joined_max(status: u32, self_index: u32, peers: &[(u32, String)], session: &str, max: u32) -> Message {
    let mut b = Buf::default();
    b.u32(status).u32(self_index).u32(peers.len() as u32);
    for (i, n) in peers { b.u32(*i).str16(n); }
    b.str16(session);
    b.u16(max.clamp(2, 8) as u16);
    Message::new(T_JOINED, b.0)
}

pub fn session_entry(
    guid: &[u8; 16], players: u32, max: u32, kind: u8, name: &str, endpoint: &str,
) -> Buf {
    let mut b = Buf::default();
    b.raw(guid).u32(players).u32(max).u8(kind).str16(name).str16(endpoint);
    b
}

pub fn sessions(entries: &[Buf]) -> Message {
    let mut b = Buf::default();
    b.u32(entries.len() as u32);
    for e in entries { b.raw(&e.0); }
    Message::new(T_SESSIONS, b.0)
}

pub fn peer_join(index: u32, name: &str) -> Message {
    let mut b = Buf::default();
    b.u32(index).str16(name);
    Message::new(T_PEER_JOIN, b.0)
}

pub fn peer_leave(index: u32) -> Message {
    let mut b = Buf::default();
    b.u32(index);
    Message::new(T_PEER_LEAVE, b.0)
}

pub fn data(bytes: &[u8]) -> Message { Message::new(T_DATA, bytes.to_vec()) }

pub fn quality(index: u32, direct: bool, rtt_ms: u16) -> Message {
    let mut b = Buf::default();
    b.u32(index).u8(if direct { 1 } else { 0 }).u16(rtt_ms);
    Message::new(T_QUALITY, b.0)
}

pub fn error(code: u32, text: &str) -> Message {
    let mut b = Buf::default();
    b.u32(code).str16(text);
    Message::new(T_ERROR, b.0)
}

/// Lobby chat: u32 sender DPID, str16 sender name, str16 text.
pub fn chat(sender_dpid: u32, sender_name: &str, text: &str) -> Message {
    let mut b = Buf::default();
    b.u32(sender_dpid).str16(sender_name).str16(text);
    Message::new(T_CHAT, b.0)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn header_is_sixteen_bytes() {
        let m = Message::new(T_HELLO, vec![1, 2, 3]);
        let e = m.encode().unwrap();
        assert_eq!(e.len(), HEADER_LEN + 3);
        assert_eq!(&e[0..4], b"SCDP");
        assert_eq!(e[4], VERSION);
        assert_eq!(e[5], T_HELLO);
        assert_eq!(u16::from_le_bytes([e[8], e[9]]), 3);
    }

    #[test]
    fn roundtrip_rejects_bad_magic_and_truncation() {
        let m = Message::new(T_DATA, b"hello".to_vec());
        let mut e = m.encode().unwrap();
        assert!(Message::decode(&e).is_some());
        e[0] = b'X';
        assert!(Message::decode(&e).is_none());
        let mut t = m.encode().unwrap();
        t.truncate(HEADER_LEN + 2);
        assert!(Message::decode(&t).is_none());
    }

    #[test]
    fn oversize_payload_is_rejected_not_wrapped() {
        let big = vec![0u8; u16::MAX as usize + 1];
        let m = Message::new(T_DATA, big);
        assert!(m.encode().is_none());
    }

    #[test]
    fn joined_payload_layout_matches_cpp_reader() {
        let peers = vec![(0u32, "Host".to_string()), (1u32, "Bob".to_string())];
        let m = joined(0, 1, &peers, "Castle");
        let mut r = Rd::new(&m.payload);
        assert_eq!(r.u32(), Some(0));
        assert_eq!(r.u32(), Some(1));
        assert_eq!(r.u32(), Some(2));
        assert_eq!(r.u32(), Some(0));
        assert_eq!(r.str16().as_deref(), Some("Host"));
        assert_eq!(r.u32(), Some(1));
        assert_eq!(r.str16().as_deref(), Some("Bob"));
        assert_eq!(r.str16().as_deref(), Some("Castle"));
    }

    #[test]
    fn chat_payload_roundtrips() {
        let m = chat(2, "Bob", "hello there");
        assert_eq!(m.ty, T_CHAT);
        let mut r = Rd::new(&m.payload);
        assert_eq!(r.u32(), Some(2));
        assert_eq!(r.str16().as_deref(), Some("Bob"));
        assert_eq!(r.str16().as_deref(), Some("hello there"));
    }

    #[test]
    fn chat_handles_empty_text_and_unicode() {
        let m = chat(0, "Host", "");
        assert_eq!(m.ty, T_CHAT);
        let m2 = chat(1, "Zo\u{eb}", "caf\u{e9}!");
        let mut r = Rd::new(&m2.payload);
        assert_eq!(r.u32(), Some(1));
        assert_eq!(r.str16().as_deref(), Some("Zo\u{eb}"));
        assert_eq!(r.str16().as_deref(), Some("caf\u{e9}!"));
    }
}




