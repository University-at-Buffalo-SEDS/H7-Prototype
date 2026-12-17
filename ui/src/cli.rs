//! Headless commands: `ota`, `status`, `monitor`, `ports`.

use anyhow::{Context, Result, bail};
use clap::{Args, Parser, Subcommand};
use h7_ui::codec::{H7Status, SystemOp, format_packed_version};
use h7_ui::display;
use h7_ui::image::{FirmwareSource, UpdateKind};
use h7_ui::ota::{DEFAULT_CHUNK, OtaClient, OtaConfig};
use h7_ui::ota_runner::{self, OtaEvent, RunOptions};
use h7_ui::serial::{self, SerialTransport};
use h7_ui::session::{BoardPacket, LinkConfig, Session, SessionEvent};
use std::io::Write;
use std::path::PathBuf;
use std::sync::atomic::AtomicBool;
use std::time::{Duration, Instant};

#[derive(Parser, Debug)]
#[command(name = "h7-ui", version, about = "H7 Prototype host UI and CLI (SEDSnet over USB CDC)")]
pub struct Cli {
    #[command(subcommand)]
    pub command: Option<Cmd>,
    /// Options for the GUI when no subcommand is given.
    #[command(flatten)]
    pub gui: GuiArgs,
}

#[derive(Args, Debug, Clone, Default)]
pub struct GuiArgs {
    /// Serial port to preselect (GUI) / connect to.
    #[arg(long, global = false)]
    pub port: Option<String>,
    #[command(flatten)]
    pub link: LinkArgs,
}

#[derive(Args, Debug, Clone, Default)]
pub struct LinkArgs {
    /// Talk without SEDSnet E2E encryption (FORCE_ALL, key id 0x48370001), which is on by
    /// default: for firmware built with --no-encryption.
    #[arg(long)]
    pub no_encrypt: bool,
    /// The default; accepted for older scripts.
    #[arg(long, hide = true, conflicts_with = "no_encrypt")]
    pub encrypt: bool,
    /// Key file: 64 hex characters (default: config/dev_e2e.key).
    #[arg(long, value_name = "FILE")]
    pub key_file: Option<PathBuf>,
}

impl LinkArgs {
    pub fn link(&self) -> Result<LinkConfig> {
        if self.no_encrypt && self.key_file.is_some() {
            eprintln!("note: --key-file does nothing with --no-encrypt");
        }
        LinkConfig::from_key_file(!self.no_encrypt, self.key_file.as_deref())
    }
}

#[derive(Subcommand, Debug)]
pub enum Cmd {
    /// Start the desktop GUI (default).
    Gui(GuiArgs),
    /// List serial ports (the H7 Prototype is marked).
    Ports,
    /// Print the board's H7_STATUS.
    Status {
        /// Serial device (auto-detected by USB VID/PID when omitted).
        #[arg(long)]
        port: Option<String>,
        #[command(flatten)]
        link: LinkArgs,
        /// Seconds to wait for the status packet.
        #[arg(long, default_value_t = 10.0)]
        timeout: f64,
    },
    /// Print every decoded packet and firmware log line.
    Monitor {
        /// Serial device (auto-detected by USB VID/PID when omitted).
        #[arg(long)]
        port: Option<String>,
        #[command(flatten)]
        link: LinkArgs,
        /// Hide H7_ADC_SAMPLES / H7_ADC_BLOCK lines.
        #[arg(long)]
        quiet_data: bool,
    },
    /// Reboot the board into its bootloader, which then waits for firmware (build.py flash --link usb).
    Recovery {
        /// Serial device (auto-detected by USB VID/PID when omitted).
        #[arg(long)]
        port: Option<String>,
        #[command(flatten)]
        link: LinkArgs,
    },
    /// Update firmware over SEDSnet (.seds, .launchcore.img or .lcbundle).
    Ota {
        /// Serial device (auto-detected by USB VID/PID when omitted).
        #[arg(long)]
        port: Option<String>,
        /// Firmware file.
        file: PathBuf,
        #[command(flatten)]
        link: LinkArgs,
        /// CHUNK data size in bytes (multiple of 32; capped by the board's max_chunk).
        #[arg(long, default_value_t = DEFAULT_CHUNK)]
        chunk: usize,
        /// Install only the bootloader. Without one of these three options, the board gets
        /// what it needs: the application, and the bootloader when the file has a newer one.
        #[arg(long)]
        bootloader: bool,
        /// Install only the application.
        #[arg(long, conflicts_with = "bootloader")]
        application: bool,
        /// Install both in one transfer (what happens anyway when both are needed).
        #[arg(long, conflicts_with_all = ["bootloader", "application"])]
        combined: bool,
        /// Retries per request on timeout.
        #[arg(long, default_value_t = 5)]
        retries: u32,
        /// Response timeout per request, in milliseconds.
        #[arg(long, default_value_t = 2000)]
        timeout_ms: u64,
        /// Do not wait for the board to reboot and report its new version.
        #[arg(long)]
        no_wait: bool,
    },
}

