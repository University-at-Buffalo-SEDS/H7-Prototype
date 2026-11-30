//! Background I/O thread: owns the serial port and the SEDSnet router.
//!
//! The GUI sends [`Command`]s and receives [`Event`]s over channels. The worker
//! pumps the session every ~5 ms (the serial read timeout), handles automatic
//! reconnection, recording of capture blocks, and runs OTA transfers inline.

use crate::capture::{GapTracker, Recorder};
use crate::codec::{H7Config, H7Status};
use crate::image::{FirmwareSource, UpdateKind};
use crate::ota::{OtaClient, OtaConfig, OtaOutcome};
use crate::ota_runner::{self, OtaEvent, RunOptions};
use crate::serial::{self, SerialTransport};
use crate::session::{BoardPacket, LinkConfig, RxPacket, Session, SessionEvent, Transport};
use sedsnet::config::DataType;
use std::path::PathBuf;
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::mpsc::{Receiver, Sender, TryRecvError, channel};
use std::sync::Arc;
use std::time::{Duration, Instant};

pub enum Command {
    Connect { port: String, link: LinkConfig, auto_reconnect: bool },
    Disconnect,
    SetAutoReconnect(bool),
    Send { ty: DataType, payload: Vec<u8>, what: String },
    StartRecording { csv: Option<PathBuf>, bin: Option<PathBuf> },
    StopRecording,
    ResetCaptureStats,
    StartOta { source: Box<FirmwareSource>, kind: UpdateKind, cfg: OtaConfig },
    CancelOta,
    Shutdown,
}

#[derive(Debug, Clone, Default)]
pub struct LinkStats {
    pub connected: bool,
    pub port: String,
    pub board_visible: bool,
    pub frames_rx: u64,
    pub frames_tx: u64,
    pub crc_errors: u64,
    pub bad_headers: u64,
    pub discarded_bytes: u64,
    pub logs: u64,
    pub bytes_rx: u64,
    pub bytes_tx: u64,
    pub rx_bps: f64,
    pub tx_bps: f64,
    pub router_errors: u64,
    pub last_router_error: Option<String>,
    pub reconnects: u64,
    // capture stream
    pub blocks: u64,
    pub block_frames: u64,
    pub block_gaps: u64,
    pub block_missing_frames: u64,
    pub capture_id: Option<u32>,
    // recording
    pub recording: bool,
    pub recorded_blocks: u64,
    pub recorded_frames: u64,
    pub recording_paths: Vec<PathBuf>,
}

#[derive(Debug, Clone)]
pub enum OtaUiEvent {
    Started(String),
    Log(String),
    Progress { acked: usize, total: usize, retries: u32, bytes_per_sec: f64 },
    /// Transfer + FINISH done; waiting for reboot.
    Transferred(OtaOutcome),
    /// Post-reboot verification result (Ok = matches the expected image).
    Verified(Result<String, String>),
    Failed(String),
}

#[derive(Debug, Clone)]
pub enum Event {
    Connecting(String),
    Connected(String),
    Disconnected(String),
    BoardDiscovered,
    Packet(RxPacket),
    BoardLog(String),
    Info(String),
    Error(String),
    Stats(LinkStats),
    Ota(OtaUiEvent),
}

pub struct WorkerHandle {
    pub tx: Sender<Command>,
    pub rx: Receiver<Event>,
    join: Option<std::thread::JoinHandle<()>>,
}

impl WorkerHandle {
    pub fn send(&self, c: Command) {
        let _ = self.tx.send(c);
    }
}

impl Drop for WorkerHandle {
    fn drop(&mut self) {
        let _ = self.tx.send(Command::Shutdown);
        if let Some(j) = self.join.take() {
            let _ = j.join();
        }
    }
}

/// How the worker opens a transport for a port name.
pub type Opener = Box<dyn Fn(&str) -> anyhow::Result<Box<dyn Transport>> + Send>;

pub fn serial_opener() -> Opener {
    Box::new(|name| Ok(Box::new(SerialTransport::open(name)?) as Box<dyn Transport>))
}

/// Spawn the worker. `notify` is called after events are queued (e.g. to
/// request a GUI repaint).
pub fn spawn(opener: Opener, notify: Box<dyn Fn() + Send>) -> WorkerHandle {
    let (ctx, crx) = channel();
    let (etx, erx) = channel();
    let join = std::thread::Builder::new()
        .name("h7-io".into())
        .spawn(move || Worker::new(crx, etx, opener, notify).run())
        .expect("spawn I/O thread");
    WorkerHandle { tx: ctx, rx: erx, join: Some(join) }
}

