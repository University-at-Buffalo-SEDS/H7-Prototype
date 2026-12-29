//! egui desktop front-end. All I/O happens on the worker thread; this module
//! only renders state and sends commands.

use crate::colour_wheel::{colour_wheel, wheel_colour};
use crate::theme::*;
use eframe::egui::{self, Color32, RichText, Stroke, vec2};
use egui_plot::{Line, Plot, PlotPoints};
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

/// Below this the rail becomes a row of tabs, as in the ground station.
const RAIL_FROM_WIDTH: f32 = 900.0;
const RAIL_WIDTH: f32 = 200.0;
/// From this page width on the LEDs page puts its cards side by side.
const TWO_COLUMNS_FROM_WIDTH: f32 = 860.0;
/// One step of the LED sequence: number, nine LEDs, time, three buttons.
const STEP_WIDTH: f32 = 470.0;
const CONTROL_WIDTH: f32 = 240.0;
const WHEEL_SIZE: f32 = 128.0;
const CHANNEL_NAMES: [&str; 4] = ["BUFFER1", "BUFFER2", "BUFFER3", "BUFFER4"];
const LED_GROUPS: [&str; 3] = ["D2", "D11", "D12"];
/// The longest windows the charts offer.
const LIVE_KEPT_S: f64 = 120.0;
const CAPTURE_KEPT_S: f64 = 60.0;
const MAX_POINTS: usize = 400_000;
const MAX_CONSOLE: usize = 4000;

#[derive(Clone, Copy, PartialEq, Eq)]
enum Tab {
    Live,
    Capture,
    Leds,
    Dac,
    Settings,
    System,
    Update,
    Console,
}

const TABS: [Tab; 8] =
    [Tab::Live, Tab::Capture, Tab::Leds, Tab::Dac, Tab::Settings, Tab::System, Tab::Update, Tab::Console];

impl Tab {
    fn title(self) -> &'static str {
        match self {
            Tab::Live => "Live",
            Tab::Capture => "Capture",
            Tab::Leds => "LEDs",
            Tab::Dac => "DAC",
            Tab::Settings => "Settings",
            Tab::System => "System",
            Tab::Update => "Update",
            Tab::Console => "Console",
        }
    }

    /// Line icons in a 20 x 20 box, like the ground station's rail.
    fn icon(self, p: &egui::Painter, r: egui::Rect, stroke: Stroke) {
        let at = |x: f32, y: f32| r.min + vec2(x, y);
        let path = |points: &[(f32, f32)]| {
            p.line(points.iter().map(|(x, y)| at(*x, *y)).collect(), stroke);
        };
        match self {
            Tab::Live => path(&[(2.0, 11.0), (6.0, 11.0), (9.0, 4.0), (12.0, 16.0), (14.0, 11.0), (18.0, 11.0)]),
            Tab::Capture => {
                p.circle_stroke(at(10.0, 10.0), 7.5, stroke);
                p.circle_filled(at(10.0, 10.0), 3.5, stroke.color);
            }
            Tab::Leds => {
                p.circle_stroke(at(10.0, 10.0), 3.5, stroke);
                for (x, y) in [(0.0, 1.0), (0.0, -1.0), (1.0, 0.0), (-1.0, 0.0), (0.7, 0.7), (-0.7, 0.7), (0.7, -0.7), (-0.7, -0.7)] {
                    path(&[(10.0 + 6.0 * x, 10.0 + 6.0 * y), (10.0 + 8.5 * x, 10.0 + 8.5 * y)]);
                }
            }
            Tab::Dac => path(&[(2.0, 14.0), (2.0, 5.0), (7.0, 5.0), (7.0, 15.0), (12.0, 15.0), (12.0, 5.0), (17.0, 5.0), (17.0, 14.0)]),
            Tab::Settings => {
                for (y, x) in [(5.0, 13.0), (10.0, 7.0), (15.0, 11.0)] {
                    path(&[(3.0, y), (17.0, y)]);
                    p.circle_filled(at(x, y), 2.5, stroke.color);
                }
            }
            Tab::System => {
                p.rect_stroke(egui::Rect::from_min_max(at(5.0, 5.0), at(15.0, 15.0)), 2, stroke, egui::StrokeKind::Middle);
                for v in [8.0, 12.0] {
                    path(&[(v, 2.0), (v, 5.0)]);
                    path(&[(v, 15.0), (v, 18.0)]);
                    path(&[(2.0, v), (5.0, v)]);
                    path(&[(15.0, v), (18.0, v)]);
                }
            }
            Tab::Update => {
                path(&[(10.0, 3.0), (10.0, 13.0)]);
                path(&[(6.0, 9.0), (10.0, 13.0), (14.0, 9.0)]);
                path(&[(3.0, 17.0), (17.0, 17.0)]);
            }
            Tab::Console => {
                path(&[(3.0, 5.0), (8.0, 10.0), (3.0, 15.0)]);
                path(&[(10.0, 15.0), (17.0, 15.0)]);
            }
        }
    }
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
    /// Choose `kind` from the file and the board, until the user does.
    auto: bool,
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
    fn newest(&self) -> f64 {
        self.pts.iter().filter_map(|q| q.back().map(|p| p[0])).fold(0.0, f64::max)
    }

    /// The last `window` seconds of a channel.
    fn shown(&self, ch: usize, window: f64) -> impl ExactSizeIterator<Item = &[f64; 2]> {
        let from = self.newest() - window;
        let q = &self.pts[ch];
        q.range(q.partition_point(|p| p[0] < from)..)
    }

    /// "min … • max …" over what the chart shows, as the ground station does.
    fn min_max(&self, ch: usize, window: f64) -> String {
        let (lo, hi) = self.shown(ch, window).fold((f64::INFINITY, f64::NEG_INFINITY), |(a, b), p| (a.min(p[1]), b.max(p[1])));
        if lo > hi { "no readings".into() } else { format!("min {lo:.3} • max {hi:.3}") }
    }

    /// Volts against seconds before the newest sample.
    fn plot(&self, ui: &mut egui::Ui, id: &str, enabled: &[bool; 4], window: f64) {
        let newest = self.newest();
        // The plot takes its grid and axis colours from the text colour.
        ui.visuals_mut().override_text_color = Some(colour(MUTED));
        Plot::new(id)
            .grid_spacing(egui::Rangef::new(40.0, 400.0))
            .height((ui.available_height() - 2.0 * PADDING).max(280.0))
            .include_x(-window)
            .include_x(0.0)
            .x_axis_label("seconds before the newest sample")
            .y_axis_label("V")
            .allow_scroll(false)
            .show(ui, |p| {
                for ch in (0..4).filter(|ch| enabled[*ch]) {
                    let points = self.shown(ch, window);
                    let stride = (points.len() / 6000).max(1);
                    let points: PlotPoints = points.step_by(stride).map(|p| [p[0] - newest, p[1]]).collect();
                    p.line(Line::new(CHANNEL_NAMES[ch], points).color(colour(CHANNELS[ch])).width(2.0_f32));
                }
            });
    }
}