fn open_session(port: &str, link: &LinkConfig) -> Result<Session> {
    let t = SerialTransport::open(port)?;
    Session::new(Box::new(t), link)
}

pub fn run(cmd: Cmd) -> Result<i32> {
    match cmd {
        Cmd::Gui(_) => unreachable!(),
        Cmd::Ports => {
            let ports = serial::list_ports();
            if ports.is_empty() {
                println!("no serial ports found");
            }
            for p in ports {
                println!("{}{}\t{}", if p.is_h7 { "* " } else { "  " }, p.name, p.description);
            }
            Ok(0)
        }
        Cmd::Status { port, link, timeout } => {
            let port = serial::resolve_port(port.as_deref())?;
            let link = link.link()?;
            let mut s = open_session(&port, &link)?;
            let st = wait_status(&mut s, Duration::from_secs_f64(timeout)).context("waiting for H7_STATUS")?;
            println!("H7 Prototype on {port}");
            for (k, v) in display::status_lines(&st) {
                println!("  {k:<20} {v}");
            }
            Ok(0)
        }
        Cmd::Recovery { port, link } => {
            let port = serial::resolve_port(port.as_deref())?;
            let mut s = open_session(&port, &link.link()?)?;
            wait_status(&mut s, Duration::from_secs(10)).context("the board does not answer")?;
            s.send_system(SystemOp::RebootToRecovery)?;
            let sent = Instant::now();
            // The port goes away when the board resets.
            while sent.elapsed() < Duration::from_secs(5) {
                if s.pump().is_err() {
                    println!("the board is rebooting into recovery");
                    return Ok(0);
                }
            }
            bail!("the board did not reboot (an update may be running)")
        }
        Cmd::Monitor { port, link, quiet_data } => monitor(port, link.link()?, quiet_data),
        Cmd::Ota { port, file, link, chunk, bootloader, application, combined, retries, timeout_ms, no_wait } => {
            let link = link.link()?;
            let source = FirmwareSource::load(&file)?;
            let kind = if bootloader {
                UpdateKind::Bootloader
            } else if application {
                UpdateKind::Application
            } else if combined {
                UpdateKind::Combined
            } else {
                source.default_kind()
            };
            eprintln!("firmware: {}", source.describe());
            if chunk == 0 || chunk % 32 != 0 {
                bail!("--chunk must be a non-zero multiple of 32");
            }
            let port = serial::resolve_port(port.as_deref())?;
            let cfg = OtaConfig {
                chunk_size: chunk,
                max_retries: retries,
                response_timeout: Duration::from_millis(timeout_ms),
                ..OtaConfig::default()
            };
            ota(&port, &link, source, kind, cfg, !no_wait)
        }
    }
}

fn wait_status(s: &mut Session, timeout: Duration) -> Result<H7Status> {
    s.wait_for_board(timeout).ok();
    let _ = s.send_system(SystemOp::SendStatus);
    s.wait_for_packet(timeout, |p| match p {
        BoardPacket::Status(st) => Some(*st),
        _ => None,
    })
}