struct Verify {
    outcome: OtaOutcome,
    uptime_at_finish: Option<u32>,
    saw_disconnect: bool,
    deadline: Instant,
}

struct Worker {
    rx: Receiver<Command>,
    tx: Sender<Event>,
    opener: Opener,
    notify: Box<dyn Fn() + Send>,
    session: Option<Session>,
    desired: Option<(String, LinkConfig)>,
    auto_reconnect: bool,
    next_retry: Instant,
    board_seen: bool,
    stats: LinkStats,
    last_rate: (Instant, u64, u64),
    last_stats_emit: Instant,
    gaps: GapTracker,
    recorder: Option<Recorder>,
    config: H7Config,
    last_status: Option<H7Status>,
    verify: Option<Verify>,
    deferred: Vec<Command>,
    shutdown: bool,
}

impl Worker {
    fn new(rx: Receiver<Command>, tx: Sender<Event>, opener: Opener, notify: Box<dyn Fn() + Send>) -> Self {
        Self {
            rx,
            tx,
            opener,
            notify,
            session: None,
            desired: None,
            auto_reconnect: true,
            next_retry: Instant::now(),
            board_seen: false,
            stats: LinkStats::default(),
            last_rate: (Instant::now(), 0, 0),
            last_stats_emit: Instant::now(),
            gaps: GapTracker::default(),
            recorder: None,
            config: H7Config::default(),
            last_status: None,
            verify: None,
            deferred: Vec::new(),
            shutdown: false,
        }
    }

    fn emit(&self, e: Event) {
        let _ = self.tx.send(e);
    }

    fn run(mut self) {
        while !self.shutdown {
            // Commands
            let cmds: Vec<Command> = std::mem::take(&mut self.deferred);
            for c in cmds {
                self.handle_command(c);
            }
            loop {
                match self.rx.try_recv() {
                    Ok(c) => self.handle_command(c),
                    Err(TryRecvError::Empty) => break,
                    Err(TryRecvError::Disconnected) => {
                        self.shutdown = true;
                        break;
                    }
                }
            }
            if self.shutdown {
                break;
            }
            // I/O
            if let Some(s) = self.session.as_mut() {
                let r = s.pump();
                let events = s.take_events();
                self.handle_session_events(events);
                if let Err(e) = r {
                    self.drop_session(format!("I/O error: {e}"));
                }
            } else {
                self.maybe_reconnect();
                std::thread::sleep(Duration::from_millis(20));
            }
            self.check_verify_timeout();
            self.emit_stats(false);
            (self.notify)();
        }
        if let Some(r) = self.recorder.take() {
            let _ = r.finish();
        }
    }

    fn handle_command(&mut self, c: Command) {
        match c {
            Command::Connect { port, link, auto_reconnect } => {
                self.drop_session_quiet();
                self.desired = Some((port, link));
                self.auto_reconnect = auto_reconnect;
                self.next_retry = Instant::now();
                self.try_connect(true);
            }
            Command::Disconnect => {
                self.desired = None;
                self.verify = None;
                if self.session.is_some() {
                    self.drop_session("disconnected by user".into());
                }
            }
            Command::SetAutoReconnect(v) => self.auto_reconnect = v,
            Command::Send { ty, payload, what } => match self.session.as_mut() {
                Some(s) => match s.send(ty, &payload) {
                    Ok(()) => self.emit(Event::Info(format!("sent {what}"))),
                    Err(e) => self.emit(Event::Error(format!("{what}: {e:#}"))),
                },
                None => self.emit(Event::Error(format!("{what}: not connected"))),
            },
            Command::StartRecording { csv, bin } => {
                if let Some(r) = self.recorder.take() {
                    let _ = r.finish();
                }
                match Recorder::start(csv.as_deref(), bin.as_deref()) {
                    Ok(r) => {
                        self.emit(Event::Info(format!(
                            "recording capture blocks to {}",
                            r.paths().iter().map(|p| p.display().to_string()).collect::<Vec<_>>().join(", ")
                        )));
                        self.recorder = Some(r);
                    }
                    Err(e) => self.emit(Event::Error(format!("recording: {e:#}"))),
                }
            }
            Command::StopRecording => {
                if let Some(r) = self.recorder.take() {
                    let msg = format!("recording stopped: {} blocks, {} frames", r.blocks, r.frames);
                    match r.finish() {
                        Ok(()) => self.emit(Event::Info(msg)),
                        Err(e) => self.emit(Event::Error(format!("closing recording: {e:#}"))),
                    }
                }
            }
            Command::ResetCaptureStats => self.gaps.reset(),
            Command::StartOta { source, kind, cfg } => self.run_ota(*source, kind, cfg),
            Command::CancelOta => {}
            Command::Shutdown => self.shutdown = true,
        }
    }