pub struct App {
    worker: WorkerHandle,
    /// How much of the page is below the window's edge, and the widest sequence step.
    #[cfg(test)]
    hidden_height: f32,
    #[cfg(test)]
    step_width: f32,
    types: Option<H7Types>,
    tab: Tab,
    // connection
    ports: Vec<PortInfo>,
    port: String,
    encrypt: bool,
    key_path: String,
    auto_reconnect: bool,
    /// Connect was pressed and Disconnect was not.
    wanted: bool,
    connected: bool,
    conn_text: String,
    stats: LinkStats,
    board_seen: bool,
    /// The last error, until it is dismissed; the same one does not come back.
    problem: Option<String>,
    dismissed: Option<String>,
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
    brightness: u8,
    hue: f32,
    saturation: f32,
    /// The RGB LED the wheel sets; None for all three.
    colour_for: Option<usize>,
    colour_sent: Option<Instant>,
    /// When the slider last sent a value; the board's own value counts again a little later.
    brightness_sent: Option<Instant>,
    pattern_id: u8,
    pattern_period: u16,
    pattern_repeat: u8,
    seq: Vec<SeqStep>,
    seq_repeat: u8,
    // dac
    dac: [DacCommand; 2],
    dac_status: Option<DacStatus>,
    sensors: Option<H7Sensors>,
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
    fn new(worker: WorkerHandle, port: Option<String>, encrypt: bool, key_file: Option<PathBuf>) -> Self {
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
            wanted: false,
            connected: false,
            conn_text: "disconnected".into(),
            stats: LinkStats::default(),
            board_seen: false,
            problem: None,
            dismissed: None,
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
            brightness: 100,
            hue: 0.0,
            saturation: 0.0,
            colour_for: None,
            colour_sent: None,
            brightness_sent: None,
            pattern_id: 0,
            pattern_period: 0,
            pattern_repeat: 0,
            seq: vec![SeqStep::from_bits(0b001_001_001, 300), SeqStep::from_bits(0b010_010_010, 300), SeqStep::from_bits(0b100_100_100, 300)],
            seq_repeat: 0,
            #[cfg(test)]
            hidden_height: 0.0,
            #[cfg(test)]
            step_width: 0.0,
            dac: [DacCommand { channel: 1, ..Default::default() }, DacCommand { channel: 2, ..Default::default() }],
            dac_status: None,
            sensors: None,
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
                auto: true,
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
        if kind == LineKind::Error && self.dismissed.as_ref() != Some(&s) {
            self.problem = Some(s.clone());
        }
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
        self.wanted = true;
        (self.problem, self.dismissed) = (None, None);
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
                    (self.connected, self.wanted) = (true, true);
                    self.problem = None;
                    self.conn_text = format!("connected: {p}");
                    self.log(LineKind::Info, format!("connected to {p}"));
                }
                Event::Disconnected(r) => {
                    self.connected = false;
                    self.board_seen = false;
                    self.wanted &= self.auto_reconnect;
                    self.live_last = None;
                    self.conn_text = format!("disconnected ({r})");
                    self.log(LineKind::Info, format!("disconnected: {r}"));
                }
                Event::BoardDiscovered => {
                    self.board_seen = true;
                    self.log(LineKind::Info, "board \"H7\" discovered".into());
                }
                Event::BoardLog(l) => self.log(LineKind::Board, l.trim_end().to_string()),
                Event::Info(s) => self.log(LineKind::Info, s),
                Event::Error(s) => {
                    // Without auto-reconnect a failed attempt is the only one.
                    self.wanted &= self.connected || self.auto_reconnect;
                    self.log(LineKind::Error, s);
                }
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
                    self.live.trim(LIVE_KEPT_S);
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
                self.cap_series.trim(CAPTURE_KEPT_S);
            }
            BoardPacket::CaptureStatus(c) => self.cap_status = Some(c),
            BoardPacket::LedState(l) => {
                self.led_state = Some(l);
                if let Some(percent) = l.brightness
                    && self.brightness_sent.is_none_or(|t| t.elapsed() > Duration::from_secs(1))
                {
                    self.brightness = percent;
                }
            }
            BoardPacket::DacStatus(d) => self.dac_status = Some(d),
            BoardPacket::Sensors(s) => self.sensors = Some(s),
            BoardPacket::Config(c) => {
                // Keep what is being edited.
                if self.board_config.is_none_or(|old| old == self.config_edit) {
                    self.config_edit = c;
                }
                self.board_config = Some(c);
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

    // ----------------------------------------------------------------- frame

    fn status_badges(&self, ui: &mut egui::Ui) {
        let (tone, text) = match (self.connected, self.board_seen, self.wanted) {
            (true, true, _) => (Tone::Ok, "Board online"),
            (true, false, _) => (Tone::Warn, "Waiting for the board"),
            (false, _, true) => (Tone::Warn, "Connecting"),
            (false, _, false) => (Tone::Neutral, "Not connected"),
        };
        badge(ui, tone, text).on_hover_text(&self.conn_text);
        if self.encrypt {
            badge(ui, Tone::Info, "Encrypted").on_hover_text("This link uses the key chosen on the System page");
        }
        if let Some((s, at)) = &self.status {
            let period = self.board_config.map_or(0.0, |c| c.status_period_ms as f32 / 1000.0);
            let age = at.elapsed().as_secs_f32();
            if age > (2.5 * period).max(3.0) {
                badge(ui, Tone::Warn, &format!("Status {age:.0} s old"));
            }
            if s.flag(status_flags::BOOT_PENDING_CONFIRM) {
                badge(ui, Tone::Warn, "Firmware on trial");
            }
        }
        if self.cap_status.as_ref().is_some_and(|c| c.state == 1) {
            badge(ui, Tone::Info, "Capturing");
        }
        if self.stats.recording {
            let paths: Vec<_> = self.stats.recording_paths.iter().map(|p| p.display().to_string()).collect();
            badge(ui, Tone::Danger, &format!("Recording {}", self.stats.recorded_frames)).on_hover_text(paths.join("\n"));
        }
        if self.ota.running {
            badge(ui, Tone::Info, &format!("Updating {:.0} %", 100.0 * self.ota_fraction()));
        }
    }

    fn header(&mut self, ui: &mut egui::Ui) {
        ui.horizontal_wrapped(|ui| {
            ui.heading(self.tab.title());
            ui.add_space(GAP);
            self.status_badges(ui);
        });
        ui.horizontal_wrapped(|ui| {
            let shown = |p: &PortInfo| if p.is_h7 { format!("{} (H7 Prototype)", p.name) } else { p.name.clone() };
            let label = match self.ports.iter().find(|p| p.name == self.port) {
                Some(p) => shown(p),
                None if self.port.is_empty() => "Choose a port".into(),
                None => self.port.clone(),
            };
            // Beside its two buttons, also in a narrow window.
            let width = (ui.available_width() - 230.0).clamp(150.0, 300.0);
            ui.add_enabled_ui(!self.wanted, |ui| {
                egui::ComboBox::from_id_salt("port").width(width).selected_text(label).truncate().show_ui(ui, |ui| {
                    for p in &self.ports {
                        ui.selectable_value(&mut self.port, p.name.clone(), shown(p)).on_hover_text(&p.description);
                    }
                });
            });
            if ui.button("Rescan").clicked() {
                self.ports = serial::list_ports();
            }
            if self.wanted {
                if danger(ui, true, "Disconnect").clicked() {
                    self.worker.send(Command::Disconnect);
                    (self.wanted, self.connected) = (false, false);
                    self.conn_text = "disconnected".into();
                }
            } else if primary(ui, !self.port.is_empty(), "Connect").clicked() {
                self.connect();
            }
        });
        if let Some(p) = self.problem.clone()
            && notice(ui, Tone::Danger, &p)
        {
            self.dismissed = self.problem.take();
        }
    }

    fn navigation(&mut self, ui: &mut egui::Ui) {
        ui.label(RichText::new("UB SEDS").size(TEXT_XS).color(colour(MUTED)));
        ui.label(RichText::new("H7 Prototype").size(TEXT_LG).strong());
        ui.add_space(GROUP_GAP);
        for (group, tabs) in [("Measure", &TABS[..2]), ("Outputs", &TABS[2..4]), ("Board", &TABS[4..])] {
            section_label(ui, group);
            for tab in tabs {
                if nav_item(ui, *tab == self.tab, tab.title(), |p, r, s| tab.icon(p, r, s)).clicked() {
                    self.tab = *tab;
                }
            }
            ui.add_space(GROUP_GAP);
        }
        if let Some((s, _)) = &self.status {
            ui.with_layout(egui::Layout::bottom_up(egui::Align::Min), |ui| {
                muted(ui, format!("Firmware {}, slot {}", format_packed_version(s.app_version), slot_name(s.active_slot)));
            });
        }
    }

    fn layout(&mut self, ui: &mut egui::Ui) {
        let panel = |fill, margin: f32| egui::Frame::new().fill(colour(fill)).inner_margin(margin);
        if ui.ctx().content_rect().width() >= RAIL_FROM_WIDTH {
            egui::Panel::left("rail")
                .exact_size(RAIL_WIDTH)
                .resizable(false)
                .frame(panel(BAR, GROUP_GAP))
                .show(ui, |ui| self.navigation(ui));
        } else {
            egui::Panel::top("tabs").frame(panel(BAR, GAP)).show(ui, |ui| {
                egui::ScrollArea::horizontal().show(ui, |ui| {
                    ui.horizontal(|ui| {
                        for tab in TABS {
                            chip(ui, &mut self.tab, tab, tab.title());
                        }
                    });
                });
            });
        }
        egui::Panel::top("header")
            .show_separator_line(false)
            .frame(panel(PAGE, PADDING))
            .show(ui, |ui| self.header(ui));
        let mut page = panel(PAGE, PADDING);
        page.inner_margin.top = 0;
        egui::CentralPanel::default().frame(page).show(ui, |ui| {
            let _page = egui::ScrollArea::vertical().id_salt(self.tab.title()).auto_shrink([false, false]).show(ui, |ui| {
                ui.spacing_mut().item_spacing.y = GROUP_GAP;
                match self.tab {
                    Tab::Live => self.live_page(ui),
                    Tab::Capture => self.capture_page(ui),
                    Tab::Leds => self.led_page(ui),
                    Tab::Dac => self.dac_page(ui),
                    Tab::Settings => self.settings_page(ui),
                    Tab::System => self.system_page(ui),
                    Tab::Update => self.update_page(ui),
                    Tab::Console => self.console_page(ui),
                }
            });
            #[cfg(test)]
            {
                self.hidden_height = _page.content_size.y - _page.inner_rect.height();
            }
        });
    }

    // ----------------------------------------------------------------- pages

    fn live_page(&mut self, ui: &mut egui::Ui) {
        let values: Vec<_> = (0..4)
            .map(|ch| {
                let value = self.live_last.map_or("—".into(), |v| format!("{:+.4} V", v[ch]));
                (CHANNEL_NAMES[ch], value, self.live.min_max(ch, self.live_window))
            })
            .collect();
        tiles_coloured(ui, &values, &CHANNELS);
        if self.board_config.is_some_and(|c| c.flags & config_flags::LIVE_STREAM == 0) {
            note(ui, Tone::Warn, "The board does not send live data. Turn on “Live stream” on the Settings page.");
        }
        card(ui, |ui| {
            channel_toggles(ui, &mut self.live_enabled);
            ui.horizontal_wrapped(|ui| {
                for (seconds, l) in [(5.0, "5 s"), (10.0, "10 s"), (30.0, "30 s"), (60.0, "1 min"), (LIVE_KEPT_S, "2 min")] {
                    chip(ui, &mut self.live_window, seconds, l);
                }
                ui.separator();
                if ui.button(if self.live_paused { "Resume" } else { "Pause" }).clicked() {
                    self.live_paused = !self.live_paused;
                }
                if ui.button("Clear").clicked() {
                    self.live.clear();
                }
                if let Some(c) = &self.board_config {
                    muted(ui, format!("{} readings/s", c.live_rate_hz));
                }
            });
            self.live.plot(ui, "live_plot", &self.live_enabled, self.live_window);
        });
    }

    fn capture_page(&mut self, ui: &mut egui::Ui) {
        if let Some(c) = &self.cap_status {
            let lost = |n: u64| if n == 0 { "none lost".into() } else { format!("{n} lost") };
            let s = &self.stats;
            tiles(
                ui,
                &[
                    ("Capture", sentence(capture_state_name(c.state)), format!("number {}, {:.1} s", c.capture_id, c.elapsed_ms as f32 / 1000.0)),
                    ("Captured", c.frames_captured.to_string(), format!("{} Hz, {}", c.sample_rate_hz, lost(c.frames_dropped as u64))),
                    ("Received here", s.block_frames.to_string(), format!("{} gaps, {}", s.block_gaps, lost(s.block_missing_frames))),
                    ("SD card", display::bytes(c.sd_written_kib as u64 * 1024), format!("{}, {} errors", c.file_name(), c.sd_errors)),
                    ("Board buffer", display::bytes(c.ring_used_kib as u64 * 1024), format!("of {}", display::bytes(c.ring_size_kib as u64 * 1024))),
                ],
            );
        }
        card(ui, |ui| self.capture_controls(ui));
        card(ui, |ui| self.recording_controls(ui));
        card(ui, |ui| {
            channel_toggles(ui, &mut self.cap_enabled);
            ui.horizontal_wrapped(|ui| {
                for (seconds, l) in [(0.01, "10 ms"), (0.1, "100 ms"), (1.0, "1 s"), (5.0, "5 s"), (CAPTURE_KEPT_S, "1 min")] {
                    chip(ui, &mut self.cap_window, seconds, l);
                }
            });
            self.cap_series.plot(ui, "cap_plot", &self.cap_enabled, self.cap_window);
        });
    }

    fn capture_controls(&mut self, ui: &mut egui::Ui) {
        title(ui, "New capture");
        form_row(ui, "Channels", "", |ui| {
            ui.horizontal(|ui| {
                for (ch, on) in self.cap_mask.iter_mut().enumerate() {
                    check(ui, true, on, &format!("{}", ch + 1));
                }
            });
        });
        form_row(ui, "Rate", "for each channel; 0 uses the board's setting", |ui| {
            number(ui, egui::DragValue::new(&mut self.cap_rate).range(0..=200_000).suffix(" Hz"));
        });
        form_row(ui, "Duration", "0: until it is stopped", |ui| {
            number(ui, egui::DragValue::new(&mut self.cap_duration).range(0..=u32::MAX).suffix(" ms"));
        });
        form_row(ui, "Send here one in", "1: every reading; the SD card gets them all", |ui| {
            number(ui, egui::DragValue::new(&mut self.cap_decimation).range(1..=100_000));
        });
        form_row(ui, "Store", "", |ui| {
            ui.horizontal_wrapped(|ui| {
                check(ui, !self.cap_use_defaults, &mut self.cap_to_sd, "SD card");
                check(ui, !self.cap_use_defaults, &mut self.cap_stream, "Send here");
                check(ui, true, &mut self.cap_use_defaults, "As in the board's settings");
            });
        });
        if self.cap_to_sd && !self.cap_use_defaults && self.status.is_some_and(|(s, _)| !s.flag(status_flags::SD_PRESENT)) {
            note(ui, Tone::Warn, "The board has no SD card.");
        }
        form_row(ui, "Label", "up to 16 characters", |ui| {
            ui.add(
                egui::TextEdit::singleline(&mut self.cap_label)
                    .char_limit(16)
                    .desired_width(CONTROL_WIDTH)
                    .min_size(vec2(0.0, BUTTON_MIN_HEIGHT))
                    .align(egui::Align2::LEFT_CENTER),
            );
        });
        ui.horizontal_wrapped(|ui| {
            if primary(ui, self.connected, "Start").clicked() {
                self.start_capture();
            }
            if danger(ui, self.connected, "Stop").clicked() {
                self.send(|t| t.capture_command, CaptureCommand::simple(CaptureOp::Stop).encode(), "capture stop");
            }
            if ui.add_enabled(self.connected, egui::Button::new("Refresh")).clicked() {
                self.send(|t| t.capture_command, CaptureCommand::simple(CaptureOp::ReportStatus).encode(), "capture status");
            }
        });
    }

    fn start_capture(&mut self) {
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
        let cmd = CaptureCommand {
            op: CaptureOp::Start,
            channel_mask: (0..4).filter(|c| self.cap_mask[*c]).map(|c| 1u8 << c).sum(),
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

    fn recording_controls(&mut self, ui: &mut egui::Ui) {
        title(ui, "Record on this computer");
        for (label, ext, path) in [("CSV file", "csv", &mut self.rec_csv), ("Raw file (.bin)", "bin", &mut self.rec_bin)] {
            form_row(ui, label, "", |ui| {
                ui.horizontal_wrapped(|ui| {
                    text_field(ui, !self.stats.recording, path, 2.0 * CONTROL_WIDTH, "not recorded");
                    if ui.add_enabled(!self.stats.recording, egui::Button::new("Choose…")).clicked()
                        && let Some(p) = rfd::FileDialog::new().add_filter(ext, &[ext]).set_file_name(format!("capture.{ext}")).save_file()
                    {
                        *path = p.display().to_string();
                    }
                });
            });
        }
        let file = |s: &str| (!s.trim().is_empty()).then(|| PathBuf::from(s.trim()));
        let (csv, bin) = (file(&self.rec_csv), file(&self.rec_bin));
        ui.horizontal_wrapped(|ui| {
            if self.stats.recording {
                if danger(ui, true, "Stop recording").clicked() {
                    self.worker.send(Command::StopRecording);
                }
                muted(ui, format!("{} blocks, {} readings", self.stats.recorded_blocks, self.stats.recorded_frames));
            } else if ui.add_enabled(csv.is_some() || bin.is_some(), egui::Button::new("Start recording")).clicked() {
                self.worker.send(Command::StartRecording { csv, bin });
            }
        });
    }

    fn led_page(&mut self, ui: &mut egui::Ui) {
        if ui.available_width() >= TWO_COLUMNS_FROM_WIDTH {
            ui.columns(2, |c| {
                self.led_set(&mut c[0]);
                self.led_pattern(&mut c[1]);
            });
        } else {
            self.led_set(ui);
            self.led_pattern(ui);
        }
        card(ui, |ui| self.sequence_editor(ui));
    }

    fn led_set(&mut self, ui: &mut egui::Ui) {
        card(ui, |ui| {
            let state = self.led_state.map_or("Connect to the board to see its LEDs.".into(), |l| {
                let pattern = LED_PATTERNS.iter().find(|(id, _)| *id == l.pattern_id).map_or("unknown", |(_, n)| n);
                match l.mode {
                    0 => "Steady".into(),
                    1 => format!("Sequence, step {}, played {} times", l.step_index + 1, l.loops_done),
                    2 => format!("Pattern “{pattern}”, played {} times", l.loops_done),
                    m => format!("Mode {}", led_mode_name(m)),
                }
            });
            low_row(ui, |ui| {
                title(ui, "On the board");
                ui.add_space(GAP);
                muted(ui, state);
            });
            let mut bits = SeqStep::from_bits(self.led_state.map_or(0, |l| l.led_bits), 0).leds;
            led_groups(ui, &mut bits, egui::Sense::hover());
        });
        card(ui, |ui| {
            self.brightness_slider(ui);
            ui.horizontal_top(|ui| {
                self.colour_picker(ui);
                ui.vertical(|ui| self.led_switches(ui));
            });
        });
    }

    /// The LEDs follow the pointer on the wheel, 20 times a second at most.
    fn colour_picker(&mut self, ui: &mut egui::Ui) {
        let enabled = self.connected && self.led_state.is_some_and(|l| l.brightness.is_some());
        ui.vertical(|ui| {
            ui.set_width(WHEEL_SIZE);
            ui.spacing_mut().item_spacing.y = 4.0;
            let r = colour_wheel(ui, enabled, WHEEL_SIZE, &mut self.hue, &mut self.saturation);
            low_row(ui, |ui| {
                let name = |of: Option<usize>| of.map_or("All LEDs", |g| LED_GROUPS[g]);
                egui::ComboBox::from_id_salt("colour for").width(WHEEL_SIZE - 8.0).selected_text(name(self.colour_for)).show_ui(ui, |ui| {
                    for of in [None, Some(0), Some(1), Some(2)] {
                        ui.selectable_value(&mut self.colour_for, of, name(of));
                    }
                });
            });
            let due = self.colour_sent.is_none_or(|t| t.elapsed() > Duration::from_millis(50));
            if (r.changed() && (due || !r.dragged())) || r.drag_stopped() {
                self.colour_sent = Some(Instant::now());
                let mask = self.colour_for.map_or(LED_ALL_MASK, |g| 0b111 << (3 * g));
                let [red, green, blue, _] = wheel_colour(self.hue, self.saturation).to_array();
                self.send_leds(LedCommand::colour(mask, [red, green, blue]), "LED colour");
            }
        });
    }

    fn led_switches(&mut self, ui: &mut egui::Ui) {
            led_groups(ui, &mut self.led_toggles, egui::Sense::click());
            ui.horizontal_wrapped(|ui| {
                if primary(ui, self.connected, "Set LEDs").clicked() {
                    let values = SeqStep { leds: self.led_toggles, duration_ms: 0 }.bits();
                    self.send_leds(LedCommand::set(LED_ALL_MASK, values), "LED set");
                }
                if ui.button("All on").clicked() {
                    self.led_toggles = [true; LED_COUNT];
                }
                if ui.button("All off").clicked() {
                    self.led_toggles = [false; LED_COUNT];
                }
            });
    }

    /// The LEDs follow while the slider moves, 20 times a second at most.
    fn brightness_slider(&mut self, ui: &mut egui::Ui) {
        let dims = self.led_state.is_none_or(|l| l.brightness.is_some());
        low_row(ui, |ui| {
            title(ui, "Set");
            ui.add_space(PADDING);
            muted(ui, "Brightness");
            ui.spacing_mut().slider_width = (ui.available_width() - 80.0).clamp(80.0, CONTROL_WIDTH);
            let slider = egui::Slider::new(&mut self.brightness, 0..=100).suffix(" %");
            let r = ui.add_enabled(self.connected && dims, slider);
            let due = self.brightness_sent.is_none_or(|t| t.elapsed() > Duration::from_millis(50));
            if (r.changed() && (due || !r.dragged())) || r.drag_stopped() {
                self.brightness_sent = Some(Instant::now());
                self.send_leds(LedCommand::brightness(self.brightness), "LED brightness");
            }
        });
        if !dims {
            muted(ui, "The firmware on the board cannot dim its LEDs yet.");
        }
    }

    fn led_pattern(&mut self, ui: &mut egui::Ui) {
        card(ui, |ui| {
            title(ui, "Pattern");
            form_row(ui, "Pattern", "", |ui| {
                egui::ComboBox::from_id_salt("pattern")
                    .width(CONTROL_WIDTH)
                    .selected_text(sentence(LED_PATTERNS[self.pattern_id as usize].1))
                    .show_ui(ui, |ui| {
                        for (id, n) in LED_PATTERNS {
                            if ui.selectable_value(&mut self.pattern_id, id, sentence(n)).changed() {
                                self.pattern_period = 0; // each pattern has its own default
                            }
                        }
                    });
            });
            let default = if self.pattern_id >= 5 { "2 s per colour" } else { "200 ms" };
            form_row(ui, "Step time", "", |ui| {
                number(ui, zero_as(egui::DragValue::new(&mut self.pattern_period).range(0..=60_000), default, " ms"));
            });
            form_row(ui, "Times", "", |ui| {
                number(ui, zero_as(egui::DragValue::new(&mut self.pattern_repeat).range(0..=255), "until stopped", ""));
            });
            ui.horizontal(|ui| {
                if primary(ui, self.connected, "Play pattern").clicked() {
                    self.send_leds(LedCommand::pattern(self.pattern_id, self.pattern_period, self.pattern_repeat), "LED pattern");
                }
                if danger(ui, self.connected, "Stop").on_hover_text("Stops a pattern or a sequence").clicked() {
                    self.send_leds(LedCommand::stop(), "LED stop");
                }
            });
        });
    }

    fn send_leds(&mut self, command: LedCommand, what: &str) {
        match command.encode() {
            Ok(b) => self.send(|t| t.led_command, b, what),
            Err(e) => self.log(LineKind::Error, e),
        }
    }

    fn sequence_editor(&mut self, ui: &mut egui::Ui) {
        ui.horizontal_wrapped(|ui| {
            title(ui, "Sequence");
            ui.add_space(GAP);
            let steps = || self.seq.iter().map(|s| LedStep { led_bits: s.bits(), duration_ms: s.duration_ms }).collect();
            if primary(ui, self.connected && !self.seq.is_empty(), "Play sequence").clicked() {
                self.send_leds(LedCommand::sequence(steps(), self.seq_repeat), "LED sequence");
            }
            if ui.add_enabled(self.seq.len() < LED_MAX_STEPS, egui::Button::new("Add step")).clicked() {
                let last = self.seq.last().cloned().unwrap_or(SeqStep { leds: [false; LED_COUNT], duration_ms: 250 });
                self.seq.push(last);
            }
            if ui.button("Export…").clicked()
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
            if ui.button("Import…").clicked()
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
            let times = egui::DragValue::new(&mut self.seq_repeat).range(0..=255).prefix("Times: ");
            ui.add_sized([170.0, BUTTON_MIN_HEIGHT], zero_as(times, "until stopped", ""));
            muted(ui, format!("{} of {LED_MAX_STEPS} steps", self.seq.len()));
        });
        let mut action: Option<(usize, i32)> = None; // (index, -1 up / +1 down / 0 delete)
        // All steps are in view, down the first column and then down the next.
        let columns = ((ui.available_width() / STEP_WIDTH) as usize).max(1);
        let rows = self.seq.len().div_ceil(columns).max(1);
        ui.columns(columns, |c| {
            for (n, (ui, steps)) in c.iter_mut().zip(self.seq.chunks_mut(rows)).enumerate() {
                ui.spacing_mut().interact_size.y = 24.0;
                ui.spacing_mut().button_padding = vec2(5.0, 1.0);
                ui.spacing_mut().item_spacing = vec2(4.0, 2.0);
                for (k, s) in steps.iter_mut().enumerate() {
                    let i = n * rows + k;
                    ui.push_id(i, |ui| {
                        let _row = ui.horizontal_wrapped(|ui| {
                            ui.add_sized([20.0, 24.0], egui::Label::new(RichText::new(format!("{}", i + 1)).size(TEXT_SM).color(colour(MUTED))));
                            led_row(ui, &mut s.leds, egui::Sense::click());
                            ui.add_sized([72.0, 24.0], egui::DragValue::new(&mut s.duration_ms).range(1..=65_535).suffix(" ms"));
                            for (label, what, d) in [("⏶", "Move up", -1), ("⏷", "Move down", 1), ("🗙", "Delete", 0)] {
                                if ui.button(label).on_hover_text(what).clicked() {
                                    action = Some((i, d));
                                }
                            }
                        });
                        #[cfg(test)]
                        {
                            self.step_width = self.step_width.max(_row.response.rect.width());
                        }
                    });
                }
            }
        });
        match action {
            Some((i, 0)) => {
                self.seq.remove(i);
            }
            Some((i, -1)) if i > 0 => self.seq.swap(i, i - 1),
            Some((i, 1)) if i + 1 < self.seq.len() => self.seq.swap(i, i + 1),
            _ => {}
        }
    }

    fn dac_page(&mut self, ui: &mut egui::Ui) {
        muted(ui, "The output stays between 0 and 3 V. The amplitude is the peak, above and below the offset.");
        for c in 0..2 {
            card(ui, |ui| {
                title(ui, &format!("Channel {}", c + 1));
                if let Some(s) = &self.dac_status {
                    let st = &s.channels[c];
                    ui.horizontal_wrapped(|ui| {
                        if st.running != 0 {
                            badge(ui, Tone::Ok, "Running");
                            muted(
                                ui,
                                format!(
                                    "{}, {:.3} V around {:.3} V, {:.3} Hz, duty {:.2}, {} points",
                                    waveform_name(st.waveform),
                                    st.amplitude_v,
                                    st.offset_v,
                                    st.actual_frequency_hz,
                                    st.duty,
                                    st.table_len
                                ),
                            );
                        } else {
                            badge(ui, Tone::Neutral, "Stopped");
                        }
                    });
                }
                let d = &mut self.dac[c];
                form_row(ui, "Waveform", "", |ui| {
                    egui::ComboBox::from_id_salt(("wf", c)).width(CONTROL_WIDTH).selected_text(sentence(d.waveform.name())).show_ui(ui, |ui| {
                        for w in Waveform::ALL {
                            ui.selectable_value(&mut d.waveform, w, sentence(w.name()));
                        }
                    });
                });
                form_row(ui, "Amplitude", "", |ui| {
                    number(ui, egui::DragValue::new(&mut d.amplitude_v).range(0.0..=3.0).speed(0.01).suffix(" V"));
                });
                form_row(ui, "Offset", "", |ui| {
                    number(ui, egui::DragValue::new(&mut d.offset_v).range(0.0..=3.0).speed(0.01).suffix(" V"));
                });
                form_row(ui, "Frequency", "", |ui| {
                    number(ui, egui::DragValue::new(&mut d.frequency_hz).range(0.0..=1_000_000.0).speed(1.0).suffix(" Hz"));
                });
                if d.waveform == Waveform::Square {
                    form_row(ui, "Duty", "0 to 1", |ui| {
                        number(ui, egui::DragValue::new(&mut d.duty).range(0.0..=1.0).speed(0.01));
                    });
                }
                if primary(ui, self.connected, "Apply").clicked() {
                    let cmd = self.dac[c];
                    match cmd.validate() {
                        Ok(()) => self.send(|t| t.dac_command, cmd.encode(), &format!("DAC ch{}", c + 1)),
                        Err(e) => self.log(LineKind::Error, e),
                    }
                }
            });
        }
    }

    fn settings_page(&mut self, ui: &mut egui::Ui) {
        let board = self.board_config;
        let e = &mut self.config_edit;
        // What the board has, next to a setting that was changed here.
        let differs = |ui: &mut egui::Ui, text: &dyn Fn(&H7Config) -> Option<String>| {
            if let Some(t) = board.as_ref().and_then(text) {
                ui.label(RichText::new(format!("board: {t}")).size(TEXT_XS).color(Tone::Warn.text()));
            }
        };
        fn changed<T: PartialEq + std::fmt::Display>(board: T, edit: T, unit: &str) -> Option<String> {
            (board != edit).then(|| format!("{board}{unit}"))
        }
        card(ui, |ui| {
            title(ui, "Channels");
            form_row(ui, "Measured", "", |ui| {
                ui.horizontal(|ui| {
                    for ch in 0..4 {
                        let mut on = e.channel_mask & (1 << ch) != 0;
                        if check(ui, true, &mut on, &format!("{}", ch + 1)).changed() {
                            e.channel_mask ^= 1 << ch;
                        }
                    }
                    let mask = e.channel_mask;
                    differs(ui, &|b| {
                        let on: Vec<_> = (0..4).filter(|c| b.channel_mask & (1 << c) != 0).map(|c| (c + 1).to_string()).collect();
                        (b.channel_mask != mask).then(|| on.join(", "))
                    });
                });
            });
            for (ch, name) in CHANNEL_NAMES.iter().enumerate() {
                form_row(ui, &format!("{name} gain, offset"), "", |ui| {
                    ui.horizontal(|ui| {
                        let size = [(CONTROL_WIDTH - GAP) / 2.0, BUTTON_MIN_HEIGHT];
                        ui.add_sized(size, egui::DragValue::new(&mut e.gain[ch]).speed(0.001).max_decimals(6));
                        ui.add_sized(size, egui::DragValue::new(&mut e.offset_v[ch]).speed(0.001).max_decimals(6).suffix(" V"));
                        let (gain, offset) = (e.gain[ch], e.offset_v[ch]);
                        differs(ui, &|b| (b.gain[ch] != gain || b.offset_v[ch] != offset).then(|| format!("{}, {} V", b.gain[ch], b.offset_v[ch])));
                    });
                });
            }
        });
        card(ui, |ui| {
            title(ui, "Data");
            ui.scope(|ui| {
                ui.spacing_mut().interact_size.y = 28.0;
                for (bit, name, help) in [
                    (config_flags::LIVE_STREAM, "Live stream", "send the readings of the Live page"),
                    (config_flags::CAPTURE_ON_BOOT, "Capture at start-up", "start a capture when the board starts"),
                    (config_flags::CAPTURE_TO_SD, "Captures to the SD card", "unless the capture says otherwise"),
                    (config_flags::CAPTURE_STREAM_TO_HOST, "Captures to the computer", "unless the capture says otherwise"),
                ] {
                    let mut on = e.flags & bit != 0;
                    ui.horizontal_wrapped(|ui| {
                        if check(ui, true, &mut on, name).on_hover_text(help).changed() {
                            e.flags ^= bit;
                        }
                        let flags = e.flags;
                        differs(ui, &|b| ((b.flags ^ flags) & bit != 0).then(|| if b.flags & bit != 0 { "on" } else { "off" }.into()));
                    });
                }
            });
            for (label, help, unit, most, value, of) in [
                ("Live rate", "0 to 200 Hz", " Hz", 1000, &mut e.live_rate_hz, (|b| b.live_rate_hz) as fn(&H7Config) -> u32),
                ("Capture rate", "1 to 200000 Hz", " Hz", 300_000, &mut e.capture_rate_hz, |b| b.capture_rate_hz),
                ("Status every", "100 to 10000 ms", " ms", 60_000, &mut e.status_period_ms, |b| b.status_period_ms),
                ("SD write size", "16 to 1024 KiB, a power of two", " KiB", 4096, &mut e.sd_chunk_kib, |b| b.sd_chunk_kib),
                ("Capture buffer", "1024 to 49152 KiB", " KiB", 100_000, &mut e.ring_kib, |b| b.ring_kib),
            ] {
                form_row(ui, label, help, |ui| {
                    number(ui, egui::DragValue::new(value).range(0..=most).suffix(unit));
                    let value = *value;
                    differs(ui, &|b| changed(of(b), value, unit));
                });
            }
        });
        let edit = self.config_edit;
        let unsaved = board.is_some_and(|b| b != edit);
        let valid = edit.validate();
        ui.horizontal_wrapped(|ui| {
            if primary(ui, self.connected && valid.is_ok() && board != Some(edit), "Save to the board").clicked() {
                self.send(|t| t.config_set, edit.encode(), "settings");
            }
            if ui.add_enabled(unsaved, egui::Button::new("Undo changes")).clicked()
                && let Some(b) = board
            {
                self.config_edit = b;
            }
            if ui.button("Defaults").on_hover_text("Fills in the defaults; save to use them").clicked() {
                self.config_edit = H7Config::default();
            }
            if ui.add_enabled(self.connected, egui::Button::new("Read again")).clicked() {
                self.system(SystemOp::SendConfig, "read settings");
            }
        });
        match &valid {
            Err(errors) => note(ui, Tone::Danger, &errors.join("\n")),
            Ok(()) if board.is_none() => muted(ui, "The board has not sent its settings yet."),
            Ok(()) if unsaved => muted(ui, "Not saved yet."),
            Ok(()) => muted(ui, "The board uses these settings."),
        }
    }

    fn system_page(&mut self, ui: &mut egui::Ui) {
        self.system_buttons(ui);
        if let Some((s, _)) = &self.status {
            let sd = match (s.flag(status_flags::SD_PRESENT), s.flag(status_flags::SD_MOUNTED)) {
                (false, _) => ("No card".into(), "the board works without one".into()),
                (true, false) => ("Not mounted".into(), "use Remount SD, or another card".into()),
                (true, true) => (display::bytes(s.sd_free_kib as u64 * 1024), "free".into()),
            };
            let memory = match (s.flag(status_flags::HYPERRAM_OK), s.flag(status_flags::HYPERFLASH_OK)) {
                (true, true) => "OK",
                (false, true) => "RAM failed",
                (true, false) => "Flash failed",
                (false, false) => "Both failed",
            };
            let temperature = match &self.sensors {
                Some(t) => ("Chip temperature", display::celsius(t.hottest_c()), display::thermal_step(t)),
                None => ("Chip temperature", format!("{:.1} °C", s.mcu_temp_c), "speed not reported".into()),
            };
            tiles(
                ui,
                &[
                    ("Application", format_packed_version(s.app_version), format!("slot {}", slot_name(s.active_slot))),
                    ("Uptime", display::uptime(s.uptime_ms), format!("reset: {}", display::reset_reason(s.reset_reason))),
                    temperature,
                    ("SD card", sd.0, sd.1),
                    ("HyperRAM, HyperFlash", memory.into(), format!("{} of RAM free", display::bytes(s.ext_heap_free_bytes as u64))),
                ],
            );
            if let Some(t) = &self.sensors {
                if t.flag(sensor_flags::AT_LIMIT) {
                    note(ui, Tone::Danger, "The chip is at its 100 °C limit. The board is running slower to cool down.");
                } else if t.flag(sensor_flags::HOT) {
                    note(ui, Tone::Warn, "The chip is hot. The board is running slower to stay below 100 °C.");
                }
                if t.flag(sensor_flags::AFTER_THERMAL_SHUTDOWN) {
                    note(ui, Tone::Danger, "The board powered itself down because the chip reached 115 °C, and has restarted since.");
                }
            }
            for (flag, name) in [(status_flags::HYPERRAM_OK, "HyperRAM"), (status_flags::HYPERFLASH_OK, "HyperFlash")] {
                if !s.flag(flag) {
                    note(ui, Tone::Danger, &format!("{name} does not work. Run the hardware tests to find out why."));
                }
            }
        }
        card(ui, |ui| self.connection_settings(ui));
        card(ui, |ui| {
            title(ui, "Link");
            let s = &self.stats;
            let mut rows = vec![
                ("State", self.conn_text.clone()),
                ("Received", format!("{} frames, {:.1} KB/s", s.frames_rx, s.rx_bps / 1000.0)),
                ("Sent", format!("{} frames, {:.1} KB/s", s.frames_tx, s.tx_bps / 1000.0)),
                ("Errors", format!("{} CRC, {} bad headers, {} bytes discarded", s.crc_errors, s.bad_headers, s.discarded_bytes)),
                ("Log lines", s.logs.to_string()),
            ];
            if s.router_errors > 0 {
                rows.push(("Router errors", format!("{}: {}", s.router_errors, s.last_router_error.as_deref().unwrap_or("unknown"))));
            }
            details(ui, rows);
        });
        card(ui, |ui| {
            title(ui, "Temperatures");
            match &self.sensors {
                Some(t) => details(ui, display::sensor_lines(t)),
                None => muted(ui, "The board has not sent its temperatures yet (firmware before H7_SENSORS)."),
            }
        });
        card(ui, |ui| {
            title(ui, "Board status");
            match &self.status {
                Some((s, _)) => details(ui, display::status_lines(s)),
                None => muted(ui, "The board has not sent its status yet."),
            }
        });
    }

    fn system_buttons(&mut self, ui: &mut egui::Ui) {
        const OPS: [(SystemOp, &str, &str, bool); 6] = [
            (SystemOp::SendStatus, "Refresh", "", false),
            (SystemOp::RemountSd, "Remount SD", "", false),
            (SystemOp::ConfirmImage, "Confirm firmware", "The firmware confirms itself within 10 s of running well; three starts without that bring back the old one", false),
            (SystemOp::RestoreDefaults, "Restore default settings", "", true),
            (SystemOp::Reboot, "Reboot", "", true),
            (SystemOp::RebootToRecovery, "Reboot to recovery", "The bootloader then waits for firmware over USB, the ST-Link or USART2 (build.py flash). It always installs a slot A image", true),
        ];
        if self.armed.is_some_and(|(_, t)| t.elapsed() > Duration::from_secs(4)) {
            self.armed = None;
        }
        ui.horizontal_wrapped(|ui| {
            for (op, label, help, confirm) in OPS {
                let armed = self.armed.is_some_and(|(o, _)| o == op);
                let mut r = if confirm {
                    danger(ui, self.connected, if armed { "Press again to confirm" } else { label })
                } else {
                    ui.add_enabled(self.connected, egui::Button::new(label))
                };
                if !help.is_empty() {
                    r = r.on_hover_text(help);
                }
                if r.clicked() {
                    if confirm && !armed {
                        self.armed = Some((op, Instant::now()));
                    } else {
                        self.armed = None;
                        self.system(op, &label.to_lowercase());
                    }
                }
            }
        });
    }

    fn connection_settings(&mut self, ui: &mut egui::Ui) {
        title(ui, "Connection");
        if check(ui, true, &mut self.auto_reconnect, "Reconnect by itself").changed() {
            self.worker.send(Command::SetAutoReconnect(self.auto_reconnect));
            self.wanted &= self.connected || self.auto_reconnect;
        }
        ui.add_enabled_ui(!self.wanted, |ui| {
            check(ui, true, &mut self.encrypt, "Encryption")
                .on_hover_text("SEDSnet end-to-end encryption, key ID 0x48370001. The firmware must be built with the same key")
                .on_disabled_hover_text("Disconnect to change this");
            if self.encrypt {
                form_row(ui, "Key file (64 hex digits)", "", |ui| {
                    ui.horizontal_wrapped(|ui| {
                        text_field(ui, true, &mut self.key_path, 2.0 * CONTROL_WIDTH, "");
                        if ui.button("Choose…").clicked()
                            && let Some(p) = rfd::FileDialog::new().add_filter("key", &["key", "txt", "hex"]).pick_file()
                        {
                            self.key_path = p.display().to_string();
                        }
                    });
                });
            }
        });
    }

    fn ota_fraction(&self) -> f32 {
        if self.ota.total > 0 { self.ota.acked as f32 / self.ota.total as f32 } else { 0.0 }
    }

    fn update_page(&mut self, ui: &mut egui::Ui) {
        if let Some((s, _)) = &self.status {
            let state = if s.flag(status_flags::BOOT_PENDING_CONFIRM) { "on trial" } else { "confirmed" };
            tiles(
                ui,
                &[
                    ("Running now", format_packed_version(s.app_version), format!("slot {}, {state}", slot_name(s.active_slot))),
                    ("Slot A", format_packed_version(s.slot_a_version), String::new()),
                    ("Slot B", format_packed_version(s.slot_b_version), String::new()),
                    ("Bootloader", format!("v{}", s.bootloader_version), String::new()),
                ],
            );
        }
        card(ui, |ui| self.install_controls(ui));
        if !self.ota.log.is_empty() {
            card(ui, |ui| {
                title(ui, "Log");
                egui::ScrollArea::vertical().id_salt("ota log").stick_to_bottom(true).auto_shrink([false, true]).max_height(320.0).show(ui, |ui| {
                    ui.spacing_mut().item_spacing.y = 4.0;
                    for l in &self.ota.log {
                        code(ui, l);
                    }
                });
            });
        }
    }

    fn install_controls(&mut self, ui: &mut egui::Ui) {
        title(ui, "Install firmware");
        if self.ota.kind != UpdateKind::Bootloader {
            muted(ui, "The new firmware starts on trial. If it does not confirm itself, the board returns to the present one.");
        }
        let mut load = false;
        ui.horizontal_wrapped(|ui| {
            let r = text_field(ui, !self.ota.running, &mut self.ota.path, 2.0 * CONTROL_WIDTH, ".seds, .launchcore.img or .lcbundle");
            load |= r.lost_focus() && ui.input(|i| i.key_pressed(egui::Key::Enter));
            if ui.add_enabled(!self.ota.running, egui::Button::new("Choose…")).clicked()
                && let Some(p) = rfd::FileDialog::new().add_filter("firmware", &["seds", "img", "lcbundle", "h7fw"]).add_filter("all", &["*"]).pick_file()
            {
                self.ota.path = p.display().to_string();
                load = true;
            }
            let named = !self.ota.running && !self.ota.path.trim().is_empty();
            load |= ui.add_enabled(named, egui::Button::new("Read file")).on_hover_text("Read the file again after a new build").clicked();
        });
        if load {
            self.load_ota_file();
        }
        match &self.ota.load_msg {
            Ok(m) if !m.is_empty() => muted(ui, m),
            Err(e) => note(ui, Tone::Danger, e),
            _ => {}
        }
        let board = self.status.as_ref().map(|(s, _)| (s.bootloader_version, s.flag(status_flags::TWO_BOOTLOADERS)));
        let mut skipped = None;
        if let (Some(source), Some((version, first_stage))) = (&self.ota.source, board) {
            if self.ota.auto && !self.ota.running {
                self.ota.kind = source.kind_for(version, first_stage);
            }
            skipped = source.bootloader_skipped(version, first_stage);
        }
        let offers = |kind| self.ota.source.as_ref().is_some_and(|s| s.offers(kind));
        let kinds = [(UpdateKind::Application, "Firmware"), (UpdateKind::Bootloader, "Bootloader"), (UpdateKind::Combined, "Both")]
            .map(|(kind, text)| (offers(kind), kind, text));
        let allowed = offers(self.ota.kind);
        form_row(ui, "Install", "", |ui| {
            ui.horizontal_wrapped(|ui| {
                for (can, kind, text) in kinds {
                    let before = self.ota.kind;
                    ui.add_enabled_ui(can && !self.ota.running, |ui| chip(ui, &mut self.ota.kind, kind, text));
                    self.ota.auto &= self.ota.kind == before;
                }
            });
        });
        if let Some(why) = &skipped {
            muted(ui, format!("Firmware only: {why}."));
        } else if self.ota.kind != UpdateKind::Application {
            if board.is_some_and(|(_, first_stage)| !first_stage) {
                note(
                    ui,
                    Tone::Warn,
                    "The bootloader is rewritten at the next reset. If power fails during that, only an ST-Link can bring the board back.",
                );
            } else {
                muted(ui, "The new bootloader also starts on trial. The present one stays on the board as the way back.");
            }
        }
        form_row(ui, "Bytes per message", "a multiple of 32", |ui| {
            number(ui, egui::DragValue::new(&mut self.ota.chunk).range(32..=MAX_CHUNK).speed(32.0).suffix(" B"));
        });
        self.ota.chunk -= self.ota.chunk % 32;
        form_row(ui, "Retries", "for each message", |ui| {
            number(ui, egui::DragValue::new(&mut self.ota.retries).range(0..=50));
        });
        ui.horizontal_wrapped(|ui| {
            if primary(ui, !self.ota.running && allowed && self.connected, "Update the board").clicked()
                && let Some(src) = self.ota.source.clone()
            {
                self.ota.log.clear();
                self.ota.result = None;
                self.ota.acked = 0;
                self.ota.total = 0;
                let cfg = OtaConfig { chunk_size: self.ota.chunk, max_retries: self.ota.retries, ..OtaConfig::default() };
                self.worker.send(Command::StartOta { source: Box::new(src), kind: self.ota.kind, cfg });
            }
            if self.ota.running && danger(ui, true, "Cancel").clicked() {
                self.worker.send(Command::CancelOta);
            }
            if !self.connected {
                muted(ui, "Connect to the board first.");
            }
        });
        if self.ota.total > 0 {
            ui.add(egui::ProgressBar::new(self.ota_fraction()).show_percentage().fill(colour(CURVE)));
            muted(
                ui,
                format!(
                    "{} of {}, {:.1} KiB/s, {} retries",
                    display::bytes(self.ota.acked as u64),
                    display::bytes(self.ota.total as u64),
                    self.ota.rate / 1024.0,
                    self.ota.retries_seen
                ),
            );
        }
        match &self.ota.result {
            Some(Ok(_)) => note(ui, Tone::Ok, &sentence(&self.ota.state)),
            Some(Err(_)) => note(ui, Tone::Danger, &sentence(&self.ota.state)),
            None if self.ota.total > 0 => muted(ui, sentence(&self.ota.state)),
            None => {}
        }
    }

    fn console_page(&mut self, ui: &mut egui::Ui) {
        let (board, info) = (self.console_board, self.console_info);
        let shown = |(kind, _): &&(LineKind, String)| match kind {
            LineKind::Board => board,
            LineKind::Info => info,
            LineKind::Error => true,
        };
        ui.horizontal_wrapped(|ui| {
            toggle(ui, &mut self.console_board, "Board", ACCENT);
            toggle(ui, &mut self.console_info, "This computer", ACCENT);
            ui.separator();
            if ui.button("Clear").clicked() {
                self.console.clear();
            }
            if ui.button("Copy").clicked() {
                ui.ctx().copy_text(self.console.iter().filter(shown).map(|(_, l)| l.as_str()).collect::<Vec<_>>().join("\n"));
            }
        });
        let lines: Vec<_> = self.console.iter().filter(shown).collect();
        card(ui, |ui| {
            let height = ui.text_style_height(&egui::TextStyle::Monospace);
            ui.spacing_mut().item_spacing.y = 4.0;
            egui::ScrollArea::both()
                .stick_to_bottom(true)
                .auto_shrink([false, false])
                .max_height((ui.available_height() - 2.0 * PADDING).max(120.0))
                .show_rows(ui, height, lines.len(), |ui, rows| {
                    for (kind, line) in &lines[rows] {
                        let ink = match kind {
                            LineKind::Board => colour(TEXT),
                            LineKind::Info => colour(MUTED),
                            LineKind::Error => Tone::Danger.text(),
                        };
                        ui.add(egui::Label::new(RichText::new(line).monospace().color(ink)).extend());
                    }
                });
        });
    }

    fn load_ota_file(&mut self) {
        let path = PathBuf::from(self.ota.path.trim());
        match FirmwareSource::load(&path) {
            Ok(src) => {
                self.ota.kind = src.default_kind();
                self.ota.auto = true;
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

/// The first letter in upper case.
fn sentence(text: &str) -> String {
    let mut c = text.chars();
    c.next().map_or_else(String::new, |first| first.to_uppercase().chain(c).collect())
}

fn number(ui: &mut egui::Ui, value: egui::DragValue<'_>) {
    ui.add_sized([CONTROL_WIDTH, BUTTON_MIN_HEIGHT], value);
}

/// A row that is lower than the buttons of a form.
fn low_row(ui: &mut egui::Ui, add: impl FnOnce(&mut egui::Ui)) {
    ui.scope(|ui| {
        ui.spacing_mut().interact_size.y = 24.0;
        ui.spacing_mut().button_padding.y = 3.0;
        ui.horizontal(add);
    });
}

/// Shows 0 as what it means. Typing 0 sets it.
fn zero_as<'a>(value: egui::DragValue<'a>, word: &'a str, unit: &'a str) -> egui::DragValue<'a> {
    value
        .custom_formatter(move |v, _| if v == 0.0 { word.into() } else { format!("{v:.0}{unit}") })
        .custom_parser(move |text| if text == word { Some(0.0) } else { text.trim_end_matches(unit).trim().parse().ok() })
}

fn details<K: AsRef<str>>(ui: &mut egui::Ui, rows: Vec<(K, String)>) {
    ui.spacing_mut().interact_size.y = 24.0;
    for (k, v) in rows {
        form_row(ui, k.as_ref(), "", |ui| {
            ui.add(egui::Label::new(v).wrap());
        });
    }
}

/// Which channels a chart shows; the colours are its legend.
fn channel_toggles(ui: &mut egui::Ui, enabled: &mut [bool; 4]) {
    ui.horizontal_wrapped(|ui| {
        for (ch, on) in enabled.iter_mut().enumerate() {
            toggle(ui, on, CHANNEL_NAMES[ch], CHANNELS[ch]);
        }
    });
}

fn led_color(i: usize) -> Color32 {
    match i % 3 {
        0 => Color32::from_rgb(0xff, 0x40, 0x40),
        1 => Color32::from_rgb(0x40, 0xff, 0x40),
        _ => Color32::from_rgb(0x50, 0x80, 0xff),
    }
}

fn led(ui: &mut egui::Ui, i: usize, on: &mut bool, sense: egui::Sense) {
    let name = format!("{}, LED{}", LED_GROUPS[i / 3], i + 1);
    if lamp(ui, *on, led_color(i), &name, sense).clicked() {
        *on = !*on;
    }
}

/// The nine LEDs under the names of their three packages.
fn led_groups(ui: &mut egui::Ui, leds: &mut [bool; LED_COUNT], sense: egui::Sense) {
    ui.horizontal_wrapped(|ui| {
        for (g, three) in leds.chunks_mut(3).enumerate() {
            ui.vertical(|ui| {
                ui.spacing_mut().item_spacing.y = 4.0;
                section_label(ui, LED_GROUPS[g]);
                ui.horizontal(|ui| {
                    for (k, on) in three.iter_mut().enumerate() {
                        led(ui, g * 3 + k, on, sense);
                    }
                });
            });
            ui.add_space(GAP);
        }
    });
}

fn led_row(ui: &mut egui::Ui, leds: &mut [bool; LED_COUNT], sense: egui::Sense) {
    for (i, on) in leds.iter_mut().enumerate() {
        led(ui, i, on, sense);
        if i % 3 == 2 {
            ui.add_space(GAP);
        }
    }
}

impl eframe::App for App {
    fn ui(&mut self, ui: &mut egui::Ui, _frame: &mut eframe::Frame) {
        self.handle_events();
        self.layout(ui);
        ui.ctx().request_repaint_after(Duration::from_millis(250));
    }
}

pub fn run(port: Option<String>, encrypt: bool, key_file: Option<PathBuf>) -> anyhow::Result<()> {
    let options = eframe::NativeOptions {
        viewport: egui::ViewportBuilder::default()
            .with_inner_size([1280.0, 860.0])
            .with_min_inner_size([420.0, 420.0])
            .with_title("H7 Prototype"),
        ..Default::default()
    };
    eframe::run_native(
        "H7 Prototype",
        options,
        Box::new(move |cc| {
            set_look(&cc.egui_ctx);
            let ctx = cc.egui_ctx.clone();
            let worker = worker::spawn(worker::serial_opener(), Box::new(move || ctx.request_repaint()));
            Ok(Box::new(App::new(worker, port, encrypt, key_file)))
        }),
    )
    .map_err(|e| anyhow::anyhow!("GUI error: {e}"))
}

#[cfg(test)]
impl App {
    /// As if a board had been sending for a while.
    fn fill_in(&mut self) {
        let ok = status_flags::HYPERRAM_OK | status_flags::HYPERFLASH_OK | status_flags::USB_HOST_CONNECTED;
        (self.connected, self.wanted, self.board_seen) = (true, true, true);
        self.on_packet(BoardPacket::Config(H7Config::default()));
        self.on_packet(BoardPacket::Sensors(H7Sensors {
            step: 0,
            flags: sensor_flags::DTS_OK | sensor_flags::ADC_OK | sensor_flags::VREF_OK,
            awake_percent: 100,
            dts_c: Some(41.0),
            adc_c: Some(39.5),
            max_c: Some(43.0),
            vref_mv: 3001,
            cpu_hz: 520_000_000,
            hot_c: Some(90.0),
            limit_c: Some(100.0),
            critical_c: Some(115.0),
        }));
        self.on_packet(BoardPacket::Status(H7Status {
            active_slot: 0,
            flags: ok,
            capture_state: 1,
            uptime_ms: 754_321,
            app_version: 0x0100_0000,
            bootloader_version: 3,
            slot_a_version: 0x0100_0000,
            slot_b_version: 0x0100_0000,
            ext_heap_free_bytes: 30 << 20,
            rtos_pool_free_bytes: 90 << 10,
            mcu_temp_c: 41.3,
            vref_v: 3.297,
            usb_rx_frames: 812,
            usb_tx_frames: 40_312,
            usb_rx_errors: 0,
            reset_reason: 0x00FA_0000,
            sd_free_kib: 0,
            flash_mhz: 100,
            ram_mhz: 100,
            sd_mhz: 0,
            cpu_5mhz: 104,
        }));
        for i in 0..3000 {
            let t = i as f64 / 100.0;
            let wave = |ch: usize| (t * (1.0 + ch as f64 * 0.4)).sin() * 0.8 + ch as f64 * 0.5;
            for ch in 0..4 {
                self.live.push(ch, t, wave(ch));
                self.cap_series.push(ch, t / 10.0, wave(ch));
            }
            self.live_last = Some(std::array::from_fn(|ch| wave(ch) as f32));
        }
        self.on_packet(BoardPacket::CaptureStatus(CaptureStatus {
            state: 1,
            capture_id: 7,
            sample_rate_hz: 10_000,
            frames_captured: 30_000,
            ring_used_kib: 512,
            ring_size_kib: 16_384,
            elapsed_ms: 3000,
            ..Default::default()
        }));
        self.on_packet(BoardPacket::LedState(LedState { brightness: Some(60), mode: 2, led_bits: 0b001_010_100, loops_done: 12, ..Default::default() }));
        let mut dac = DacStatus::default();
        dac.channels[0] = DacChannelStatus { waveform: 2, running: 1, table_len: 256, amplitude_v: 1.0, offset_v: 1.5, actual_frequency_hz: 1000.0, duty: 0.5 };
        self.on_packet(BoardPacket::DacStatus(dac));
        self.log(LineKind::Board, "[H7] telemetry up".into());
        self.log(LineKind::Info, "sent read settings".into());
        self.log(LineKind::Error, "H7_STATUS: wrong length".into());
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn app() -> App {
        // Never a real port, also with a board plugged in.
        let opener: worker::Opener = Box::new(|_| anyhow::bail!("no port in tests"));
        App::new(worker::spawn(opener, Box::new(|| {})), None, false, None)
    }

    /// Every page draws, empty and with data, in a wide and a narrow window.
    #[test]
    fn all_pages_draw() {
        let mut app = app();
        let ctx = egui::Context::default();
        set_look(&ctx);
        let draw = |app: &mut App| {
            for width in [420.0, 1280.0] {
                for tab in TABS {
                    app.tab = tab;
                    let screen_rect = Some(egui::Rect::from_min_size(egui::Pos2::ZERO, vec2(width, 800.0)));
                    ctx.run_ui(egui::RawInput { screen_rect, ..Default::default() }, |ui| app.layout(ui)).textures_delta.clear();
                }
            }
        };
        draw(&mut app);
        app.fill_in();
        app.encrypt = true;
        app.config_edit.gain[1] = 2.0;
        app.config_edit.sd_chunk_kib = 17;
        app.dac[0].waveform = Waveform::Square;
        app.ota.kind = UpdateKind::Bootloader;
        app.on_ota(OtaUiEvent::Progress { acked: 1000, total: 4000, retries: 1, bytes_per_sec: 5000.0 });
        app.on_ota(OtaUiEvent::Failed("test".into()));
        draw(&mut app);
    }

    /// The LEDs page shows everything at once in the window's starting size.
    #[test]
    fn the_led_page_needs_no_scrolling() {
        let mut app = app();
        app.fill_in();
        app.tab = Tab::Leds;
        let ctx = egui::Context::default();
        set_look(&ctx);
        let mut hidden = |steps: usize, size: egui::Vec2| {
            app.seq = vec![SeqStep { leds: [true; LED_COUNT], duration_ms: 65_535 }; steps];
            for _ in 0..3 {
                let screen_rect = Some(egui::Rect::from_min_size(egui::Pos2::ZERO, size));
                ctx.run_ui(egui::RawInput { screen_rect, ..Default::default() }, |ui| app.layout(ui)).textures_delta.clear();
            }
            (app.hidden_height, app.step_width)
        };
        for steps in [0, 3, 8, 14] {
            let (height, width) = hidden(steps, vec2(1280.0, 860.0));
            println!("{steps} steps: {height} below the edge, a step is {width} wide");
            assert!(height <= 0.0, "{steps} steps: {height} below the edge");
            assert!(width <= STEP_WIDTH, "a step is {width} wide");
        }
        println!("64: {:?}", hidden(64, vec2(1280.0, 860.0)));
        println!("64 on 1920x1080: {:?}", hidden(64, vec2(1920.0, 1080.0)));
    }

    #[test]
    fn a_new_configuration_keeps_unsaved_edits() {
        let mut app = app();
        let mut board = H7Config { live_rate_hz: 20, ..Default::default() };
        app.on_packet(BoardPacket::Config(board));
        assert_eq!(app.config_edit, board);
        board.live_rate_hz = 30;
        app.on_packet(BoardPacket::Config(board));
        assert_eq!(app.config_edit, board);
        app.config_edit.live_rate_hz = 40;
        board.live_rate_hz = 50;
        app.on_packet(BoardPacket::Config(board));
        assert_eq!((app.config_edit.live_rate_hz, app.board_config.unwrap().live_rate_hz), (40, 50));
    }

    #[test]
    fn a_dismissed_error_stays_away_until_the_next_connect() {
        let mut app = app();
        app.log(LineKind::Error, "bad key".into());
        app.dismissed = app.problem.take();
        app.log(LineKind::Error, "bad key".into());
        assert_eq!(app.problem, None);
        app.log(LineKind::Error, "other".into());
        assert_eq!(app.problem.as_deref(), Some("other"));
        app.connect();
        app.log(LineKind::Error, "bad key".into());
        assert_eq!(app.problem.as_deref(), Some("bad key"));
    }
}