fn monitor(port: Option<String>, link: LinkConfig, quiet_data: bool) -> Result<i32> {
    let start = Instant::now();
    loop {
        let name = match serial::resolve_port(port.as_deref()) {
            Ok(n) => n,
            Err(e) => {
                eprintln!("{e:#}; retrying");
                std::thread::sleep(Duration::from_secs(1));
                continue;
            }
        };
        let mut s = match open_session(&name, &link) {
            Ok(s) => s,
            Err(e) => {
                eprintln!("{e:#}; retrying");
                std::thread::sleep(Duration::from_secs(1));
                continue;
            }
        };
        eprintln!("connected to {name}");
        let _ = s.send_system(SystemOp::SendStatus);
        let _ = s.send_system(SystemOp::SendConfig);
        let mut seen_board = false;
        let mut last_stats = Instant::now();
        let r: Result<()> = loop {
            if let Err(e) = s.pump() {
                break Err(e.into());
            }
            if !seen_board && s.board_visible() {
                seen_board = true;
                println!("[{:9.3}] discovery: board \"H7\" reachable", start.elapsed().as_secs_f64());
            }
            for ev in s.take_events() {
                let t = start.elapsed().as_secs_f64();
                match ev {
                    SessionEvent::Log(l) => println!("[{t:9.3}] LOG {}", l.trim_end()),
                    SessionEvent::Packet(p) => {
                        if quiet_data && matches!(p.packet, BoardPacket::AdcSamples(_) | BoardPacket::AdcBlock(_)) {
                            continue;
                        }
                        println!("[{t:9.3}] {} {}", p.sender, display::packet_line(&p.packet));
                    }
                }
            }
            if last_stats.elapsed() > Duration::from_secs(10) {
                last_stats = Instant::now();
                let st = s.stats();
                eprintln!(
                    "link: rx {} frames ({}), tx {} frames, crc errors {}, bad headers {}, discarded {} B",
                    st.deframer.frames,
                    display::bytes(st.deframer.bytes_in),
                    st.frames_tx,
                    st.deframer.crc_errors,
                    st.deframer.bad_headers,
                    st.deframer.discarded_bytes
                );
            }
        };
        if let Err(e) = r {
            eprintln!("disconnected: {e:#}; reconnecting");
        }
        std::thread::sleep(Duration::from_millis(500));
    }
}

fn ota(port: &str, link: &LinkConfig, source: FirmwareSource, kind: UpdateKind, cfg: OtaConfig, wait: bool) -> Result<i32> {
    let mut s = open_session(port, link)?;
    s.wait_for_board(Duration::from_secs(10))?;
    let before = wait_status(&mut s, Duration::from_secs(3)).ok();
    if let Some(b) = &before {
        eprintln!(
            "board: slot {} app {} bootloader {}",
            h7_ui::codec::slot_name(b.active_slot),
            format_packed_version(b.app_version),
            b.bootloader_version
        );
    }
    let mut client = OtaClient::new(source, kind, cfg);
    let cancel = AtomicBool::new(false);
    let mut on_event = |e: OtaEvent| match e {
        OtaEvent::Log(l) => eprintln!("\r{l:<78}"),
        OtaEvent::Progress { progress, bytes_per_sec } => {
            let pct = if progress.total > 0 { 100.0 * progress.acked as f64 / progress.total as f64 } else { 0.0 };
            eprint!(
                "\r{:>6.1}%  {}/{} bytes  {:.1} KiB/s  retries {}   ",
                pct,
                progress.acked,
                progress.total,
                bytes_per_sec / 1024.0,
                progress.retries
            );
            let _ = std::io::stderr().flush();
        }
    };
    let outcome = ota_runner::run_ota(&mut s, &mut client, &RunOptions::default(), &cancel, &mut on_event, &mut |_| {})?;
    eprintln!();
    eprintln!(
        "transfer complete: {} bytes, {} retries; FINISH {}",
        outcome.bytes_sent,
        outcome.retries,
        if outcome.finish_confirmed { "accepted" } else { "not confirmed (board may be resetting)" }
    );
    if !wait {
        return Ok(0);
    }
    // Wait for the reset: keep pumping until the port goes away (or 5 s).
    let t = Instant::now();
    let mut saw_disconnect = false;
    while t.elapsed() < Duration::from_secs(5) {
        if s.pump().is_err() {
            saw_disconnect = true;
            break;
        }
    }
    drop(s);
    eprintln!("waiting for the board to reboot...");
    let deadline = Instant::now() + Duration::from_secs(90);
    let pre_uptime = before.map(|b| b.uptime_ms);
    while Instant::now() < deadline {
        std::thread::sleep(Duration::from_millis(500));
        let name = if serial::port_exists(port) {
            port.to_string()
        } else if let Some(p) = serial::find_board_port() {
            p
        } else {
            continue;
        };
        let Ok(mut s) = open_session(&name, link) else { continue };
        let Ok(st) = wait_status(&mut s, Duration::from_secs(5)) else { continue };
        let rebooted = saw_disconnect || pre_uptime.is_none_or(|u| st.uptime_ms < u);
        if !rebooted {
            continue;
        }
        return match ota_runner::verify_after_reboot(&outcome, &st) {
            Ok(m) => {
                println!("{m}");
                Ok(0)
            }
            Err(m) => {
                eprintln!("error: {m}");
                Ok(2)
            }
        };
    }
    bail!("board did not come back within 90 s")
}
