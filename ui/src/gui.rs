//! egui desktop front-end. All I/O happens on the worker thread; this module
//! only renders state and sends commands.

use eframe::egui::{self, Color32, RichText};
use egui_plot::{Legend, Line, Plot, PlotPoints};
use h7_ui::codec::*;
use h7_ui::display;
use h7_ui::image::{FirmwareSource, UpdateKind};
use h7_ui::ota::{DEFAULT_CHUNK, MAX_CHUNK, OtaConfig};
use h7_ui::schema::{self, H7Types};
use h7_ui::serial::{self, PortInfo};
use h7_ui::session::{BoardPacket, LinkConfig};
use h7_ui::worker::{self, Command, Event, LinkStats, OtaUiEvent, WorkerHandle};
use sedsnet::config::DataType;
use std::collections::VecDeque;
use std::path::PathBuf;
use std::time::{Duration, Instant};

const CH_COLORS: [Color32; 4] = [
    Color32::from_rgb(0x1f, 0x77, 0xb4),
    Color32::from_rgb(0xff, 0x7f, 0x0e),
    Color32::from_rgb(0x2c, 0xa0, 0x2c),
    Color32::from_rgb(0xd6, 0x27, 0x28),
];
const MAX_POINTS: usize = 400_000;
const MAX_CONSOLE: usize = 4000;

#[derive(Clone, Copy, PartialEq, Eq)]
enum Tab {
    Live,
    Leds,
    Dac,
    Capture,
    Config,
    System,
    Ota,
}

#[derive(Clone, Copy, PartialEq, Eq)]
enum LineKind {
    Board,
    Info,
    Error,
}

#[derive(Clone)]
struct SeqStep {
    leds: [bool; LED_COUNT],
    duration_ms: u16,
}

impl SeqStep {
    fn bits(&self) -> u16 {
        self.leds.iter().enumerate().filter(|(_, on)| **on).map(|(i, _)| 1u16 << i).sum()
    }
    fn from_bits(bits: u16, duration_ms: u16) -> Self {
        let mut leds = [false; LED_COUNT];
        for (i, l) in leds.iter_mut().enumerate() {
            *l = bits & (1 << i) != 0;
        }
        Self { leds, duration_ms }
    }
}

#[derive(serde::Serialize, serde::Deserialize)]
struct SequenceFile {
    #[serde(default)]
    repeat: u8,
    steps: Vec<LedStep>,
}

struct OtaUi {
    path: String,
    source: Option<FirmwareSource>,
    load_msg: Result<String, String>,
    kind: UpdateKind,
    chunk: usize,
    retries: u32,
    running: bool,
    acked: usize,
    total: usize,
    retries_seen: u32,
    rate: f64,
    state: String,
    result: Option<Result<String, String>>,
    log: Vec<String>,
}

struct Series {
    pts: [VecDeque<[f64; 2]>; 4],
}

impl Series {
    fn new() -> Self {
        Self { pts: Default::default() }
    }
    fn clear(&mut self) {
        for p in &mut self.pts {
            p.clear();
        }
    }
    fn push(&mut self, ch: usize, t: f64, v: f64) {
        let q = &mut self.pts[ch];
        q.push_back([t, v]);
        if q.len() > MAX_POINTS {
            q.pop_front();
        }
    }
    fn trim(&mut self, window: f64) {
        let latest = self.pts.iter().filter_map(|q| q.back().map(|p| p[0])).fold(f64::MIN, f64::max);
        if latest == f64::MIN {
            return;
        }
        for q in &mut self.pts {
            while q.front().is_some_and(|p| p[0] < latest - window) {
                q.pop_front();
            }
        }
    }
    fn plot(&self, ui: &mut egui::Ui, id: &str, enabled: &[bool; 4], y_label: &str) {
        Plot::new(id).legend(Legend::default()).y_axis_label(y_label).x_axis_label("s").show(ui, |p| {
            for ch in 0..4 {
                if !enabled[ch] || self.pts[ch].is_empty() {
                    continue;
                }
                let q = &self.pts[ch];
                let stride = (q.len() / 6000).max(1);
                let v: Vec<[f64; 2]> = q.iter().step_by(stride).copied().collect();
                p.line(Line::new(format!("BUFFER{}", ch + 1), PlotPoints::from(v)).color(CH_COLORS[ch]));
            }
        });
    }
}

pub struct App {
    worker: WorkerHandle,
    types: Option<H7Types>,
    tab: Tab,
    // connection
    ports: Vec<PortInfo>,
    port: String,
    encrypt: bool,
    key_path: String,
    auto_reconnect: bool,
    connected: bool,
    conn_text: String,
    stats: LinkStats,
    board_seen: bool,
    // console
    console: VecDeque<(LineKind, String)>,
    console_board: bool,
    console_info: bool,
    // status
    status: Option<(H7Status, Instant)>,
    // live
    t0: Instant,
    live: Series,
    live_enabled: [bool; 4],
    live_last: Option<[f32; 4]>,
    live_window: f64,
    live_paused: bool,
    // leds
    led_state: Option<LedState>,
    led_toggles: [bool; LED_COUNT],
    pattern_id: u8,
    pattern_period: u16,
    pattern_repeat: u8,
    seq: Vec<SeqStep>,
    seq_repeat: u8,
    // dac
    dac: [DacCommand; 2],
    dac_status: Option<DacStatus>,
    // capture
    cap_mask: [bool; 4],
    cap_rate: u32,
    cap_duration: u32,
    cap_decimation: u32,
    cap_to_sd: bool,
    cap_stream: bool,
    cap_use_defaults: bool,
    cap_label: String,
    cap_status: Option<CaptureStatus>,
    cap_series: Series,
    cap_window: f64,
    cap_enabled: [bool; 4],
    rec_csv: String,
    rec_bin: String,
    // config
    board_config: Option<H7Config>,
    config_edit: H7Config,
    // ota
    ota: OtaUi,
    // system
    armed: Option<(SystemOp, Instant)>,
}

