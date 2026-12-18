//! A host SEDSnet session over a byte transport (USB CDC or an in-memory pipe).
//!
//! The session owns the host router (hostname `UI`, one packed side `usb`
//! with `reliable_enabled = true`), the deframer and the transport. Call
//! [`Session::pump`] every few milliseconds: it reads bytes, feeds verified
//! frames to the router, runs `router.periodic(0)` and writes queued frames.

use crate::codec::*;
use crate::framing::{self, Deframer, DeframerStats, LinkFrame};
use crate::schema::{self, H7Types};
use anyhow::{Context, Result, anyhow, bail};
use sedsnet::config::DataType;
use sedsnet::router::{
    EndpointHandler, P2pStreamEventKind, P2pStreamId, Router, RouterConfig, RouterE2eEncryptionMode,
    RouterSideId, RouterSideOptions,
};
use std::collections::VecDeque;
use std::io;
use std::sync::mpsc::{Receiver, Sender, channel};
use std::sync::{Arc, Mutex};
use std::time::{Duration, Instant};

/// A bidirectional byte stream. `read` should block for at most a few
/// milliseconds and return `Ok(0)` when nothing arrived.
pub trait Transport: Send {
    fn read(&mut self, buf: &mut [u8]) -> io::Result<usize>;
    fn write_all(&mut self, data: &[u8]) -> io::Result<()>;
}

/// Host link security settings.
#[derive(Debug, Clone, Default)]
pub struct LinkConfig {
    /// Use E2E encryption (mode FORCE_ALL, key id 0x48370001).
    pub encrypt: bool,
    /// 32-byte key (required when `encrypt`).
    pub key: Option<[u8; 32]>,
}

impl LinkConfig {
    pub fn plain() -> Self {
        Self::default()
    }
    pub fn encrypted(key: [u8; 32]) -> Self {
        Self { encrypt: true, key: Some(key) }
    }
    pub fn from_key_file(encrypt: bool, key_file: Option<&std::path::Path>) -> Result<Self> {
        if !encrypt {
            return Ok(Self::plain());
        }
        let path = key_file.map(|p| p.to_path_buf()).unwrap_or_else(schema::default_key_path);
        Ok(Self::encrypted(schema::load_key_file(&path)?))
    }
}

/// Build a router configured exactly like the firmware's peer would expect.
pub fn make_router(hostname: &str, handlers: Vec<EndpointHandler>, link: &LinkConfig) -> Result<Router> {
    let mut cfg = RouterConfig::new(handlers).with_hostname(hostname);
    if link.encrypt {
        let key = link.key.ok_or_else(|| anyhow!("encryption enabled but no key loaded"))?;
        sedsnet::crypto::register_software_key(schema::E2E_KEY_ID, &key)
            .map_err(|e| anyhow!("registering E2E key: {e:?}"))?;
        cfg = cfg
            .with_e2e_encryption(RouterE2eEncryptionMode::ForceAll)
            .with_e2e_key_id(schema::E2E_KEY_ID);
    } else {
        cfg = cfg.with_e2e_encryption(RouterE2eEncryptionMode::Disabled);
    }
    Ok(Router::new(cfg))
}

/// Options for the single `usb` side.
///
/// `max_frame_bytes` keeps every emitted frame within the envelope's 2048-byte
/// limit: SEDSnet discovery/schema frames are larger (~4.8 KB) and are split
/// into CRC-terminated side-transport chunks that the peer router reassembles.
///
/// The firmware opens its side with `seds_router_add_side_packed_small_packets`:
/// most frames then leave out the header and refer to an earlier full one. A
/// side without that transport drops them without an error.
pub fn side_options() -> RouterSideOptions {
    RouterSideOptions { reliable_enabled: true, ..RouterSideOptions::default() }
        .with_small_packet_transport(framing::MAX_PAYLOAD)
}

/// A decoded board -> host packet.
#[derive(Debug, Clone)]
pub enum BoardPacket {
    Status(H7Status),
    AdcSamples([f32; 4]),
    AdcBlock(AdcBlock),
    CaptureStatus(CaptureStatus),
    LedState(LedState),
    DacStatus(DacStatus),
    Sensors(H7Sensors),
    Config(H7Config),
    Other { type_name: String, len: usize },
    DecodeError { type_name: String, error: String },
}