    fn try_connect(&mut self, user: bool) {
        let Some((port, link)) = self.desired.clone() else { return };
        let mut name = port.clone();
        if !serial::port_exists(&name) {
            // After a reboot the device may re-enumerate under a different name.
            if let Some(p) = serial::find_board_port() {
                name = p;
            }
        }
        self.emit(Event::Connecting(name.clone()));
        let r = (self.opener)(&name).and_then(|t| Session::new(t, &link));
        match r {
            Ok(s) => {
                self.session = Some(s);
                self.board_seen = false;
                self.stats.connected = true;
                self.stats.port = name.clone();
                self.last_rate = (Instant::now(), 0, 0);
                self.emit(Event::Connected(name));
                if let Some(s) = self.session.as_mut() {
                    let _ = s.send_system(crate::codec::SystemOp::SendStatus);
                    let _ = s.send_system(crate::codec::SystemOp::SendConfig);
                }
            }
            Err(e) => {
                if user || !self.auto_reconnect {
                    self.emit(Event::Error(format!("connect {name}: {e:#}")));
                }
                self.next_retry = Instant::now() + Duration::from_millis(1000);
            }
        }
    }

    fn maybe_reconnect(&mut self) {
        let want = self.desired.is_some() && (self.auto_reconnect || self.verify.is_some());
        if want && Instant::now() >= self.next_retry {
            self.next_retry = Instant::now() + Duration::from_millis(1000);
            self.stats.reconnects += 1;
            self.try_connect(false);
        }
    }

    fn drop_session_quiet(&mut self) {
        if self.session.take().is_some() {
            self.stats.connected = false;
            self.stats.board_visible = false;
        }
    }

    fn drop_session(&mut self, reason: String) {
        self.drop_session_quiet();
        if let Some(v) = self.verify.as_mut() {
            v.saw_disconnect = true;
        }
        self.next_retry = Instant::now() + Duration::from_millis(500);
        self.emit(Event::Disconnected(reason));
        self.emit_stats(true);
    }

    fn handle_session_events(&mut self, events: Vec<SessionEvent>) {
        if !self.board_seen && self.session.as_ref().is_some_and(|s| s.board_visible()) {
            self.board_seen = true;
            self.stats.board_visible = true;
            self.emit(Event::BoardDiscovered);
        }
        for ev in events {
            match ev {
                SessionEvent::Log(t) => self.emit(Event::BoardLog(t)),
                SessionEvent::Packet(p) => {
                    match &p.packet {
                        BoardPacket::AdcBlock(b) => {
                            let rep = self.gaps.observe(b);
                            if rep.missing_frames > 0 {
                                self.emit(Event::Info(format!(
                                    "capture {}: gap of {} frames before index {}",
                                    b.capture_id, rep.missing_frames, b.first_frame_index
                                )));
                            }
                            if let Some(r) = self.recorder.as_mut()
                                && let Err(e) = r.write_block(b, &b.encode(), &self.config)
                            {
                                self.emit(Event::Error(format!("recording failed, stopped: {e:#}")));
                                self.recorder = None;
                            }
                        }
                        BoardPacket::Config(c) => self.config = *c,
                        BoardPacket::Status(s) => {
                            self.check_verify(s);
                            self.last_status = Some(*s);
                        }
                        _ => {}
                    }
                    self.emit(Event::Packet(p));
                }
            }
        }
    }

    fn emit_stats(&mut self, force: bool) {
        if !force && self.last_stats_emit.elapsed() < Duration::from_millis(250) {
            return;
        }
        self.last_stats_emit = Instant::now();
        if let Some(s) = &self.session {
            let st = s.stats();
            self.stats.frames_rx = st.deframer.frames;
            self.stats.frames_tx = st.frames_tx;
            self.stats.crc_errors = st.deframer.crc_errors;
            self.stats.bad_headers = st.deframer.bad_headers;
            self.stats.discarded_bytes = st.deframer.discarded_bytes;
            self.stats.logs = st.deframer.logs;
            self.stats.bytes_rx = st.deframer.bytes_in;
            self.stats.bytes_tx = st.bytes_tx;
            self.stats.router_errors = st.router_errors;
            self.stats.last_router_error = s.last_router_error().map(str::to_string);
            let (t0, rx0, tx0) = self.last_rate;
            let dt = t0.elapsed().as_secs_f64();
            if dt >= 1.0 {
                self.stats.rx_bps = (st.deframer.bytes_in.saturating_sub(rx0)) as f64 / dt;
                self.stats.tx_bps = (st.bytes_tx.saturating_sub(tx0)) as f64 / dt;
                self.last_rate = (Instant::now(), st.deframer.bytes_in, st.bytes_tx);
            }
        } else {
            self.stats.rx_bps = 0.0;
            self.stats.tx_bps = 0.0;
        }
        self.stats.blocks = self.gaps.blocks;
        self.stats.block_frames = self.gaps.frames;
        self.stats.block_gaps = self.gaps.gaps;
        self.stats.block_missing_frames = self.gaps.missing_frames;
        self.stats.capture_id = self.gaps.capture_id();
        self.stats.recording = self.recorder.is_some();
        if let Some(r) = &self.recorder {
            self.stats.recorded_blocks = r.blocks;
            self.stats.recorded_frames = r.frames;
            self.stats.recording_paths = r.paths();
        }
        self.emit(Event::Stats(self.stats.clone()));
    }