impl App {
    pub fn new(cc: &eframe::CreationContext<'_>, port: Option<String>, encrypt: bool, key_file: Option<PathBuf>) -> Self {
        let ctx = cc.egui_ctx.clone();
        let worker = worker::spawn(worker::serial_opener(), Box::new(move || ctx.request_repaint()));
        let ports = serial::list_ports();
        let autoconnect = port.is_some();
        let port = port.or_else(|| ports.iter().find(|p| p.is_h7).map(|p| p.name.clone())).unwrap_or_default();
        let types = schema::types().ok();
        let mut app = Self {
            worker,
            types,
            tab: Tab::Live,
            ports,
            port,
            encrypt,
            key_path: key_file.unwrap_or_else(schema::default_key_path).display().to_string(),
            auto_reconnect: true,
            connected: false,
            conn_text: "disconnected".into(),
            stats: LinkStats::default(),
            board_seen: false,
            console: VecDeque::new(),
            console_board: true,
            console_info: true,
            status: None,
            t0: Instant::now(),
            live: Series::new(),
            live_enabled: [true; 4],
            live_last: None,
            live_window: 10.0,
            live_paused: false,
            led_state: None,
            led_toggles: [false; LED_COUNT],
            pattern_id: 0,
            pattern_period: 200,
            pattern_repeat: 0,
            seq: vec![SeqStep::from_bits(0b001_001_001, 300), SeqStep::from_bits(0b010_010_010, 300), SeqStep::from_bits(0b100_100_100, 300)],
            seq_repeat: 0,
            dac: [DacCommand { channel: 1, ..Default::default() }, DacCommand { channel: 2, ..Default::default() }],
            dac_status: None,
            cap_mask: [true; 4],
            cap_rate: 10_000,
            cap_duration: 0,
            cap_decimation: 1,
            cap_to_sd: false,
            cap_stream: true,
            cap_use_defaults: false,
            cap_label: String::new(),
            cap_status: None,
            cap_series: Series::new(),
            cap_window: 5.0,
            cap_enabled: [true; 4],
            rec_csv: String::new(),
            rec_bin: String::new(),
            board_config: None,
            config_edit: H7Config::default(),
            ota: OtaUi {
                path: String::new(),
                source: None,
                load_msg: Ok(String::new()),
                kind: UpdateKind::Application,
                chunk: DEFAULT_CHUNK,
                retries: 5,
                running: false,
                acked: 0,
                total: 0,
                retries_seen: 0,
                rate: 0.0,
                state: "idle".into(),
                result: None,
                log: Vec::new(),
            },
            armed: None,
        };
        if app.types.is_none() {
            app.log(LineKind::Error, "SEDSnet schema registration failed; packets cannot be decoded".into());
        }
        if autoconnect {
            app.connect();
        }
        app
    }

    fn log(&mut self, kind: LineKind, s: String) {
        let ts = self.t0.elapsed().as_secs_f64();
        for line in s.lines() {
            self.console.push_back((kind, format!("[{ts:9.3}] {line}")));
        }
        while self.console.len() > MAX_CONSOLE {
            self.console.pop_front();
        }
    }

    fn connect(&mut self) {
        let link = if self.encrypt {
            match schema::load_key_file(std::path::Path::new(&self.key_path)) {
                Ok(k) => LinkConfig::encrypted(k),
                Err(e) => {
                    self.log(LineKind::Error, format!("{e:#}"));
                    return;
                }
            }
        } else {
            LinkConfig::plain()
        };
        self.board_seen = false;
        self.worker.send(Command::Connect { port: self.port.clone(), link, auto_reconnect: self.auto_reconnect });
    }

    fn send(&mut self, ty: impl Fn(&H7Types) -> DataType, payload: Vec<u8>, what: &str) {
        let Some(t) = self.types else { return };
        if !self.connected {
            self.log(LineKind::Error, format!("{what}: not connected"));
            return;
        }
        self.worker.send(Command::Send { ty: ty(&t), payload, what: what.to_string() });
    }

    fn system(&mut self, op: SystemOp, what: &str) {
        self.send(|t| t.system_command, encode_system_command(op), what);
    }

    fn handle_events(&mut self) {
        while let Ok(ev) = self.worker.rx.try_recv() {
            match ev {
                Event::Connecting(p) => self.conn_text = format!("connecting to {p}..."),
                Event::Connected(p) => {
                    self.connected = true;
                    self.conn_text = format!("connected: {p}");
                    self.log(LineKind::Info, format!("connected to {p}"));
                }
                Event::Disconnected(r) => {
                    self.connected = false;
                    self.board_seen = false;
                    self.conn_text = format!("disconnected ({r})");
                    self.log(LineKind::Info, format!("disconnected: {r}"));
                }
                Event::BoardDiscovered => {
                    self.board_seen = true;
                    self.log(LineKind::Info, "board \"H7\" discovered".into());
                }
                Event::BoardLog(l) => self.log(LineKind::Board, l.trim_end().to_string()),
                Event::Info(s) => self.log(LineKind::Info, s),
                Event::Error(s) => self.log(LineKind::Error, s),
                Event::Stats(s) => self.stats = s,
                Event::Packet(p) => self.on_packet(p.packet),
                Event::Ota(o) => self.on_ota(o),
            }
        }
    }

    fn on_packet(&mut self, p: BoardPacket) {
        match p {
            BoardPacket::Status(s) => self.status = Some((s, Instant::now())),
            BoardPacket::AdcSamples(v) => {
                self.live_last = Some(v);
                if !self.live_paused {
                    let t = self.t0.elapsed().as_secs_f64();
                    for (ch, x) in v.iter().enumerate() {
                        self.live.push(ch, t, *x as f64);
                    }
                    self.live.trim(self.live_window);
                }
            }
            BoardPacket::AdcBlock(b) => {
                if self.cap_series.pts.iter().any(|q| q.back().is_some_and(|l| l[0] > b.first_frame_index as f64 / b.sample_rate_hz.max(1) as f64)) {
                    self.cap_series.clear(); // new capture restarted the timeline
                }
                let cfg = self.board_config.unwrap_or_default();
                let rate = b.sample_rate_hz.max(1) as f64;
                let chans = b.channel_list();
                for f in 0..b.frame_count as usize {
                    let t = (b.first_frame_index as f64 + f as f64) / rate;
                    for (k, &ch) in chans.iter().enumerate() {
                        let v = code_to_volts(b.code(f, k), cfg.gain[ch], cfg.offset_v[ch]);
                        self.cap_series.push(ch, t, v as f64);
                    }
                }
                self.cap_series.trim(self.cap_window);
            }
            BoardPacket::CaptureStatus(c) => self.cap_status = Some(c),
            BoardPacket::LedState(l) => self.led_state = Some(l),
            BoardPacket::DacStatus(d) => self.dac_status = Some(d),
            BoardPacket::Config(c) => {
                let first = self.board_config.is_none();
                self.board_config = Some(c);
                if first {
                    self.config_edit = c;
                }
                self.log(LineKind::Info, "received H7_CONFIG".into());
            }
            BoardPacket::Other { .. } => {}
            BoardPacket::DecodeError { type_name, error } => {
                self.log(LineKind::Error, format!("{type_name}: {error}"));
            }
        }
    }