impl BoardPacket {
    pub fn decode(types: &H7Types, ty: DataType, payload: &[u8]) -> Self {
        let r: Result<BoardPacket, CodecError> = if ty == types.status {
            H7Status::decode(payload).map(BoardPacket::Status)
        } else if ty == types.adc_samples {
            decode_adc_samples(payload).map(BoardPacket::AdcSamples)
        } else if ty == types.adc_block {
            AdcBlock::decode(payload).map(BoardPacket::AdcBlock)
        } else if ty == types.capture_status {
            CaptureStatus::decode(payload).map(BoardPacket::CaptureStatus)
        } else if ty == types.led_state {
            LedState::decode(payload).map(BoardPacket::LedState)
        } else if ty == types.dac_status {
            DacStatus::decode(payload).map(BoardPacket::DacStatus)
        } else if ty == types.sensors {
            H7Sensors::decode(payload).map(BoardPacket::Sensors)
        } else if ty == types.config {
            H7Config::decode(payload).map(BoardPacket::Config)
        } else {
            return BoardPacket::Other { type_name: schema::type_name(ty), len: payload.len() };
        };
        r.unwrap_or_else(|e| BoardPacket::DecodeError { type_name: schema::type_name(ty), error: e.to_string() })
    }
}

#[derive(Debug, Clone)]
pub struct RxPacket {
    pub sender: String,
    pub timestamp: u64,
    pub packet: BoardPacket,
}

#[derive(Debug, Clone)]
pub enum SessionEvent {
    Packet(RxPacket),
    Log(String),
}

#[derive(Debug, Clone)]
pub struct P2pEvent {
    pub kind: P2pStreamEventKind,
    pub stream_id: P2pStreamId,
    pub peer: String,
    pub payload: Vec<u8>,
}

#[derive(Debug, Clone, Copy, Default)]
pub struct SessionStats {
    pub deframer: DeframerStats,
    pub frames_tx: u64,
    pub bytes_tx: u64,
    pub router_errors: u64,
}

pub struct Session {
    router: Arc<Router>,
    side: RouterSideId,
    types: H7Types,
    transport: Box<dyn Transport>,
    deframer: Deframer,
    outbox: Arc<Mutex<VecDeque<Vec<u8>>>>,
    rx: Receiver<SessionEvent>,
    events: Vec<SessionEvent>,
    p2p_tx: Sender<P2pEvent>,
    p2p_rx: Receiver<P2pEvent>,
    stats: SessionStats,
    last_error: Option<String>,
    buf: Vec<u8>,
}

impl Session {
    pub fn new(transport: Box<dyn Transport>, link: &LinkConfig) -> Result<Self> {
        let types = schema::types()?;
        let (tx, rx) = channel::<SessionEvent>();
        let handler = EndpointHandler::new_packet_handler(types.ep_host, move |pkt| {
            let packet = BoardPacket::decode(&types, pkt.data_type(), pkt.payload());
            let _ = tx.send(SessionEvent::Packet(RxPacket {
                sender: pkt.sender().to_string(),
                timestamp: pkt.timestamp(),
                packet,
            }));
            Ok(())
        });
        let router = Arc::new(make_router(schema::HOST_HOSTNAME, vec![handler], link)?);
        let outbox = Arc::new(Mutex::new(VecDeque::new()));
        let ob = outbox.clone();
        let side = router.add_side_packed_with_options(
            schema::SIDE_NAME,
            move |bytes: &[u8]| {
                ob.lock().unwrap().push_back(bytes.to_vec());
                Ok(())
            },
            side_options(),
        );
        let (p2p_tx, p2p_rx) = channel();
        let mut s = Self {
            router,
            side,
            types,
            transport,
            deframer: Deframer::new(),
            outbox,
            rx,
            events: Vec::new(),
            p2p_tx,
            p2p_rx,
            stats: SessionStats::default(),
            last_error: None,
            buf: vec![0u8; 16 * 1024],
        };
        let _ = s.router.announce_discovery();
        s.flush()?;
        Ok(s)
    }

