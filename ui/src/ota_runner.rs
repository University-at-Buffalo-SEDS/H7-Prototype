//! Drives an [`OtaClient`] over a SEDSnet P2P stream on a [`Session`].

use crate::ota::{OTA_PORT, OtaClient, OtaOutcome, OtaProgress, OtaStep};
use crate::schema::BOARD_HOSTNAME;
use crate::session::Session;
use anyhow::{Result, anyhow, bail};
use sedsnet::router::{P2pStreamEventKind, P2pStreamId};
use std::sync::atomic::{AtomicBool, Ordering};
use std::time::{Duration, Instant};

#[derive(Debug, Clone)]
pub enum OtaEvent {
    Log(String),
    Progress { progress: OtaProgress, bytes_per_sec: f64 },
}

#[derive(Debug, Clone)]
pub struct RunOptions {
    pub discovery_timeout: Duration,
    pub connect_timeout: Duration,
    pub connect_attempts: u32,
}

impl Default for RunOptions {
    fn default() -> Self {
        Self { discovery_timeout: Duration::from_secs(10), connect_timeout: Duration::from_secs(3), connect_attempts: 3 }
    }
}

/// Pick an ephemeral stream port in 49152..=65535.
pub fn ephemeral_port() -> u16 {
    let seed = std::time::SystemTime::now()
        .duration_since(std::time::UNIX_EPOCH)
        .map(|d| d.subsec_nanos())
        .unwrap_or(0)
        ^ std::process::id().wrapping_mul(2_654_435_761);
    49152 + (seed % 16384) as u16
}

/// Run a complete transfer. `idle` is called on every pump cycle so the caller
/// can forward packets / observe commands; `cancel` aborts (ABORT is sent if
/// BEGIN was accepted).
pub fn run_ota(
    session: &mut Session,
    client: &mut OtaClient,
    opts: &RunOptions,
    cancel: &AtomicBool,
    progress: &mut dyn FnMut(OtaEvent),
    idle: &mut dyn FnMut(&mut Session),
) -> Result<OtaOutcome> {
    progress(OtaEvent::Log(format!("waiting for board \"{BOARD_HOSTNAME}\" discovery")));
    session.wait_for_board(opts.discovery_timeout)?;
    let port = ephemeral_port();
    session.bind_stream_port(port)?;
    let result = (|| {
        let stream = connect(session, port, opts, cancel, progress, idle)?;
        let r = transfer(session, stream, client, cancel, progress, idle);
        match &r {
            Ok(_) => session.stream_close(stream),
            Err(_) => {
                if let Some(abort) = client.abort() {
                    progress(OtaEvent::Log("sending ABORT".into()));
                    let _ = session.stream_send(stream, &abort);
                    // Give the ABORT a moment to reach the board.
                    let until = Instant::now() + Duration::from_millis(300);
                    while Instant::now() < until {
                        if session.pump().is_err() {
                            break;
                        }
                        while session.next_p2p_event().is_some() {}
                    }
                }
                session.stream_reset(stream);
            }
        }
        r
    })();
    session.clear_stream_port(port);
    result
}

fn connect(
    session: &mut Session,
    port: u16,
    opts: &RunOptions,
    cancel: &AtomicBool,
    progress: &mut dyn FnMut(OtaEvent),
    idle: &mut dyn FnMut(&mut Session),
) -> Result<P2pStreamId> {
    for attempt in 1..=opts.connect_attempts {
        progress(OtaEvent::Log(format!(
            "opening OTA stream to {BOARD_HOSTNAME}:{OTA_PORT} from port {port} (attempt {attempt})"
        )));
        let id = session.open_stream(BOARD_HOSTNAME, OTA_PORT, port)?;
        let deadline = Instant::now() + opts.connect_timeout;
        while Instant::now() < deadline {
            if cancel.load(Ordering::Relaxed) {
                session.stream_reset(id);
                bail!("cancelled");
            }
            session.pump()?;
            idle(session);
            while let Some(ev) = session.next_p2p_event() {
                if ev.stream_id != id {
                    continue;
                }
                match ev.kind {
                    P2pStreamEventKind::Connected | P2pStreamEventKind::Accepted => return Ok(id),
                    P2pStreamEventKind::Closed | P2pStreamEventKind::Reset => {
                        bail!("board refused the OTA stream (no service on port {OTA_PORT}?)")
                    }
                    P2pStreamEventKind::Data => {}
                }
            }
        }
        session.stream_reset(id);
    }
    bail!("could not connect to the OTA service on {BOARD_HOSTNAME}:{OTA_PORT}")
}