    fn on_ota(&mut self, o: OtaUiEvent) {
        match o {
            OtaUiEvent::Started(d) => {
                self.ota.running = true;
                self.ota.state = "transferring".into();
                self.ota.log.push(format!("started: {d}"));
            }
            OtaUiEvent::Log(l) => self.ota.log.push(l),
            OtaUiEvent::Progress { acked, total, retries, bytes_per_sec } => {
                self.ota.acked = acked;
                self.ota.total = total;
                self.ota.retries_seen = retries;
                self.ota.rate = bytes_per_sec;
            }
            OtaUiEvent::Transferred(out) => {
                self.ota.running = false;
                self.ota.state = format!(
                    "transferred {} bytes ({} retries); waiting for the board to reboot and report...",
                    out.bytes_sent, out.retries
                );
                self.ota.log.push(self.ota.state.clone());
            }
            OtaUiEvent::Verified(r) => {
                self.ota.state = match &r {
                    Ok(m) => m.clone(),
                    Err(e) => format!("verification failed: {e}"),
                };
                self.ota.log.push(self.ota.state.clone());
                let kind = if r.is_ok() { LineKind::Info } else { LineKind::Error };
                self.log(kind, format!("OTA: {}", self.ota.state));
                self.ota.result = Some(r);
            }
            OtaUiEvent::Failed(e) => {
                self.ota.running = false;
                self.ota.state = format!("failed: {e}");
                self.ota.log.push(self.ota.state.clone());
                self.log(LineKind::Error, format!("OTA failed: {e}"));
                self.ota.result = Some(Err(e));
            }
        }
        if self.ota.log.len() > 500 {
            self.ota.log.drain(..100);
        }
    }

    // ---------------------------------------------------------------- panels

    fn top_bar(&mut self, ui: &mut egui::Ui) {
        ui.horizontal_wrapped(|ui| {
            ui.label("Port");
            let sel = self
                .ports
                .iter()
                .find(|p| p.name == self.port)
                .map(|p| if p.is_h7 { format!("{} (H7 Prototype)", p.name) } else { p.name.clone() })
                .unwrap_or_else(|| if self.port.is_empty() { "<select>".into() } else { self.port.clone() });
            egui::ComboBox::from_id_salt("port").selected_text(sel).width(260.0).show_ui(ui, |ui| {
                for p in &self.ports {
                    let text = if p.is_h7 {
                        RichText::new(format!("{}  -  {}", p.name, p.description)).strong().color(Color32::from_rgb(0x2c, 0xa0, 0x2c))
                    } else {
                        RichText::new(format!("{}  {}", p.name, p.description))
                    };
                    ui.selectable_value(&mut self.port, p.name.clone(), text);
                }
            });
            if ui.button("Refresh").clicked() {
                self.ports = serial::list_ports();
            }
            if self.connected || self.conn_text.starts_with("connecting") {
                if ui.button("Disconnect").clicked() {
                    self.worker.send(Command::Disconnect);
                    self.connected = false;
                    self.conn_text = "disconnected".into();
                }
            } else if ui.add_enabled(!self.port.is_empty(), egui::Button::new("Connect")).clicked() {
                self.connect();
            }
            if ui.checkbox(&mut self.auto_reconnect, "Auto-reconnect").changed() {
                self.worker.send(Command::SetAutoReconnect(self.auto_reconnect));
            }
            ui.separator();
            ui.checkbox(&mut self.encrypt, "Encryption").on_hover_text(
                "SEDSnet E2E encryption: mode FORCE_ALL, key id 0x48370001, key = 64 hex chars. Must match the firmware build. Applied on (re)connect.",
            );
            ui.add_enabled(self.encrypt, egui::TextEdit::singleline(&mut self.key_path).desired_width(220.0).hint_text("key file"));
            if ui.add_enabled(self.encrypt, egui::Button::new("Key...")).clicked()
                && let Some(p) = rfd::FileDialog::new().add_filter("key", &["key", "txt", "hex"]).pick_file()
            {
                self.key_path = p.display().to_string();
            }
        });
        ui.horizontal_wrapped(|ui| {
            let (color, txt) = if self.connected && self.board_seen {
                (Color32::from_rgb(0x2c, 0xa0, 0x2c), "board online")
            } else if self.connected {
                (Color32::from_rgb(0xe0, 0xa0, 0x00), "port open, waiting for board")
            } else {
                (Color32::GRAY, "offline")
            };
            dot(ui, color, 6.0);
            ui.label(txt);
            ui.label(RichText::new(&self.conn_text).weak());
            ui.separator();
            let s = &self.stats;
            ui.label(format!(
                "rx {} frames ({:.1} KB/s)  tx {} frames ({:.1} KB/s)  CRC errors {}  bad headers {}  discarded {} B  logs {}",
                s.frames_rx,
                s.rx_bps / 1000.0,
                s.frames_tx,
                s.tx_bps / 1000.0,
                s.crc_errors,
                s.bad_headers,
                s.discarded_bytes,
                s.logs
            ));
            if s.router_errors > 0 {
                ui.label(RichText::new(format!("router errors {}", s.router_errors)).color(Color32::LIGHT_RED))
                    .on_hover_text(s.last_router_error.clone().unwrap_or_default());
            }
        });
    }

    fn status_panel(&mut self, ui: &mut egui::Ui) {
        ui.heading("Status");
        match &self.status {
            None => {
                ui.label("no H7_STATUS yet");
            }
            Some((s, at)) => {
                let age = at.elapsed().as_secs_f32();
                if age > 3.0 {
                    ui.colored_label(Color32::from_rgb(0xe0, 0xa0, 0x00), format!("stale ({age:.0} s old)"));
                }
                egui::Grid::new("status").num_columns(2).striped(true).show(ui, |ui| {
                    for (k, v) in display::status_lines(s) {
                        ui.label(k);
                        ui.label(RichText::new(v).monospace());
                        ui.end_row();
                    }
                });
                ui.add_space(4.0);
                ui.horizontal_wrapped(|ui| {
                    for (bit, name) in status_flags::NAMES {
                        let on = s.flag(bit);
                        let c = if on { Color32::from_rgb(0x2c, 0xa0, 0x2c) } else { Color32::DARK_GRAY };
                        ui.label(RichText::new(name).small().color(c));
                    }
                });
            }
        }
        ui.add_space(6.0);
        if ui.button("Request status").clicked() {
            self.system(SystemOp::SendStatus, "request status");
        }
    }