    pub fn router(&self) -> &Arc<Router> {
        &self.router
    }
    pub fn types(&self) -> &H7Types {
        &self.types
    }
    pub fn stats(&self) -> SessionStats {
        let mut s = self.stats;
        s.deframer = self.deframer.stats();
        s
    }
    pub fn last_router_error(&self) -> Option<&str> {
        self.last_error.as_deref()
    }

    fn flush(&mut self) -> io::Result<()> {
        loop {
            let next = self.outbox.lock().unwrap().pop_front();
            let Some(frame) = next else { return Ok(()) };
            match framing::encode_frame(&frame) {
                Ok(wire) => {
                    self.transport.write_all(&wire)?;
                    self.stats.frames_tx += 1;
                    self.stats.bytes_tx += wire.len() as u64;
                }
                Err(e) => {
                    self.stats.router_errors += 1;
                    self.last_error = Some(format!("dropping oversized outgoing frame: {e}"));
                }
            }
        }
    }

    /// One I/O cycle. Returns an error only for transport failures.
    pub fn pump(&mut self) -> io::Result<()> {
        // Read whatever is available (bounded so we never starve TX).
        for _ in 0..8 {
            let n = self.transport.read(&mut self.buf)?;
            if n == 0 {
                break;
            }
            let frames = self.deframer.push(&self.buf[..n]);
            for f in frames {
                match f {
                    LinkFrame::Sedsnet(bytes) => {
                        if let Err(e) = self.router.rx_packed_from_side(&bytes, self.side) {
                            self.stats.router_errors += 1;
                            self.last_error = Some(format!("router rx: {e:?}"));
                        }
                    }
                    LinkFrame::Log(text) => self.events.push(SessionEvent::Log(text)),
                }
            }
            if n < self.buf.len() {
                break;
            }
        }
        if let Err(e) = self.router.periodic(0) {
            self.stats.router_errors += 1;
            self.last_error = Some(format!("router periodic: {e:?}"));
        }
        self.flush()?;
        while let Ok(ev) = self.rx.try_recv() {
            self.events.push(ev);
        }
        Ok(())
    }

    /// Take decoded packets and log lines collected by `pump`.
    pub fn take_events(&mut self) -> Vec<SessionEvent> {
        std::mem::take(&mut self.events)
    }

    /// Send a payload of an H7 data type to the board.
    pub fn send(&mut self, ty: DataType, payload: &[u8]) -> Result<()> {
        self.router.log::<u8>(ty, payload).map_err(|e| anyhow!("sending {ty:?}: {e:?}"))?;
        self.flush().context("writing to the serial port")?;
        Ok(())
    }

    pub fn send_system(&mut self, op: SystemOp) -> Result<()> {
        let ty = self.types.system_command;
        self.send(ty, &encode_system_command(op))
    }

    pub fn board_visible(&self) -> bool {
        self.router.resolve_hostname(schema::BOARD_HOSTNAME).is_some()
    }

    /// Pump until the board's hostname is known via discovery.
    pub fn wait_for_board(&mut self, timeout: Duration) -> Result<()> {
        let deadline = Instant::now() + timeout;
        let mut next_announce = Instant::now() + Duration::from_millis(500);
        while !self.board_visible() {
            if Instant::now() > deadline {
                bail!(
                    "board \"{}\" not discovered within {:.1} s (is the encryption setting/key the same as the firmware's?)",
                    schema::BOARD_HOSTNAME,
                    timeout.as_secs_f32()
                );
            }
            if Instant::now() > next_announce {
                let _ = self.router.announce_discovery();
                next_announce = Instant::now() + Duration::from_millis(1000);
            }
            self.pump()?;
        }
        Ok(())
    }