fn transfer(
    session: &mut Session,
    stream: P2pStreamId,
    client: &mut OtaClient,
    cancel: &AtomicBool,
    progress: &mut dyn FnMut(OtaEvent),
    idle: &mut dyn FnMut(&mut Session),
) -> Result<OtaOutcome> {
    let started = Instant::now();
    let mut last_progress = Instant::now() - Duration::from_secs(1);
    let mut step = client.start();
    let mut deadline = Instant::now();
    loop {
        for l in client.take_log() {
            progress(OtaEvent::Log(l));
        }
        match step {
            OtaStep::Send(req) => {
                session.stream_send(stream, &req)?;
                deadline = Instant::now() + client.timeout();
            }
            OtaStep::Wait => {}
            OtaStep::Done(out) => {
                let p = client.progress();
                progress(OtaEvent::Progress { progress: p, bytes_per_sec: rate(p.acked, started) });
                return Ok(out);
            }
            OtaStep::Failed(e) => return Err(anyhow!(e)),
        }
        // Wait for the response.
        step = loop {
            if cancel.load(Ordering::Relaxed) {
                bail!("cancelled by user");
            }
            session.pump()?;
            idle(session);
            let mut next = None;
            while let Some(ev) = session.next_p2p_event() {
                if ev.stream_id != stream {
                    continue;
                }
                match ev.kind {
                    P2pStreamEventKind::Data => {
                        let s = client.on_response(&ev.payload);
                        if !matches!(s, OtaStep::Wait) {
                            next = Some(s);
                            break;
                        }
                    }
                    P2pStreamEventKind::Closed | P2pStreamEventKind::Reset => {
                        if client.phase() == crate::ota::OtaPhase::Finish {
                            // Board may close as it resets; treat like a timeout.
                            next = Some(client.on_timeout());
                            break;
                        }
                        bail!("board closed the OTA stream");
                    }
                    _ => {}
                }
            }
            if let Some(s) = next {
                break s;
            }
            if Instant::now() > deadline {
                break client.on_timeout();
            }
        };
        if last_progress.elapsed() > Duration::from_millis(100) {
            last_progress = Instant::now();
            let p = client.progress();
            progress(OtaEvent::Progress { progress: p, bytes_per_sec: rate(p.acked, started) });
        }
    }
}

fn rate(bytes: usize, since: Instant) -> f64 {
    let t = since.elapsed().as_secs_f64();
    if t > 0.0 { bytes as f64 / t } else { 0.0 }
}

/// Compare the board's first status after the reboot with what was installed.
pub fn verify_after_reboot(outcome: &OtaOutcome, s: &crate::codec::H7Status) -> Result<String, String> {
    use crate::codec::{format_packed_version, slot_name};
    use crate::image::UpdateKind;
    match outcome.kind {
        UpdateKind::Combined => {
            let want = outcome.bootloader_version.unwrap_or_default();
            let app = verify_after_reboot(&OtaOutcome { kind: UpdateKind::Application, ..outcome.clone() }, s);
            let boot = format!("bootloader version {}", s.bootloader_version);
            match (app, s.bootloader_version == want) {
                (Ok(a), true) => Ok(format!("{a}, {boot}")),
                (Ok(a), false) => Err(format!("{a}, but the board still has {boot}; expected {want}")),
                (Err(a), _) => Err(format!("{a}; {boot}")),
            }
        }
        UpdateKind::Application => {
            let want_slot = outcome.before.target_slot;
            let running = format!(
                "board is running slot {} v{}",
                slot_name(s.active_slot),
                format_packed_version(s.app_version)
            );
            if s.active_slot == want_slot && s.app_version == outcome.image_version {
                Ok(format!("update verified: {running} (confirms itself once the link is up, 5-10 s)"))
            } else {
                Err(format!(
                    "{running}; expected slot {} v{} — the new image may have failed validation or rolled back",
                    slot_name(want_slot),
                    outcome.image_version_string
                ))
            }
        }
        UpdateKind::Bootloader => {
            if s.bootloader_version == outcome.image_version {
                Ok(format!("bootloader update verified: bootloader version {}", s.bootloader_version))
            } else {
                Err(format!(
                    "board reports bootloader version {}; expected {}",
                    s.bootloader_version, outcome.image_version
                ))
            }
        }
    }
}