    fn console_panel(&mut self, ui: &mut egui::Ui) {
        ui.horizontal(|ui| {
            ui.strong("Console");
            ui.checkbox(&mut self.console_board, "board logs");
            ui.checkbox(&mut self.console_info, "host messages");
            if ui.button("Clear").clicked() {
                self.console.clear();
            }
        });
        egui::ScrollArea::vertical().stick_to_bottom(true).auto_shrink([false, false]).show(ui, |ui| {
            for (k, l) in &self.console {
                let show = match k {
                    LineKind::Board => self.console_board,
                    LineKind::Info => self.console_info,
                    LineKind::Error => true,
                };
                if !show {
                    continue;
                }
                let t = RichText::new(l).monospace();
                let t = match k {
                    LineKind::Board => t,
                    LineKind::Info => t.color(Color32::from_rgb(0x60, 0x90, 0xd0)),
                    LineKind::Error => t.color(Color32::from_rgb(0xe0, 0x50, 0x50)),
                };
                ui.label(t);
            }
        });
    }

    fn live_tab(&mut self, ui: &mut egui::Ui) {
        ui.horizontal_wrapped(|ui| {
            for ch in 0..4 {
                ui.checkbox(&mut self.live_enabled[ch], RichText::new(format!("BUFFER{}", ch + 1)).color(CH_COLORS[ch]));
                let v = self.live_last.map(|v| format!("{:+.4} V", v[ch])).unwrap_or_else(|| "—".into());
                ui.label(RichText::new(v).monospace().size(16.0));
                ui.separator();
            }
        });
        ui.horizontal(|ui| {
            ui.label("Window");
            ui.add(egui::Slider::new(&mut self.live_window, 1.0..=120.0).suffix(" s"));
            ui.checkbox(&mut self.live_paused, "Pause");
            if ui.button("Clear").clicked() {
                self.live.clear();
            }
            if let Some(c) = &self.board_config {
                ui.label(format!(
                    "live stream {} at {} Hz (Config tab)",
                    if c.flags & config_flags::LIVE_STREAM != 0 { "on" } else { "OFF" },
                    c.live_rate_hz
                ));
            }
        });
        self.live.plot(ui, "live_plot", &self.live_enabled, "V");
    }

    fn led_tab(&mut self, ui: &mut egui::Ui) {
        ui.heading("LEDs");
        if let Some(l) = &self.led_state {
            ui.label(format!(
                "Board: mode {}, pattern {}, step {}, loops {}",
                led_mode_name(l.mode),
                l.pattern_id,
                l.step_index,
                l.loops_done
            ));
            ui.horizontal(|ui| {
                for i in 0..LED_COUNT {
                    let on = l.led_bits & (1 << i) != 0;
                    let c = if on { led_color(i) } else { Color32::from_gray(50) };
                    dot(ui, c, 9.0).on_hover_text(format!("LED{}", i + 1));
                }
            });
        } else {
            ui.label("no H7_LED_STATE yet");
        }
        ui.separator();
        ui.strong("Static (SET)");
        ui.horizontal(|ui| {
            for (g, name) in ["D2", "D11", "D12"].iter().enumerate() {
                ui.group(|ui| {
                    ui.vertical(|ui| {
                        ui.label(*name);
                        ui.horizontal(|ui| {
                            for k in 0..3 {
                                let i = g * 3 + k;
                                ui.checkbox(&mut self.led_toggles[i], format!("LED{}", i + 1));
                            }
                        });
                    });
                });
            }
        });
        ui.horizontal(|ui| {
            if ui.button("SET").clicked() {
                let values = SeqStep { leds: self.led_toggles, duration_ms: 0 }.bits();
                if let Ok(b) = LedCommand::set(LED_ALL_MASK, values).encode() {
                    self.send(|t| t.led_command, b, "LED SET");
                }
            }
            if ui.button("All on").clicked() {
                self.led_toggles = [true; LED_COUNT];
            }
            if ui.button("All off").clicked() {
                self.led_toggles = [false; LED_COUNT];
            }
            if ui.button("STOP").clicked()
                && let Ok(b) = LedCommand::stop().encode()
            {
                self.send(|t| t.led_command, b, "LED STOP");
            }
        });
        ui.separator();
        ui.strong("Built-in pattern");
        ui.horizontal(|ui| {
            egui::ComboBox::from_id_salt("pattern")
                .selected_text(LED_PATTERNS[self.pattern_id as usize].1)
                .show_ui(ui, |ui| {
                    for (id, n) in LED_PATTERNS {
                        ui.selectable_value(&mut self.pattern_id, id, format!("{id}: {n}"));
                    }
                });
            ui.label("period");
            ui.add(egui::DragValue::new(&mut self.pattern_period).range(0..=10_000).suffix(" ms"))
                .on_hover_text("0 = firmware default (200 ms)");
            ui.label("repeat");
            ui.add(egui::DragValue::new(&mut self.pattern_repeat).range(0..=255)).on_hover_text("0 = forever");
            if ui.button("PLAY_PATTERN").clicked()
                && let Ok(b) = LedCommand::pattern(self.pattern_id, self.pattern_period, self.pattern_repeat).encode()
            {
                self.send(|t| t.led_command, b, "LED PLAY_PATTERN");
            }
        });
        ui.separator();
        ui.horizontal(|ui| {
            ui.strong(format!("Sequence ({} / {LED_MAX_STEPS} steps)", self.seq.len()));
            ui.label("repeat");
            ui.add(egui::DragValue::new(&mut self.seq_repeat).range(0..=255)).on_hover_text("0 = forever");
            if ui.button("PLAY_SEQUENCE").clicked() {
                let steps = self.seq.iter().map(|s| LedStep { led_bits: s.bits(), duration_ms: s.duration_ms }).collect();
                match LedCommand::sequence(steps, self.seq_repeat).encode() {
                    Ok(b) => self.send(|t| t.led_command, b, "LED PLAY_SEQUENCE"),
                    Err(e) => self.log(LineKind::Error, e),
                }
            }
            if ui.add_enabled(self.seq.len() < LED_MAX_STEPS, egui::Button::new("Add step")).clicked() {
                let last = self.seq.last().cloned().unwrap_or(SeqStep { leds: [false; LED_COUNT], duration_ms: 250 });
                self.seq.push(last);
            }
            if ui.button("Save JSON...").clicked()
                && let Some(p) = rfd::FileDialog::new().add_filter("json", &["json"]).set_file_name("led_sequence.json").save_file()
            {
                let f = SequenceFile {
                    repeat: self.seq_repeat,
                    steps: self.seq.iter().map(|s| LedStep { led_bits: s.bits(), duration_ms: s.duration_ms }).collect(),
                };
                match std::fs::write(&p, serde_json::to_string_pretty(&f).unwrap()) {
                    Ok(()) => self.log(LineKind::Info, format!("saved {}", p.display())),
                    Err(e) => self.log(LineKind::Error, format!("save {}: {e}", p.display())),
                }
            }
            if ui.button("Load JSON...").clicked()
                && let Some(p) = rfd::FileDialog::new().add_filter("json", &["json"]).pick_file()
            {
                match std::fs::read_to_string(&p).map_err(|e| e.to_string()).and_then(|t| {
                    serde_json::from_str::<SequenceFile>(&t).map_err(|e| e.to_string())
                }) {
                    Ok(f) if f.steps.len() <= LED_MAX_STEPS => {
                        self.seq_repeat = f.repeat;
                        self.seq = f.steps.iter().map(|s| SeqStep::from_bits(s.led_bits, s.duration_ms)).collect();
                        self.log(LineKind::Info, format!("loaded {} steps from {}", self.seq.len(), p.display()));
                    }
                    Ok(f) => self.log(LineKind::Error, format!("{} has {} steps (max {LED_MAX_STEPS})", p.display(), f.steps.len())),
                    Err(e) => self.log(LineKind::Error, format!("load {}: {e}", p.display())),
                }
            }
        });
        let mut action: Option<(usize, i32)> = None; // (index, -1 up / +1 down / 0 delete)
        egui::ScrollArea::vertical().max_height(320.0).show(ui, |ui| {
            egui::Grid::new("seq").striped(true).show(ui, |ui| {
                ui.label("#");
                for g in ["D2", "", "", "D11", "", "", "D12", "", ""] {
                    ui.label(g);
                }
                ui.label("duration");
                ui.label("");
                ui.end_row();
                for (i, s) in self.seq.iter_mut().enumerate() {
                    ui.label(format!("{}", i + 1));
                    for (k, on) in s.leds.iter_mut().enumerate() {
                        ui.checkbox(on, "").on_hover_text(format!("LED{}", k + 1));
                    }
                    ui.add(egui::DragValue::new(&mut s.duration_ms).range(1..=65_535).suffix(" ms"));
                    ui.horizontal(|ui| {
                        if ui.small_button("⏶").clicked() {
                            action = Some((i, -1));
                        }
                        if ui.small_button("⏷").clicked() {
                            action = Some((i, 1));
                        }
                        if ui.small_button("🗙").clicked() {
                            action = Some((i, 0));
                        }
                    });
                    ui.end_row();
                }
            });
        });
        if let Some((i, d)) = action {
            match d {
                0 => {
                    self.seq.remove(i);
                }
                -1 if i > 0 => self.seq.swap(i, i - 1),
                1 if i + 1 < self.seq.len() => self.seq.swap(i, i + 1),
                _ => {}
            }
        }
    }