    /// Pump until a packet matching `f` arrives; other events are kept.
    pub fn wait_for_packet<T>(
        &mut self,
        timeout: Duration,
        mut f: impl FnMut(&BoardPacket) -> Option<T>,
    ) -> Result<T> {
        let deadline = Instant::now() + timeout;
        let mut kept = Vec::new();
        let result = loop {
            if Instant::now() > deadline {
                break Err(anyhow!("timed out after {:.1} s", timeout.as_secs_f32()));
            }
            if let Err(e) = self.pump() {
                break Err(e.into());
            }
            let mut found = None;
            for ev in self.take_events() {
                if found.is_none()
                    && let SessionEvent::Packet(p) = &ev
                    && let Some(v) = f(&p.packet)
                {
                    found = Some(v);
                }
                kept.push(ev);
            }
            if let Some(v) = found {
                break Ok(v);
            }
        };
        self.events.splice(0..0, kept);
        result
    }

    // ---------------- P2P streams ----------------

    pub fn bind_stream_port(&mut self, port: u16) -> Result<()> {
        let tx = self.p2p_tx.clone();
        self.router
            .bind_p2p_stream_port(port, move |ev| {
                let _ = tx.send(P2pEvent {
                    kind: ev.kind,
                    stream_id: ev.stream_id,
                    peer: ev.peer_hostname.to_string(),
                    payload: ev.payload.to_vec(),
                });
                Ok(())
            })
            .map_err(|e| anyhow!("binding P2P port {port}: {e:?}"))
    }

    pub fn clear_stream_port(&mut self, port: u16) {
        self.router.clear_p2p_stream_port(port);
    }

    pub fn open_stream(&mut self, host: &str, dst_port: u16, src_port: u16) -> Result<P2pStreamId> {
        let id = self
            .router
            .open_p2p_stream_to_hostname(host, dst_port, src_port)
            .map_err(|e| anyhow!("opening P2P stream to {host}:{dst_port}: {e:?}"))?;
        self.flush()?;
        Ok(id)
    }

    pub fn stream_send(&mut self, id: P2pStreamId, payload: &[u8]) -> Result<()> {
        self.router.send_p2p_stream(id, payload).map_err(|e| anyhow!("P2P send: {e:?}"))?;
        self.flush()?;
        Ok(())
    }

    pub fn stream_close(&mut self, id: P2pStreamId) {
        let _ = self.router.close_p2p_stream(id);
        let _ = self.flush();
    }

    pub fn stream_reset(&mut self, id: P2pStreamId) {
        let _ = self.router.reset_p2p_stream(id);
        let _ = self.flush();
    }

    pub fn next_p2p_event(&mut self) -> Option<P2pEvent> {
        self.p2p_rx.try_recv().ok()
    }
}

// ---------------------------------------------------------------------------
// In-memory transport (tests / simulation)
// ---------------------------------------------------------------------------

/// One end of an in-memory byte pipe.
pub struct MemoryTransport {
    pub tx: Sender<Vec<u8>>,
    pub rx: Receiver<Vec<u8>>,
    pending: VecDeque<u8>,
    pub read_timeout: Duration,
}

impl MemoryTransport {
    /// Create a connected pair.
    pub fn pair() -> (Self, Self) {
        let (a_tx, b_rx) = channel();
        let (b_tx, a_rx) = channel();
        let mk = |tx, rx| Self { tx, rx, pending: VecDeque::new(), read_timeout: Duration::from_millis(1) };
        (mk(a_tx, a_rx), mk(b_tx, b_rx))
    }
}

impl Transport for MemoryTransport {
    fn read(&mut self, buf: &mut [u8]) -> io::Result<usize> {
        if self.pending.is_empty() {
            match self.rx.recv_timeout(self.read_timeout) {
                Ok(v) => self.pending.extend(v),
                Err(std::sync::mpsc::RecvTimeoutError::Timeout) => return Ok(0),
                Err(_) => return Err(io::Error::new(io::ErrorKind::BrokenPipe, "peer closed")),
            }
        }
        while let Ok(v) = self.rx.try_recv() {
            self.pending.extend(v);
        }
        let n = buf.len().min(self.pending.len());
        for (i, b) in self.pending.drain(..n).enumerate() {
            buf[i] = b;
        }
        Ok(n)
    }
    fn write_all(&mut self, data: &[u8]) -> io::Result<()> {
        self.tx
            .send(data.to_vec())
            .map_err(|_| io::Error::new(io::ErrorKind::BrokenPipe, "peer closed"))
    }
}