    // ---------------- OTA ----------------

    fn run_ota(&mut self, source: FirmwareSource, kind: UpdateKind, cfg: OtaConfig) {
        let Some(mut session) = self.session.take() else {
            self.emit(Event::Ota(OtaUiEvent::Failed("not connected".into())));
            return;
        };
        self.verify = None;
        self.emit(Event::Ota(OtaUiEvent::Started(source.describe())));
        let cancel = Arc::new(AtomicBool::new(false));
        let mut client = OtaClient::new(source, kind, cfg);
        let tx = self.tx.clone();
        let mut on_progress = |e: OtaEvent| {
            let ev = match e {
                OtaEvent::Log(l) => OtaUiEvent::Log(l),
                OtaEvent::Progress { progress, bytes_per_sec } => OtaUiEvent::Progress {
                    acked: progress.acked,
                    total: progress.total,
                    retries: progress.retries,
                    bytes_per_sec,
                },
            };
            let _ = tx.send(Event::Ota(ev));
        };
        let cancel2 = cancel.clone();
        let mut last_notify = Instant::now();
        let result = {
            let this = &mut *self;
            let mut idle = |s: &mut Session| {
                let evs = s.take_events();
                this.handle_session_events(evs);
                loop {
                    match this.rx.try_recv() {
                        Ok(Command::CancelOta) => cancel2.store(true, Ordering::Relaxed),
                        Ok(Command::Disconnect) => {
                            cancel2.store(true, Ordering::Relaxed);
                            this.deferred.push(Command::Disconnect);
                        }
                        Ok(Command::Shutdown) => {
                            cancel2.store(true, Ordering::Relaxed);
                            this.shutdown = true;
                        }
                        Ok(Command::Send { ty, payload, what }) => {
                            if let Err(e) = s.send(ty, &payload) {
                                let _ = this.tx.send(Event::Error(format!("{what}: {e:#}")));
                            }
                        }
                        Ok(other) => this.deferred.push(other),
                        Err(_) => break,
                    }
                }
                if last_notify.elapsed() > Duration::from_millis(30) {
                    last_notify = Instant::now();
                    this.emit_stats(false);
                    (this.notify)();
                }
            };
            ota_runner::run_ota(&mut session, &mut client, &RunOptions::default(), &cancel, &mut on_progress, &mut idle)
        };
        self.session = Some(session);
        match result {
            Ok(outcome) => {
                self.emit(Event::Ota(OtaUiEvent::Log(if outcome.finish_confirmed {
                    "FINISH accepted; board will reset in ~500 ms".into()
                } else {
                    "FINISH not confirmed (board may already be resetting)".into()
                })));
                self.verify = Some(Verify {
                    outcome: outcome.clone(),
                    uptime_at_finish: self.last_status.map(|s| s.uptime_ms),
                    saw_disconnect: false,
                    deadline: Instant::now() + Duration::from_secs(120),
                });
                self.emit(Event::Ota(OtaUiEvent::Transferred(outcome)));
            }
            Err(e) => self.emit(Event::Ota(OtaUiEvent::Failed(format!("{e:#}")))),
        }
    }

    fn check_verify(&mut self, s: &H7Status) {
        let Some(v) = &self.verify else { return };
        let rebooted = v.saw_disconnect || v.uptime_at_finish.is_some_and(|u| s.uptime_ms < u);
        if !rebooted {
            return;
        }
        let r = ota_runner::verify_after_reboot(&v.outcome, s);
        self.verify = None;
        self.emit(Event::Ota(OtaUiEvent::Verified(r)));
    }

    fn check_verify_timeout(&mut self) {
        if let Some(v) = &self.verify
            && Instant::now() > v.deadline
        {
            self.verify = None;
            self.emit(Event::Ota(OtaUiEvent::Verified(Err(
                "board did not report status after the update within 120 s".into(),
            ))));
        }
    }
}