    fn dac_tab(&mut self, ui: &mut egui::Ui) {
        ui.heading("DAC");
        ui.label("Output is clamped to 0..3.0 V at the pin. Amplitude is peak.");
        let mut to_send = None;
        ui.horizontal(|ui| {
            for c in 0..2 {
                ui.group(|ui| {
                    ui.vertical(|ui| {
                        let d = &mut self.dac[c];
                        ui.strong(format!("Channel {}", c + 1));
                        egui::ComboBox::from_id_salt(("wf", c)).selected_text(d.waveform.name()).show_ui(ui, |ui| {
                            for w in Waveform::ALL {
                                ui.selectable_value(&mut d.waveform, w, w.name());
                            }
                        });
                        egui::Grid::new(("dacg", c)).num_columns(2).show(ui, |ui| {
                            ui.label("amplitude");
                            ui.add(egui::DragValue::new(&mut d.amplitude_v).range(0.0..=3.0).speed(0.01).suffix(" V"));
                            ui.end_row();
                            ui.label("offset");
                            ui.add(egui::DragValue::new(&mut d.offset_v).range(0.0..=3.0).speed(0.01).suffix(" V"));
                            ui.end_row();
                            ui.label("frequency");
                            ui.add(egui::DragValue::new(&mut d.frequency_hz).range(0.0..=1_000_000.0).speed(1.0).suffix(" Hz"));
                            ui.end_row();
                            ui.label("duty");
                            ui.add_enabled(
                                d.waveform == Waveform::Square,
                                egui::DragValue::new(&mut d.duty).range(0.0..=1.0).speed(0.01),
                            );
                            ui.end_row();
                        });
                        if ui.button("Apply").clicked() {
                            to_send = Some(c);
                        }
                        if let Some(s) = &self.dac_status {
                            let st = &s.channels[c];
                            ui.separator();
                            ui.label(format!(
                                "board: {} {} amp {:.3} V off {:.3} V\nactual {:.3} Hz duty {:.2} table {}",
                                waveform_name(st.waveform),
                                if st.running != 0 { "running" } else { "stopped" },
                                st.amplitude_v,
                                st.offset_v,
                                st.actual_frequency_hz,
                                st.duty,
                                st.table_len
                            ));
                        }
                    });
                });
            }
        });
        if let Some(c) = to_send {
            let cmd = self.dac[c];
            match cmd.validate() {
                Ok(()) => self.send(|t| t.dac_command, cmd.encode(), &format!("DAC ch{}", c + 1)),
                Err(e) => self.log(LineKind::Error, e),
            }
        }
        if self.dac_status.is_none() {
            ui.label("no H7_DAC_STATUS yet");
        }
    }

    fn capture_tab(&mut self, ui: &mut egui::Ui) {
        ui.heading("Data capture");
        ui.horizontal_wrapped(|ui| {
            ui.label("channels");
            for ch in 0..4 {
                ui.checkbox(&mut self.cap_mask[ch], format!("{}", ch + 1));
            }
            ui.separator();
            ui.label("rate");
            ui.add(egui::DragValue::new(&mut self.cap_rate).range(0..=200_000).suffix(" Hz")).on_hover_text("aggregate frames/s; 0 = config default");
            ui.label("duration");
            ui.add(egui::DragValue::new(&mut self.cap_duration).range(0..=u32::MAX).suffix(" ms")).on_hover_text("0 = until stop");
            ui.label("decimation");
            ui.add(egui::DragValue::new(&mut self.cap_decimation).range(1..=100_000)).on_hover_text("stream every Nth frame to the host");
        });
        ui.horizontal_wrapped(|ui| {
            ui.checkbox(&mut self.cap_use_defaults, "use config default flags");
            ui.add_enabled(!self.cap_use_defaults, egui::Checkbox::new(&mut self.cap_to_sd, "to SD"));
            ui.add_enabled(!self.cap_use_defaults, egui::Checkbox::new(&mut self.cap_stream, "stream to host"));
            ui.label("label");
            ui.add(egui::TextEdit::singleline(&mut self.cap_label).char_limit(16).desired_width(140.0));
            if ui.button("Start").clicked() {
                let mut flags = 0;
                if self.cap_to_sd {
                    flags |= capture_flags::TO_SD;
                }
                if self.cap_stream {
                    flags |= capture_flags::STREAM_TO_HOST;
                }
                if self.cap_use_defaults {
                    flags = capture_flags::USE_CONFIG_DEFAULTS;
                }
                let mask = (0..4).filter(|c| self.cap_mask[*c]).map(|c| 1u8 << c).sum();
                let cmd = CaptureCommand {
                    op: CaptureOp::Start,
                    channel_mask: mask,
                    flags,
                    sample_rate_hz: self.cap_rate,
                    duration_ms: self.cap_duration,
                    stream_decimation: self.cap_decimation,
                    label: self.cap_label.clone(),
                };
                match cmd.validate() {
                    Ok(()) => {
                        self.cap_series.clear();
                        self.worker.send(Command::ResetCaptureStats);
                        self.send(|t| t.capture_command, cmd.encode(), "capture start");
                    }
                    Err(e) => self.log(LineKind::Error, e),
                }
            }
            if ui.button("Stop").clicked() {
                self.send(|t| t.capture_command, CaptureCommand::simple(CaptureOp::Stop).encode(), "capture stop");
            }
            if ui.button("Report status").clicked() {
                self.send(|t| t.capture_command, CaptureCommand::simple(CaptureOp::ReportStatus).encode(), "capture status");
            }
        });
        if let Some(c) = &self.cap_status {
            let fill = if c.ring_size_kib > 0 { c.ring_used_kib as f32 / c.ring_size_kib as f32 } else { 0.0 };
            ui.horizontal_wrapped(|ui| {
                ui.label(format!(
                    "board: {} | capture {} | mask 0x{:x} | flags 0x{:x} | {} Hz | captured {} | dropped {} | streamed {} | SD {} KiB written, {} errors, file {} | {:.1} s",
                    capture_state_name(c.state),
                    c.capture_id,
                    c.channel_mask,
                    c.flags,
                    c.sample_rate_hz,
                    c.frames_captured,
                    c.frames_dropped,
                    c.frames_streamed,
                    c.sd_written_kib,
                    c.sd_errors,
                    c.file_name(),
                    c.elapsed_ms as f32 / 1000.0
                ));
            });
            ui.add(egui::ProgressBar::new(fill).text(format!("ring {} / {} KiB", c.ring_used_kib, c.ring_size_kib)));
        } else {
            ui.label("no H7_CAPTURE_STATUS yet");
        }
        let s = &self.stats;
        ui.label(format!(
            "host: capture {} | blocks {} | frames {} | gaps {} ({} frames missing)",
            s.capture_id.map(|i| i.to_string()).unwrap_or_else(|| "-".into()),
            s.blocks,
            s.block_frames,
            s.block_gaps,
            s.block_missing_frames
        ));
        ui.separator();
        ui.horizontal_wrapped(|ui| {
            ui.strong("Record");
            ui.label("CSV");
            ui.add(egui::TextEdit::singleline(&mut self.rec_csv).desired_width(200.0).hint_text("optional"));
            if ui.button("...").clicked()
                && let Some(p) = rfd::FileDialog::new().add_filter("csv", &["csv"]).set_file_name("capture.csv").save_file()
            {
                self.rec_csv = p.display().to_string();
            }
            ui.label("raw .bin");
            ui.add(egui::TextEdit::singleline(&mut self.rec_bin).desired_width(200.0).hint_text("optional"));
            if ui.button("....").clicked()
                && let Some(p) = rfd::FileDialog::new().add_filter("bin", &["bin"]).set_file_name("capture.bin").save_file()
            {
                self.rec_bin = p.display().to_string();
            }
            if self.stats.recording {
                if ui.button("Stop recording").clicked() {
                    self.worker.send(Command::StopRecording);
                }
                ui.label(format!("{} blocks / {} frames", self.stats.recorded_blocks, self.stats.recorded_frames));
            } else if ui.button("Start recording").clicked() {
                let csv = (!self.rec_csv.trim().is_empty()).then(|| PathBuf::from(self.rec_csv.trim()));
                let bin = (!self.rec_bin.trim().is_empty()).then(|| PathBuf::from(self.rec_bin.trim()));
                if csv.is_none() && bin.is_none() {
                    self.log(LineKind::Error, "choose a CSV and/or .bin file first".into());
                } else {
                    self.worker.send(Command::StartRecording { csv, bin });
                }
            }
        });
        ui.horizontal(|ui| {
            for (ch, (en, color)) in self.cap_enabled.iter_mut().zip(CH_COLORS).enumerate() {
                ui.checkbox(en, RichText::new(format!("BUFFER{}", ch + 1)).color(color));
            }
            ui.label("show last");
            if ui.add(egui::Slider::new(&mut self.cap_window, 0.01..=60.0).logarithmic(true).suffix(" s")).changed() {
                self.cap_series.trim(self.cap_window);
            }
        });
        self.cap_series.plot(ui, "cap_plot", &self.cap_enabled, "V");
    }

    fn config_tab(&mut self, ui: &mut egui::Ui) {
        ui.heading("DAQ configuration");
        ui.horizontal(|ui| {
            if ui.button("Fetch from board").clicked() {
                self.system(SystemOp::SendConfig, "fetch config");
            }
            if ui.add_enabled(self.board_config.is_some(), egui::Button::new("Load board values into editor")).clicked() {
                self.config_edit = self.board_config.unwrap();
            }
            if ui.button("Defaults (editor)").clicked() {
                self.config_edit = H7Config::default();
            }
        });
        ui.columns(2, |cols| {
            let ui = &mut cols[0];
            ui.strong("Editor");
            let c = &mut self.config_edit;
            egui::Grid::new("cfg").num_columns(2).striped(true).show(ui, |ui| {
                ui.label("channel mask");
                ui.horizontal(|ui| {
                    for ch in 0..4 {
                        let mut on = c.channel_mask & (1 << ch) != 0;
                        if ui.checkbox(&mut on, format!("{}", ch + 1)).changed() {
                            c.channel_mask ^= 1 << ch;
                        }
                    }
                });
                ui.end_row();
                ui.label("flags");
                ui.vertical(|ui| {
                    for (bit, name) in [
                        (config_flags::LIVE_STREAM, "live stream on"),
                        (config_flags::CAPTURE_ON_BOOT, "start capture on boot"),
                        (config_flags::CAPTURE_TO_SD, "capture to SD by default"),
                        (config_flags::CAPTURE_STREAM_TO_HOST, "stream captures to host by default"),
                    ] {
                        let mut on = c.flags & bit != 0;
                        if ui.checkbox(&mut on, name).changed() {
                            c.flags ^= bit;
                        }
                    }
                });
                ui.end_row();
                ui.label("capture rate (1..200000 Hz)");
                ui.add(egui::DragValue::new(&mut c.capture_rate_hz).range(0..=300_000));
                ui.end_row();
                ui.label("live rate (0..200 Hz)");
                ui.add(egui::DragValue::new(&mut c.live_rate_hz).range(0..=1000));
                ui.end_row();
                for ch in 0..4 {
                    ui.label(format!("BUFFER{} gain / offset V", ch + 1));
                    ui.horizontal(|ui| {
                        ui.add(egui::DragValue::new(&mut c.gain[ch]).speed(0.001).max_decimals(6));
                        ui.add(egui::DragValue::new(&mut c.offset_v[ch]).speed(0.001).max_decimals(6));
                    });
                    ui.end_row();
                }
                ui.label("status period (100..10000 ms)");
                ui.add(egui::DragValue::new(&mut c.status_period_ms).range(0..=60_000));
                ui.end_row();
                ui.label("SD chunk (16..1024 KiB, 2^n)");
                ui.add(egui::DragValue::new(&mut c.sd_chunk_kib).range(0..=4096));
                ui.end_row();
                ui.label("ring (1024..49152 KiB)");
                ui.add(egui::DragValue::new(&mut c.ring_kib).range(0..=100_000));
                ui.end_row();
            });
            let valid = self.config_edit.validate();
            match &valid {
                Ok(()) => {
                    ui.colored_label(Color32::from_rgb(0x2c, 0xa0, 0x2c), "valid");
                }
                Err(errs) => {
                    for e in errs {
                        ui.colored_label(Color32::from_rgb(0xe0, 0x50, 0x50), e);
                    }
                }
            }
            if ui.add_enabled(valid.is_ok(), egui::Button::new("Send H7_CONFIG_SET")).clicked() {
                let b = self.config_edit.encode();
                self.send(|t| t.config_set, b, "config set");
            }
            let ui = &mut cols[1];
            ui.strong("Board (last H7_CONFIG)");
            match &self.board_config {
                None => {
                    ui.label("not received yet; press Fetch");
                }
                Some(b) => {
                    let e = &self.config_edit;
                    let row = |ui: &mut egui::Ui, k: &str, v: String, differs: bool| {
                        ui.label(k);
                        let t = RichText::new(v).monospace();
                        ui.label(if differs { t.color(Color32::from_rgb(0xe0, 0xa0, 0x00)) } else { t });
                        ui.end_row();
                    };
                    egui::Grid::new("cfgb").num_columns(2).striped(true).show(ui, |ui| {
                        row(ui, "channel mask", format!("0x{:x}", b.channel_mask), b.channel_mask != e.channel_mask);
                        row(ui, "flags", format!("0x{:x}", b.flags), b.flags != e.flags);
                        row(ui, "capture rate", format!("{} Hz", b.capture_rate_hz), b.capture_rate_hz != e.capture_rate_hz);
                        row(ui, "live rate", format!("{} Hz", b.live_rate_hz), b.live_rate_hz != e.live_rate_hz);
                        for ch in 0..4 {
                            row(
                                ui,
                                &format!("BUFFER{} gain/offset", ch + 1),
                                format!("{} / {} V", b.gain[ch], b.offset_v[ch]),
                                b.gain[ch] != e.gain[ch] || b.offset_v[ch] != e.offset_v[ch],
                            );
                        }
                        row(ui, "status period", format!("{} ms", b.status_period_ms), b.status_period_ms != e.status_period_ms);
                        row(ui, "SD chunk", format!("{} KiB", b.sd_chunk_kib), b.sd_chunk_kib != e.sd_chunk_kib);
                        row(ui, "ring", format!("{} KiB", b.ring_kib), b.ring_kib != e.ring_kib);
                    });
                    ui.label(RichText::new("orange = differs from the editor").weak());
                }
            }
        });
    }

    fn system_tab(&mut self, ui: &mut egui::Ui) {
        ui.heading("System");
        let ops: [(SystemOp, &str, bool); 7] = [
            (SystemOp::SendStatus, "Request status", false),
            (SystemOp::SendConfig, "Request config", false),
            (SystemOp::RemountSd, "Remount SD", false),
            (SystemOp::ConfirmImage, "Confirm running image", false),
            (SystemOp::RestoreDefaults, "Restore default config", true),
            (SystemOp::Reboot, "Reboot", true),
            (SystemOp::RebootToRecovery, "Reboot into bootloader recovery (USART2)", true),
        ];
        if self.armed.is_some_and(|(_, t)| t.elapsed() > Duration::from_secs(4)) {
            self.armed = None;
        }
        for (op, label, confirm) in ops {
            ui.horizontal(|ui| {
                let armed = self.armed.is_some_and(|(o, _)| o == op);
                let text = if armed { format!("{label} — click again to confirm") } else { label.to_string() };
                let btn = egui::Button::new(if armed { RichText::new(text).color(Color32::from_rgb(0xe0, 0x50, 0x50)) } else { RichText::new(text) });
                if ui.add(btn).clicked() {
                    if confirm && !armed {
                        self.armed = Some((op, Instant::now()));
                    } else {
                        self.armed = None;
                        self.system(op, label);
                    }
                }
            });
        }
        ui.add_space(8.0);
        ui.label(
            "Recovery mode uses the LCRP protocol on USART2 (ST-Link VCP, 115200 8N1) and always installs a slot-A image. \
             A new image confirms itself once this link is up (5 s minimum) or after 10 s of healthy running; three unconfirmed boots roll back.",
        );
    }

    fn ota_tab(&mut self, ui: &mut egui::Ui) {
        ui.heading("Firmware update (OTA over SEDSnet P2P, port 4510)");
        ui.horizontal(|ui| {
            ui.label("File");
            let r = ui.add(egui::TextEdit::singleline(&mut self.ota.path).desired_width(420.0).hint_text(".h7fw / .launchcore.img / .lcbundle"));
            let mut reload = r.lost_focus() && ui.input(|i| i.key_pressed(egui::Key::Enter));
            if ui.button("Browse...").clicked()
                && let Some(p) = rfd::FileDialog::new()
                    .add_filter("firmware", &["h7fw", "img", "lcbundle"])
                    .add_filter("all", &["*"])
                    .pick_file()
            {
                self.ota.path = p.display().to_string();
                reload = true;
            }
            if ui.button("Reload").clicked() {
                reload = true;
            }
            if reload {
                self.load_ota_file();
            }
        });
        match &self.ota.load_msg {
            Ok(m) if !m.is_empty() => {
                ui.colored_label(Color32::from_rgb(0x2c, 0xa0, 0x2c), format!("validated: {m}"));
            }
            Err(e) => {
                ui.colored_label(Color32::from_rgb(0xe0, 0x50, 0x50), e);
            }
            _ => {}
        }
        let (can_app, can_bl) = match &self.ota.source {
            Some(FirmwareSource::Package(p)) => (true, p.bundle.is_some()),
            Some(FirmwareSource::Image(_)) => (true, false),
            Some(FirmwareSource::Bundle(_)) => (false, true),
            None => (false, false),
        };
        ui.horizontal(|ui| {
            ui.add_enabled_ui(can_app, |ui| ui.radio_value(&mut self.ota.kind, UpdateKind::Application, "Application (BEGIN kind 0)"));
            ui.add_enabled_ui(can_bl, |ui| ui.radio_value(&mut self.ota.kind, UpdateKind::Bootloader, "Bootloader bundle (BEGIN kind 1)"));
            ui.separator();
            ui.label("chunk");
            ui.add(egui::DragValue::new(&mut self.ota.chunk).range(32..=MAX_CHUNK).speed(32.0).suffix(" B"));
            self.ota.chunk -= self.ota.chunk % 32;
            ui.label("retries");
            ui.add(egui::DragValue::new(&mut self.ota.retries).range(0..=50));
        });
        if self.ota.kind == UpdateKind::Bootloader {
            ui.colored_label(
                Color32::from_rgb(0xe0, 0xa0, 0x00),
                "Bootloader updates rewrite the bootloader on the next reset. A power loss during that rewrite needs an ST-Link to recover.",
            );
        }
        ui.horizontal(|ui| {
            let kind_ok = match self.ota.kind {
                UpdateKind::Application => can_app,
                UpdateKind::Bootloader => can_bl,
            };
            if ui.add_enabled(!self.ota.running && kind_ok && self.connected, egui::Button::new("Start update")).clicked()
                && let Some(src) = self.ota.source.clone()
            {
                self.ota.log.clear();
                self.ota.result = None;
                self.ota.acked = 0;
                self.ota.total = 0;
                let cfg = OtaConfig { chunk_size: self.ota.chunk, max_retries: self.ota.retries, ..OtaConfig::default() };
                self.worker.send(Command::StartOta { source: Box::new(src), kind: self.ota.kind, cfg });
            }
            if ui.add_enabled(self.ota.running, egui::Button::new("Cancel (ABORT)")).clicked() {
                self.worker.send(Command::CancelOta);
            }
            if !self.connected {
                ui.label(RichText::new("connect first").weak());
            }
        });
        let frac = if self.ota.total > 0 { self.ota.acked as f32 / self.ota.total as f32 } else { 0.0 };
        ui.add(egui::ProgressBar::new(frac).show_percentage().text(format!(
            "{} / {} bytes  {:.1} KiB/s  retries {}",
            self.ota.acked,
            self.ota.total,
            self.ota.rate / 1024.0,
            self.ota.retries_seen
        )));
        let color = match &self.ota.result {
            Some(Ok(_)) => Color32::from_rgb(0x2c, 0xa0, 0x2c),
            Some(Err(_)) => Color32::from_rgb(0xe0, 0x50, 0x50),
            None => ui.visuals().text_color(),
        };
        ui.colored_label(color, &self.ota.state);
        ui.separator();
        egui::ScrollArea::vertical().stick_to_bottom(true).auto_shrink([false, false]).show(ui, |ui| {
            for l in &self.ota.log {
                ui.label(RichText::new(l).monospace());
            }
        });
    }

    fn load_ota_file(&mut self) {
        let path = PathBuf::from(self.ota.path.trim());
        match FirmwareSource::load(&path) {
            Ok(src) => {
                self.ota.kind = src.default_kind();
                self.ota.load_msg = Ok(src.describe());
                self.ota.source = Some(src);
            }
            Err(e) => {
                self.ota.load_msg = Err(format!("{e:#}"));
                self.ota.source = None;
            }
        }
    }
}

/// A filled circle (the default egui fonts have no reliable bullet glyph).
fn dot(ui: &mut egui::Ui, color: Color32, radius: f32) -> egui::Response {
    let (rect, resp) = ui.allocate_exact_size(egui::vec2(2.0 * radius + 2.0, 2.0 * radius + 2.0), egui::Sense::hover());
    ui.painter().circle_filled(rect.center(), radius, color);
    resp
}

fn led_color(i: usize) -> Color32 {
    match i % 3 {
        0 => Color32::from_rgb(0xff, 0x40, 0x40),
        1 => Color32::from_rgb(0x40, 0xff, 0x40),
        _ => Color32::from_rgb(0x50, 0x80, 0xff),
    }
}

impl eframe::App for App {
    fn update(&mut self, ctx: &egui::Context, _frame: &mut eframe::Frame) {
        self.handle_events();
        egui::TopBottomPanel::top("top").show(ctx, |ui| self.top_bar(ui));
        egui::TopBottomPanel::bottom("console").resizable(true).default_height(170.0).show(ctx, |ui| self.console_panel(ui));
        egui::SidePanel::left("status").resizable(true).default_width(300.0).show(ctx, |ui| {
            egui::ScrollArea::vertical().show(ui, |ui| self.status_panel(ui));
        });
        egui::CentralPanel::default().show(ctx, |ui| {
            ui.horizontal(|ui| {
                for (t, n) in [
                    (Tab::Live, "Live data"),
                    (Tab::Leds, "LEDs"),
                    (Tab::Dac, "DAC"),
                    (Tab::Capture, "Capture"),
                    (Tab::Config, "Config"),
                    (Tab::System, "System"),
                    (Tab::Ota, "Firmware update"),
                ] {
                    ui.selectable_value(&mut self.tab, t, n);
                }
            });
            ui.separator();
            match self.tab {
                Tab::Live => self.live_tab(ui),
                Tab::Leds => {
                    egui::ScrollArea::vertical().show(ui, |ui| self.led_tab(ui));
                }
                Tab::Dac => self.dac_tab(ui),
                Tab::Capture => self.capture_tab(ui),
                Tab::Config => {
                    egui::ScrollArea::vertical().show(ui, |ui| self.config_tab(ui));
                }
                Tab::System => self.system_tab(ui),
                Tab::Ota => self.ota_tab(ui),
            }
        });
        ctx.request_repaint_after(Duration::from_millis(250));
    }
}

pub fn run(port: Option<String>, encrypt: bool, key_file: Option<PathBuf>) -> anyhow::Result<()> {
    let options = eframe::NativeOptions {
        viewport: egui::ViewportBuilder::default().with_inner_size([1280.0, 860.0]).with_title("H7 Prototype"),
        ..Default::default()
    };
    eframe::run_native(
        "H7 Prototype",
        options,
        Box::new(move |cc| Ok(Box::new(App::new(cc, port, encrypt, key_file)))),
    )
    .map_err(|e| anyhow::anyhow!("GUI error: {e}"))
}
