//! Payload codecs for every H7 data type (docs/protocol.md sections 2 and 3).
//!
//! All layouts are little-endian and packed; every structured payload starts
//! with a `version` byte (currently 1). Decoders reject an unknown version or a
//! wrong length.

use std::fmt;

pub const PAYLOAD_VERSION: u8 = 1;

#[derive(Debug, Clone, PartialEq, Eq)]
pub enum CodecError {
    Length { what: &'static str, expected: String, got: usize },
    Version { what: &'static str, got: u8 },
    Invalid(String),
}

impl fmt::Display for CodecError {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        match self {
            CodecError::Length { what, expected, got } => {
                write!(f, "{what}: length {got}, expected {expected}")
            }
            CodecError::Version { what, got } => write!(f, "{what}: unsupported version {got}"),
            CodecError::Invalid(s) => write!(f, "{s}"),
        }
    }
}
impl std::error::Error for CodecError {}

pub type CodecResult<T> = Result<T, CodecError>;

// ---------------------------------------------------------------------------
// Little-endian helpers
// ---------------------------------------------------------------------------

struct Rd<'a>(&'a [u8], usize);
impl<'a> Rd<'a> {
    fn new(b: &'a [u8]) -> Self {
        Rd(b, 0)
    }
    fn u8(&mut self) -> u8 {
        let v = self.0[self.1];
        self.1 += 1;
        v
    }
    fn u16(&mut self) -> u16 {
        let v = u16::from_le_bytes([self.0[self.1], self.0[self.1 + 1]]);
        self.1 += 2;
        v
    }
    fn u32(&mut self) -> u32 {
        let v = u32::from_le_bytes(self.0[self.1..self.1 + 4].try_into().unwrap());
        self.1 += 4;
        v
    }
    fn f32(&mut self) -> f32 {
        f32::from_bits(self.u32())
    }
    fn i16(&mut self) -> i16 {
        self.u16() as i16
    }
    fn skip(&mut self, n: usize) {
        self.1 += n;
    }
}

#[derive(Default)]
struct Wr(Vec<u8>);
impl Wr {
    fn u8(&mut self, v: u8) -> &mut Self {
        self.0.push(v);
        self
    }
    fn u16(&mut self, v: u16) -> &mut Self {
        self.0.extend_from_slice(&v.to_le_bytes());
        self
    }
    fn u32(&mut self, v: u32) -> &mut Self {
        self.0.extend_from_slice(&v.to_le_bytes());
        self
    }
    fn f32(&mut self, v: f32) -> &mut Self {
        self.u32(v.to_bits())
    }
    fn zeros(&mut self, n: usize) -> &mut Self {
        self.0.resize(self.0.len() + n, 0);
        self
    }
    fn bytes(&mut self, b: &[u8]) -> &mut Self {
        self.0.extend_from_slice(b);
        self
    }
    fn done(self) -> Vec<u8> {
        self.0
    }
}

fn check(what: &'static str, b: &[u8], len: usize) -> CodecResult<()> {
    if b.len() != len {
        return Err(CodecError::Length { what, expected: len.to_string(), got: b.len() });
    }
    if b[0] != PAYLOAD_VERSION {
        return Err(CodecError::Version { what, got: b[0] });
    }
    Ok(())
}

/// Format a packed `major<<24 | minor<<16 | patch<<8 | build` version.
pub fn format_packed_version(v: u32) -> String {
    format!("{}.{}.{}.{}", v >> 24, (v >> 16) & 0xFF, (v >> 8) & 0xFF, v & 0xFF)
}

pub fn pack_version(major: u32, minor: u32, patch: u32, build: u32) -> u32 {
    ((major & 0xFF) << 24) | ((minor & 0xFF) << 16) | ((patch & 0xFF) << 8) | (build & 0xFF)
}

pub fn slot_name(slot: u8) -> &'static str {
    match slot {
        0 => "A",
        1 => "B",
        255 => "unknown",
        _ => "invalid",
    }
}

// ---------------------------------------------------------------------------
// H7_STATUS
// ---------------------------------------------------------------------------

pub mod status_flags {
    pub const BOOT_PENDING_CONFIRM: u8 = 1 << 0;
    pub const SD_PRESENT: u8 = 1 << 1;
    pub const SD_MOUNTED: u8 = 1 << 2;
    pub const USB_HOST_CONNECTED: u8 = 1 << 3;
    pub const ENCRYPTION_ON: u8 = 1 << 4;
    pub const HYPERRAM_OK: u8 = 1 << 5;
    pub const HYPERFLASH_OK: u8 = 1 << 6;
    /// A first stage and two bootloader copies (bootloader 5 and newer).
    pub const TWO_BOOTLOADERS: u8 = 1 << 7;
    pub const NAMES: [(u8, &str); 8] = [
        (BOOT_PENDING_CONFIRM, "boot pending confirm"),
        (SD_PRESENT, "SD present"),
        (SD_MOUNTED, "SD mounted"),
        (USB_HOST_CONNECTED, "USB host connected"),
        (ENCRYPTION_ON, "SEDSnet encryption"),
        (HYPERRAM_OK, "HyperRAM OK"),
        (HYPERFLASH_OK, "HyperFlash OK"),
        (TWO_BOOTLOADERS, "two bootloader copies"),
    ];
}

/// H7_SENSORS flag bits (docs/protocol.md).
pub mod sensor_flags {
    pub const DTS_OK: u8 = 0x01;
    pub const ADC_OK: u8 = 0x02;
    pub const HOT: u8 = 0x04;
    pub const AT_LIMIT: u8 = 0x08;
    pub const AFTER_THERMAL_SHUTDOWN: u8 = 0x10;
    pub const VREF_OK: u8 = 0x20;
}

/// i16 tenths of a degree; -32768 = not readable.
fn tenths_c(v: i16) -> Option<f32> {
    if v == i16::MIN { None } else { Some(v as f32 / 10.0) }
}

fn to_tenths(c: Option<f32>) -> i16 {
    c.map_or(i16::MIN, |c| (c * 10.0).round().clamp(-32767.0, 32767.0) as i16)
}

/// H7_SENSORS: temperatures and the thermal speed step.
#[derive(Debug, Clone, Copy, Default, PartialEq)]
pub struct H7Sensors {
    /// 0 = 520 MHz, 1 = 260 MHz, 2..4 = 260 MHz and asleep 25/50/75 %.
    pub step: u8,
    pub flags: u8,
    pub awake_percent: u8,
    pub dts_c: Option<f32>,
    pub adc_c: Option<f32>,
    pub max_c: Option<f32>,
    /// 0 = not measured.
    pub vref_mv: u16,
    pub cpu_hz: u32,
    pub hot_c: Option<f32>,
    pub limit_c: Option<f32>,
    pub critical_c: Option<f32>,
}

impl H7Sensors {
    pub const LEN: usize = 32;
    pub fn decode(b: &[u8]) -> CodecResult<Self> {
        check("H7_SENSORS", b, Self::LEN)?;
        let mut r = Rd::new(b);
        r.skip(1);
        Ok(Self {
            step: r.u8(),
            flags: r.u8(),
            awake_percent: r.u8(),
            dts_c: tenths_c(r.i16()),
            adc_c: tenths_c(r.i16()),
            max_c: tenths_c(r.i16()),
            vref_mv: r.u16(),
            cpu_hz: r.u32(),
            hot_c: tenths_c(r.i16()),
            limit_c: tenths_c(r.i16()),
            critical_c: tenths_c(r.i16()),
        })
    }
    pub fn encode(&self) -> Vec<u8> {
        let mut w = Wr::default();
        w.u8(PAYLOAD_VERSION).u8(self.step).u8(self.flags).u8(self.awake_percent);
        for c in [self.dts_c, self.adc_c, self.max_c] {
            w.u16(to_tenths(c) as u16);
        }
        w.u16(self.vref_mv).u32(self.cpu_hz);
        for c in [self.hot_c, self.limit_c, self.critical_c] {
            w.u16(to_tenths(c) as u16);
        }
        w.zeros(10);
        w.done()
    }
    pub fn flag(&self, bit: u8) -> bool {
        self.flags & bit != 0
    }
    /// The hotter of the two on-chip sensors.
    pub fn hottest_c(&self) -> Option<f32> {
        match (self.dts_c, self.adc_c) {
            (Some(a), Some(b)) => Some(a.max(b)),
            (a, b) => a.or(b),
        }
    }
}

#[derive(Debug, Clone, Copy, Default, PartialEq)]
pub struct H7Status {
    pub active_slot: u8,
    pub flags: u8,
    pub capture_state: u8,
    pub uptime_ms: u32,
    pub app_version: u32,
    pub bootloader_version: u32,
    pub slot_a_version: u32,
    pub slot_b_version: u32,
    pub ext_heap_free_bytes: u32,
    pub rtos_pool_free_bytes: u32,
    pub mcu_temp_c: f32,
    /// Measured VREF+ from VREFINT (V); NaN until the first reading.
    pub vref_v: f32,
    pub usb_rx_frames: u32,
    pub usb_tx_frames: u32,
    pub usb_rx_errors: u32,
    pub reset_reason: u32,
    pub sd_free_kib: u32,
    /// Bus clocks in MHz; 0 = not reported (older firmware) or, for the SD card, not mounted.
    pub flash_mhz: u8,
    pub ram_mhz: u8,
    pub sd_mhz: u8,
    /// CPU clock in units of 5 MHz.
    pub cpu_5mhz: u8,
}

impl H7Status {
    pub const LEN: usize = 64;
    pub fn decode(b: &[u8]) -> CodecResult<Self> {
        check("H7_STATUS", b, Self::LEN)?;
        let mut r = Rd::new(b);
        r.skip(1);
        Ok(Self {
            active_slot: r.u8(),
            flags: r.u8(),
            capture_state: r.u8(),
            uptime_ms: r.u32(),
            app_version: r.u32(),
            bootloader_version: r.u32(),
            slot_a_version: r.u32(),
            slot_b_version: r.u32(),
            ext_heap_free_bytes: r.u32(),
            rtos_pool_free_bytes: r.u32(),
            mcu_temp_c: r.f32(),
            vref_v: r.f32(),
            usb_rx_frames: r.u32(),
            usb_tx_frames: r.u32(),
            usb_rx_errors: r.u32(),
            reset_reason: r.u32(),
            sd_free_kib: r.u32(),
            flash_mhz: r.u8(),
            ram_mhz: r.u8(),
            sd_mhz: r.u8(),
            cpu_5mhz: r.u8(),
        })
    }
    pub fn encode(&self) -> Vec<u8> {
        let mut w = Wr::default();
        w.u8(PAYLOAD_VERSION).u8(self.active_slot).u8(self.flags).u8(self.capture_state);
        w.u32(self.uptime_ms).u32(self.app_version).u32(self.bootloader_version);
        w.u32(self.slot_a_version).u32(self.slot_b_version);
        w.u32(self.ext_heap_free_bytes).u32(self.rtos_pool_free_bytes);
        w.f32(self.mcu_temp_c).f32(self.vref_v);
        w.u32(self.usb_rx_frames).u32(self.usb_tx_frames).u32(self.usb_rx_errors);
        w.u32(self.reset_reason).u32(self.sd_free_kib);
        w.u8(self.flash_mhz).u8(self.ram_mhz).u8(self.sd_mhz).u8(self.cpu_5mhz);
        w.done()
    }
    pub fn flag(&self, bit: u8) -> bool {
        self.flags & bit != 0
    }
    pub fn flag_names(&self) -> Vec<&'static str> {
        status_flags::NAMES
            .iter()
            .filter(|(b, _)| self.flags & b != 0)
            .map(|(_, n)| *n)
            .collect()
    }
}

// ---------------------------------------------------------------------------
// H7_ADC_SAMPLES
// ---------------------------------------------------------------------------

pub fn decode_adc_samples(b: &[u8]) -> CodecResult<[f32; 4]> {
    if b.len() != 16 {
        return Err(CodecError::Length { what: "H7_ADC_SAMPLES", expected: "16".into(), got: b.len() });
    }
    let mut r = Rd::new(b);
    Ok([r.f32(), r.f32(), r.f32(), r.f32()])
}

pub fn encode_adc_samples(v: &[f32; 4]) -> Vec<u8> {
    let mut w = Wr::default();
    for x in v {
        w.f32(*x);
    }
    w.done()
}

/// ADC full-scale reference (REF3430).
pub const ADC_VREF: f32 = 3.0;

/// Convert a raw 16-bit code to calibrated volts.
pub fn code_to_volts(code: u16, gain: f32, offset: f32) -> f32 {
    (code as f32 / 65535.0 * ADC_VREF) * gain + offset
}

// ---------------------------------------------------------------------------
// H7_ADC_BLOCK
// ---------------------------------------------------------------------------

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct AdcBlock {
    pub channel_mask: u8,
    pub frame_count: u16,
    pub first_frame_index: u32,
    pub sample_rate_hz: u32,
    pub capture_id: u32,
    /// `frame_count * popcount(channel_mask)` codes, frame-interleaved.
    pub codes: Vec<u16>,
}

impl AdcBlock {
    pub const HEADER_LEN: usize = 16;
    pub const MAX_LEN: usize = 496;

    pub fn channels(&self) -> usize {
        (self.channel_mask & 0x0F).count_ones() as usize
    }

    /// Channel numbers (0-based) present in ascending order.
    pub fn channel_list(&self) -> Vec<usize> {
        (0..4).filter(|c| self.channel_mask & (1 << c) != 0).collect()
    }

    pub fn decode(b: &[u8]) -> CodecResult<Self> {
        if b.len() < Self::HEADER_LEN || b.len() > Self::MAX_LEN {
            return Err(CodecError::Length {
                what: "H7_ADC_BLOCK",
                expected: format!("{}..={}", Self::HEADER_LEN, Self::MAX_LEN),
                got: b.len(),
            });
        }
        if b[0] != PAYLOAD_VERSION {
            return Err(CodecError::Version { what: "H7_ADC_BLOCK", got: b[0] });
        }
        let mut r = Rd::new(b);
        r.skip(1);
        let channel_mask = r.u8();
        let frame_count = r.u16();
        let first_frame_index = r.u32();
        let sample_rate_hz = r.u32();
        let capture_id = r.u32();
        if channel_mask & 0xF0 != 0 || channel_mask == 0 {
            return Err(CodecError::Invalid(format!("H7_ADC_BLOCK: bad channel mask 0x{channel_mask:02x}")));
        }
        let n = frame_count as usize * channel_mask.count_ones() as usize;
        if b.len() != Self::HEADER_LEN + 2 * n {
            return Err(CodecError::Length {
                what: "H7_ADC_BLOCK",
                expected: (Self::HEADER_LEN + 2 * n).to_string(),
                got: b.len(),
            });
        }
        let codes = (0..n).map(|_| r.u16()).collect();
        Ok(Self { channel_mask, frame_count, first_frame_index, sample_rate_hz, capture_id, codes })
    }

    pub fn encode(&self) -> Vec<u8> {
        let mut w = Wr::default();
        w.u8(PAYLOAD_VERSION).u8(self.channel_mask).u16(self.frame_count);
        w.u32(self.first_frame_index).u32(self.sample_rate_hz).u32(self.capture_id);
        for c in &self.codes {
            w.u16(*c);
        }
        w.done()
    }

    /// Code for frame `f`, channel position `k` (index into `channel_list`).
    pub fn code(&self, f: usize, k: usize) -> u16 {
        self.codes[f * self.channels() + k]
    }
}

// ---------------------------------------------------------------------------
// H7_CAPTURE_STATUS
// ---------------------------------------------------------------------------

pub fn capture_state_name(s: u8) -> &'static str {
    match s {
        0 => "idle",
        1 => "running",
        2 => "stopping/flushing",
        3 => "error",
        _ => "unknown",
    }
}

pub mod capture_flags {
    pub const TO_SD: u8 = 1 << 0;
    pub const STREAM_TO_HOST: u8 = 1 << 1;
    /// H7_CAPTURE_COMMAND only.
    pub const USE_CONFIG_DEFAULTS: u8 = 1 << 7;
}

#[derive(Debug, Clone, Copy, Default, PartialEq, Eq)]
pub struct CaptureStatus {
    pub state: u8,
    pub channel_mask: u8,
    pub flags: u8,
    pub capture_id: u32,
    pub sample_rate_hz: u32,
    pub frames_captured: u32,
    pub frames_dropped: u32,
    pub ring_used_kib: u32,
    pub ring_size_kib: u32,
    pub sd_written_kib: u32,
    pub frames_streamed: u32,
    pub sd_errors: u32,
    pub file_index: u32,
    pub elapsed_ms: u32,
}

impl CaptureStatus {
    pub const LEN: usize = 48;
    pub fn decode(b: &[u8]) -> CodecResult<Self> {
        check("H7_CAPTURE_STATUS", b, Self::LEN)?;
        let mut r = Rd::new(b);
        r.skip(1);
        Ok(Self {
            state: r.u8(),
            channel_mask: r.u8(),
            flags: r.u8(),
            capture_id: r.u32(),
            sample_rate_hz: r.u32(),
            frames_captured: r.u32(),
            frames_dropped: r.u32(),
            ring_used_kib: r.u32(),
            ring_size_kib: r.u32(),
            sd_written_kib: r.u32(),
            frames_streamed: r.u32(),
            sd_errors: r.u32(),
            file_index: r.u32(),
            elapsed_ms: r.u32(),
        })
    }
    pub fn encode(&self) -> Vec<u8> {
        let mut w = Wr::default();
        w.u8(PAYLOAD_VERSION).u8(self.state).u8(self.channel_mask).u8(self.flags);
        for v in [
            self.capture_id,
            self.sample_rate_hz,
            self.frames_captured,
            self.frames_dropped,
            self.ring_used_kib,
            self.ring_size_kib,
            self.sd_written_kib,
            self.frames_streamed,
            self.sd_errors,
            self.file_index,
            self.elapsed_ms,
        ] {
            w.u32(v);
        }
        w.done()
    }
    pub fn file_name(&self) -> String {
        format!("CAP_{}_{}.BIN", self.capture_id, self.file_index)
    }
}

// ---------------------------------------------------------------------------
// H7_LED_STATE
// ---------------------------------------------------------------------------

pub fn led_mode_name(m: u8) -> &'static str {
    match m {
        0 => "static",
        1 => "sequence",
        2 => "pattern",
        _ => "unknown",
    }
}

#[derive(Debug, Clone, Copy, Default, PartialEq, Eq)]
pub struct LedState {
    pub mode: u8,
    pub pattern_id: u8,
    /// Percent; None from firmware that cannot dim.
    pub brightness: Option<u8>,
    pub led_bits: u16,
    pub step_index: u16,
    pub loops_done: u32,
}

impl LedState {
    pub const LEN: usize = 12;
    pub fn decode(b: &[u8]) -> CodecResult<Self> {
        check("H7_LED_STATE", b, Self::LEN)?;
        let mut r = Rd::new(b);
        r.skip(1);
        Ok(Self {
            mode: r.u8(),
            pattern_id: r.u8(),
            brightness: r.u8().checked_sub(1),
            led_bits: r.u16(),
            step_index: r.u16(),
            loops_done: r.u32(),
        })
    }
    pub fn encode(&self) -> Vec<u8> {
        let mut w = Wr::default();
        w.u8(PAYLOAD_VERSION).u8(self.mode).u8(self.pattern_id).u8(self.brightness.map_or(0, |p| p + 1));
        w.u16(self.led_bits).u16(self.step_index).u32(self.loops_done);
        w.done()
    }
}

// ---------------------------------------------------------------------------
// H7_DAC_STATUS / H7_DAC_COMMAND
// ---------------------------------------------------------------------------

#[derive(Debug, Clone, Copy, Default, PartialEq, Eq)]
#[repr(u8)]
pub enum Waveform {
    #[default]
    Off = 0,
    Dc = 1,
    Sine = 2,
    Square = 3,
    Triangle = 4,
    Sawtooth = 5,
}

impl Waveform {
    pub const ALL: [Waveform; 6] =
        [Waveform::Off, Waveform::Dc, Waveform::Sine, Waveform::Square, Waveform::Triangle, Waveform::Sawtooth];
    pub fn from_u8(v: u8) -> Option<Self> {
        Self::ALL.get(v as usize).copied()
    }
    pub fn name(self) -> &'static str {
        match self {
            Waveform::Off => "off",
            Waveform::Dc => "DC",
            Waveform::Sine => "sine",
            Waveform::Square => "square",
            Waveform::Triangle => "triangle",
            Waveform::Sawtooth => "sawtooth",
        }
    }
}

pub fn waveform_name(v: u8) -> &'static str {
    Waveform::from_u8(v).map(Waveform::name).unwrap_or("unknown")
}

#[derive(Debug, Clone, Copy, Default, PartialEq)]
pub struct DacChannelStatus {
    pub waveform: u8,
    pub running: u8,
    pub table_len: u16,
    pub amplitude_v: f32,
    pub offset_v: f32,
    pub actual_frequency_hz: f32,
    pub duty: f32,
}

#[derive(Debug, Clone, Copy, Default, PartialEq)]
pub struct DacStatus {
    pub channels: [DacChannelStatus; 2],
}

impl DacStatus {
    pub const LEN: usize = 48;
    pub fn decode(b: &[u8]) -> CodecResult<Self> {
        check("H7_DAC_STATUS", b, Self::LEN)?;
        let mut r = Rd::new(b);
        r.skip(4);
        let mut ch = [DacChannelStatus::default(); 2];
        for c in &mut ch {
            *c = DacChannelStatus {
                waveform: r.u8(),
                running: r.u8(),
                table_len: r.u16(),
                amplitude_v: r.f32(),
                offset_v: r.f32(),
                actual_frequency_hz: r.f32(),
                duty: r.f32(),
            };
        }
        Ok(Self { channels: ch })
    }
    pub fn encode(&self) -> Vec<u8> {
        let mut w = Wr::default();
        w.u8(PAYLOAD_VERSION).zeros(3);
        for c in &self.channels {
            w.u8(c.waveform).u8(c.running).u16(c.table_len);
            w.f32(c.amplitude_v).f32(c.offset_v).f32(c.actual_frequency_hz).f32(c.duty);
        }
        w.zeros(4);
        w.done()
    }
}

#[derive(Debug, Clone, Copy, PartialEq)]
pub struct DacCommand {
    /// 1 or 2.
    pub channel: u8,
    pub waveform: Waveform,
    pub amplitude_v: f32,
    pub offset_v: f32,
    pub frequency_hz: f32,
    pub duty: f32,
}

impl Default for DacCommand {
    fn default() -> Self {
        Self { channel: 1, waveform: Waveform::Off, amplitude_v: 1.0, offset_v: 1.5, frequency_hz: 1000.0, duty: 0.5 }
    }
}

impl DacCommand {
    pub const LEN: usize = 32;
    pub fn validate(&self) -> Result<(), String> {
        if self.channel != 1 && self.channel != 2 {
            return Err(format!("DAC channel must be 1 or 2 (got {})", self.channel));
        }
        for (n, v) in [
            ("amplitude", self.amplitude_v),
            ("offset", self.offset_v),
            ("frequency", self.frequency_hz),
            ("duty", self.duty),
        ] {
            if !v.is_finite() {
                return Err(format!("DAC {n} must be finite"));
            }
        }
        if !(0.0..=1.0).contains(&self.duty) {
            return Err("DAC duty must be within 0..1".into());
        }
        if self.frequency_hz < 0.0 {
            return Err("DAC frequency must be >= 0".into());
        }
        if self.amplitude_v < 0.0 {
            return Err("DAC amplitude (peak) must be >= 0".into());
        }
        Ok(())
    }
    pub fn encode(&self) -> Vec<u8> {
        let mut w = Wr::default();
        w.u8(PAYLOAD_VERSION).u8(self.channel).u8(self.waveform as u8).u8(0);
        w.f32(self.amplitude_v).f32(self.offset_v).f32(self.frequency_hz).f32(self.duty);
        w.zeros(12);
        w.done()
    }
    pub fn decode(b: &[u8]) -> CodecResult<Self> {
        check("H7_DAC_COMMAND", b, Self::LEN)?;
        let mut r = Rd::new(b);
        r.skip(1);
        let channel = r.u8();
        let wf = r.u8();
        r.skip(1);
        Ok(Self {
            channel,
            waveform: Waveform::from_u8(wf).ok_or_else(|| CodecError::Invalid(format!("bad waveform {wf}")))?,
            amplitude_v: r.f32(),
            offset_v: r.f32(),
            frequency_hz: r.f32(),
            duty: r.f32(),
        })
    }
}

// ---------------------------------------------------------------------------
// H7_CONFIG / H7_CONFIG_SET
// ---------------------------------------------------------------------------

pub mod config_flags {
    pub const LIVE_STREAM: u8 = 1 << 0;
    pub const CAPTURE_ON_BOOT: u8 = 1 << 1;
    pub const CAPTURE_TO_SD: u8 = 1 << 2;
    pub const CAPTURE_STREAM_TO_HOST: u8 = 1 << 3;
}

#[derive(Debug, Clone, Copy, PartialEq)]
pub struct H7Config {
    pub channel_mask: u8,
    pub flags: u8,
    pub reserved: u8,
    pub capture_rate_hz: u32,
    pub live_rate_hz: u32,
    pub gain: [f32; 4],
    pub offset_v: [f32; 4],
    pub status_period_ms: u32,
    pub sd_chunk_kib: u32,
    pub ring_kib: u32,
    pub reserved_tail: [u8; 8],
}

impl Default for H7Config {
    fn default() -> Self {
        Self {
            channel_mask: 0x0F,
            flags: config_flags::LIVE_STREAM,
            reserved: 0,
            capture_rate_hz: 10_000,
            live_rate_hz: 20,
            gain: [1.0; 4],
            offset_v: [0.0; 4],
            status_period_ms: 1000,
            sd_chunk_kib: 64,
            ring_kib: 16384,
            reserved_tail: [0; 8],
        }
    }
}

pub mod config_limits {
    pub const CAPTURE_RATE_HZ: (u32, u32) = (1, 200_000);
    pub const LIVE_RATE_HZ: (u32, u32) = (0, 200);
    pub const STATUS_PERIOD_MS: (u32, u32) = (100, 10_000);
    pub const SD_CHUNK_KIB: (u32, u32) = (16, 1024);
    pub const RING_KIB: (u32, u32) = (1024, 49_152);
}

impl H7Config {
    pub const LEN: usize = 64;

    pub fn decode(b: &[u8]) -> CodecResult<Self> {
        check("H7_CONFIG", b, Self::LEN)?;
        let mut r = Rd::new(b);
        r.skip(1);
        let channel_mask = r.u8();
        let flags = r.u8();
        let reserved = r.u8();
        let capture_rate_hz = r.u32();
        let live_rate_hz = r.u32();
        let gain = [r.f32(), r.f32(), r.f32(), r.f32()];
        let offset_v = [r.f32(), r.f32(), r.f32(), r.f32()];
        let status_period_ms = r.u32();
        let sd_chunk_kib = r.u32();
        let ring_kib = r.u32();
        let mut reserved_tail = [0u8; 8];
        reserved_tail.copy_from_slice(&b[56..64]);
        Ok(Self {
            channel_mask,
            flags,
            reserved,
            capture_rate_hz,
            live_rate_hz,
            gain,
            offset_v,
            status_period_ms,
            sd_chunk_kib,
            ring_kib,
            reserved_tail,
        })
    }

    pub fn encode(&self) -> Vec<u8> {
        let mut w = Wr::default();
        w.u8(PAYLOAD_VERSION).u8(self.channel_mask).u8(self.flags).u8(self.reserved);
        w.u32(self.capture_rate_hz).u32(self.live_rate_hz);
        for g in self.gain {
            w.f32(g);
        }
        for o in self.offset_v {
            w.f32(o);
        }
        w.u32(self.status_period_ms).u32(self.sd_chunk_kib).u32(self.ring_kib);
        w.bytes(&self.reserved_tail);
        w.done()
    }

    /// Validate every field against the ranges in docs/protocol.md.
    pub fn validate(&self) -> Result<(), Vec<String>> {
        use config_limits::*;
        let mut errs = Vec::new();
        let range = |errs: &mut Vec<String>, n: &str, v: u32, (lo, hi): (u32, u32)| {
            if v < lo || v > hi {
                errs.push(format!("{n} = {v} outside {lo}..={hi}"));
            }
        };
        if self.channel_mask & 0xF0 != 0 {
            errs.push(format!("channel_mask 0x{:02x} has bits above BUFFER4", self.channel_mask));
        }
        if self.channel_mask & 0x0F == 0 {
            errs.push("channel_mask must enable at least one channel".into());
        }
        if self.flags & 0xF0 != 0 {
            errs.push(format!("flags 0x{:02x} has undefined bits set", self.flags));
        }
        range(&mut errs, "capture_rate_hz", self.capture_rate_hz, CAPTURE_RATE_HZ);
        range(&mut errs, "live_rate_hz", self.live_rate_hz, LIVE_RATE_HZ);
        range(&mut errs, "status_period_ms", self.status_period_ms, STATUS_PERIOD_MS);
        range(&mut errs, "sd_chunk_kib", self.sd_chunk_kib, SD_CHUNK_KIB);
        if !self.sd_chunk_kib.is_power_of_two() {
            errs.push(format!("sd_chunk_kib = {} must be a power of two", self.sd_chunk_kib));
        }
        range(&mut errs, "ring_kib", self.ring_kib, RING_KIB);
        for i in 0..4 {
            if !self.gain[i].is_finite() {
                errs.push(format!("gain[{i}] must be finite"));
            }
            if !self.offset_v[i].is_finite() {
                errs.push(format!("offset_v[{i}] must be finite"));
            }
        }
        if errs.is_empty() { Ok(()) } else { Err(errs) }
    }
}

// ---------------------------------------------------------------------------
// H7_LED_COMMAND
// ---------------------------------------------------------------------------

pub const LED_COUNT: usize = 9;
pub const LED_MAX_STEPS: usize = 64;
pub const LED_ALL_MASK: u16 = (1 << LED_COUNT) - 1;

pub const LED_PATTERNS: [(u8, &str); 7] = [
    (0, "chase"),
    (1, "blink all"),
    (2, "RGB cycle"),
    (3, "heartbeat"),
    (4, "binary counter"),
    (5, "breathe"),
    (6, "unicorn vomit"),
];

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
#[repr(u8)]
pub enum LedOp {
    Set = 0,
    PlaySequence = 1,
    PlayPattern = 2,
    Stop = 3,
    Brightness = 4,
    Colour = 5,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq, Default, serde::Serialize, serde::Deserialize)]
pub struct LedStep {
    pub led_bits: u16,
    pub duration_ms: u16,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct LedCommand {
    pub op: LedOp,
    pub mask: u16,
    pub values: u16,
    pub pattern_id: u8,
    pub repeat: u8,
    pub period_ms: u16,
    pub steps: Vec<LedStep>,
}

impl LedCommand {
    pub const HEADER_LEN: usize = 12;

    pub fn set(mask: u16, values: u16) -> Self {
        Self { op: LedOp::Set, mask, values, pattern_id: 0, repeat: 0, period_ms: 0, steps: vec![] }
    }
    pub fn pattern(pattern_id: u8, period_ms: u16, repeat: u8) -> Self {
        Self { op: LedOp::PlayPattern, mask: 0, values: 0, pattern_id, repeat, period_ms, steps: vec![] }
    }
    pub fn sequence(steps: Vec<LedStep>, repeat: u8) -> Self {
        Self { op: LedOp::PlaySequence, mask: 0, values: 0, pattern_id: 0, repeat, period_ms: 0, steps }
    }
    pub fn stop() -> Self {
        Self { op: LedOp::Stop, mask: 0, values: 0, pattern_id: 0, repeat: 0, period_ms: 0, steps: vec![] }
    }
    /// One colour for the RGB LEDs in `mask`.
    pub fn colour(mask: u16, [r, g, b]: [u8; 3]) -> Self {
        Self { op: LedOp::Colour, mask, values: u16::from_le_bytes([r, g]), pattern_id: b, ..Self::stop() }
    }
    /// 0 to 100 percent, for everything the LEDs show.
    pub fn brightness(percent: u8) -> Self {
        Self { op: LedOp::Brightness, values: percent.min(100).into(), ..Self::stop() }
    }

    pub fn encode(&self) -> Result<Vec<u8>, String> {
        if self.steps.len() > LED_MAX_STEPS {
            return Err(format!("LED sequence has {} steps; max {LED_MAX_STEPS}", self.steps.len()));
        }
        if self.op == LedOp::PlaySequence && self.steps.is_empty() {
            return Err("LED sequence is empty".into());
        }
        if self.op == LedOp::PlayPattern && self.pattern_id as usize >= LED_PATTERNS.len() {
            return Err(format!("unknown LED pattern {}", self.pattern_id));
        }
        let mut w = Wr::default();
        w.u8(PAYLOAD_VERSION).u8(self.op as u8).u16(self.mask).u16(self.values);
        w.u8(self.pattern_id).u8(self.repeat).u16(self.steps.len() as u16).u16(self.period_ms);
        for s in &self.steps {
            w.u16(s.led_bits).u16(s.duration_ms);
        }
        Ok(w.done())
    }

    pub fn decode(b: &[u8]) -> CodecResult<Self> {
        if b.len() < Self::HEADER_LEN {
            return Err(CodecError::Length { what: "H7_LED_COMMAND", expected: ">=12".into(), got: b.len() });
        }
        if b[0] != PAYLOAD_VERSION {
            return Err(CodecError::Version { what: "H7_LED_COMMAND", got: b[0] });
        }
        let mut r = Rd::new(b);
        r.skip(1);
        let op = match r.u8() {
            0 => LedOp::Set,
            1 => LedOp::PlaySequence,
            2 => LedOp::PlayPattern,
            3 => LedOp::Stop,
            4 => LedOp::Brightness,
            5 => LedOp::Colour,
            o => return Err(CodecError::Invalid(format!("bad LED op {o}"))),
        };
        let mask = r.u16();
        let values = r.u16();
        let pattern_id = r.u8();
        let repeat = r.u8();
        let count = r.u16() as usize;
        let period_ms = r.u16();
        if count > LED_MAX_STEPS || b.len() != Self::HEADER_LEN + 4 * count {
            return Err(CodecError::Length {
                what: "H7_LED_COMMAND",
                expected: (Self::HEADER_LEN + 4 * count).to_string(),
                got: b.len(),
            });
        }
        let steps = (0..count).map(|_| LedStep { led_bits: r.u16(), duration_ms: r.u16() }).collect();
        Ok(Self { op, mask, values, pattern_id, repeat, period_ms, steps })
    }
}

// ---------------------------------------------------------------------------
// H7_CAPTURE_COMMAND
// ---------------------------------------------------------------------------

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
#[repr(u8)]
pub enum CaptureOp {
    Start = 1,
    Stop = 2,
    ReportStatus = 3,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct CaptureCommand {
    pub op: CaptureOp,
    pub channel_mask: u8,
    pub flags: u8,
    pub sample_rate_hz: u32,
    pub duration_ms: u32,
    pub stream_decimation: u32,
    pub label: String,
}

impl CaptureCommand {
    pub const LEN: usize = 32;
    pub const LABEL_LEN: usize = 16;

    pub fn simple(op: CaptureOp) -> Self {
        Self {
            op,
            channel_mask: 0,
            flags: 0,
            sample_rate_hz: 0,
            duration_ms: 0,
            stream_decimation: 1,
            label: String::new(),
        }
    }

    pub fn validate(&self) -> Result<(), String> {
        if self.channel_mask & 0xF0 != 0 {
            return Err(format!("channel mask 0x{:02x} has bits above BUFFER4", self.channel_mask));
        }
        if self.flags & 0x7C != 0 {
            return Err(format!("capture flags 0x{:02x} have undefined bits", self.flags));
        }
        if self.sample_rate_hz > config_limits::CAPTURE_RATE_HZ.1 {
            return Err(format!("sample rate {} exceeds {}", self.sample_rate_hz, config_limits::CAPTURE_RATE_HZ.1));
        }
        if self.op == CaptureOp::Start && self.stream_decimation == 0 {
            return Err("stream decimation must be >= 1".into());
        }
        if !self.label.is_ascii() {
            return Err("label must be ASCII".into());
        }
        if self.label.len() > Self::LABEL_LEN {
            return Err(format!("label longer than {} bytes", Self::LABEL_LEN));
        }
        Ok(())
    }

    pub fn encode(&self) -> Vec<u8> {
        let mut w = Wr::default();
        w.u8(PAYLOAD_VERSION).u8(self.op as u8).u8(self.channel_mask).u8(self.flags);
        w.u32(self.sample_rate_hz).u32(self.duration_ms).u32(self.stream_decimation);
        let mut label = [0u8; Self::LABEL_LEN];
        let src = self.label.as_bytes();
        let n = src.len().min(Self::LABEL_LEN);
        label[..n].copy_from_slice(&src[..n]);
        w.bytes(&label);
        w.done()
    }

    pub fn decode(b: &[u8]) -> CodecResult<Self> {
        check("H7_CAPTURE_COMMAND", b, Self::LEN)?;
        let mut r = Rd::new(b);
        r.skip(1);
        let op = match r.u8() {
            1 => CaptureOp::Start,
            2 => CaptureOp::Stop,
            3 => CaptureOp::ReportStatus,
            o => return Err(CodecError::Invalid(format!("bad capture op {o}"))),
        };
        let channel_mask = r.u8();
        let flags = r.u8();
        let sample_rate_hz = r.u32();
        let duration_ms = r.u32();
        let stream_decimation = r.u32();
        let label_bytes = &b[16..32];
        let end = label_bytes.iter().position(|&c| c == 0).unwrap_or(16);
        Ok(Self {
            op,
            channel_mask,
            flags,
            sample_rate_hz,
            duration_ms,
            stream_decimation,
            label: String::from_utf8_lossy(&label_bytes[..end]).into_owned(),
        })
    }
}

// ---------------------------------------------------------------------------
// H7_SYSTEM_COMMAND
// ---------------------------------------------------------------------------

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
#[repr(u8)]
pub enum SystemOp {
    Reboot = 1,
    RebootToRecovery = 2,
    SendStatus = 3,
    SendConfig = 4,
    RestoreDefaults = 5,
    RemountSd = 6,
    ConfirmImage = 7,
}

impl SystemOp {
    pub fn from_u8(v: u8) -> Option<Self> {
        use SystemOp::*;
        [Reboot, RebootToRecovery, SendStatus, SendConfig, RestoreDefaults, RemountSd, ConfirmImage]
            .into_iter()
            .find(|o| *o as u8 == v)
    }
}

pub const SYSTEM_COMMAND_LEN: usize = 16;

pub fn encode_system_command(op: SystemOp) -> Vec<u8> {
    let mut b = vec![0u8; SYSTEM_COMMAND_LEN];
    b[0] = PAYLOAD_VERSION;
    b[1] = op as u8;
    b
}

pub fn decode_system_command(b: &[u8]) -> CodecResult<SystemOp> {
    check("H7_SYSTEM_COMMAND", b, SYSTEM_COMMAND_LEN)?;
    SystemOp::from_u8(b[1]).ok_or_else(|| CodecError::Invalid(format!("bad system op {}", b[1])))
}

#[cfg(test)]
mod tests {
    use super::*;

    fn le32(b: &[u8], off: usize) -> u32 {
        u32::from_le_bytes(b[off..off + 4].try_into().unwrap())
    }

    #[test]
    fn status_layout() {
        let mut b = vec![0u8; 64];
        b[0] = 1;
        b[1] = 1;
        b[2] = 0b0110_0110;
        b[3] = 2;
        b[4..8].copy_from_slice(&123_456u32.to_le_bytes());
        b[8..12].copy_from_slice(&pack_version(1, 2, 3, 4).to_le_bytes());
        b[12..16].copy_from_slice(&7u32.to_le_bytes());
        b[16..20].copy_from_slice(&0x0102_0304u32.to_le_bytes());
        b[20..24].copy_from_slice(&0x0506_0708u32.to_le_bytes());
        b[24..28].copy_from_slice(&1_000_000u32.to_le_bytes());
        b[28..32].copy_from_slice(&2_000u32.to_le_bytes());
        b[32..36].copy_from_slice(&36.5f32.to_le_bytes());
        b[36..40].copy_from_slice(&3.3f32.to_le_bytes());
        b[40..44].copy_from_slice(&10u32.to_le_bytes());
        b[44..48].copy_from_slice(&11u32.to_le_bytes());
        b[48..52].copy_from_slice(&12u32.to_le_bytes());
        b[52..56].copy_from_slice(&0x0C00_0000u32.to_le_bytes());
        b[56..60].copy_from_slice(&999u32.to_le_bytes());
        b[60..64].copy_from_slice(&[100, 99, 50, 104]);
        let s = H7Status::decode(&b).unwrap();
        assert_eq!(s.active_slot, 1);
        assert_eq!(s.capture_state, 2);
        assert_eq!(s.uptime_ms, 123_456);
        assert_eq!(format_packed_version(s.app_version), "1.2.3.4");
        assert_eq!(s.bootloader_version, 7);
        assert_eq!(s.slot_a_version, 0x0102_0304);
        assert_eq!(s.slot_b_version, 0x0506_0708);
        assert_eq!(s.ext_heap_free_bytes, 1_000_000);
        assert_eq!(s.rtos_pool_free_bytes, 2_000);
        assert_eq!(s.mcu_temp_c, 36.5);
        assert_eq!(s.vref_v, 3.3);
        assert_eq!((s.usb_rx_frames, s.usb_tx_frames, s.usb_rx_errors), (10, 11, 12));
        assert_eq!(s.reset_reason, 0x0C00_0000);
        assert_eq!(s.sd_free_kib, 999);
        assert_eq!((s.flash_mhz, s.ram_mhz, s.sd_mhz, s.cpu_5mhz), (100, 99, 50, 104));
        assert!(s.flag(status_flags::SD_PRESENT) && s.flag(status_flags::SD_MOUNTED));
        assert!(s.flag(status_flags::HYPERRAM_OK) && s.flag(status_flags::HYPERFLASH_OK));
        assert!(!s.flag(status_flags::BOOT_PENDING_CONFIRM));
        let sensors = H7Sensors {
            step: 2,
            flags: sensor_flags::DTS_OK | sensor_flags::ADC_OK | sensor_flags::HOT,
            awake_percent: 75,
            dts_c: Some(91.0),
            adc_c: Some(88.5),
            max_c: Some(93.2),
            vref_mv: 3001,
            cpu_hz: 260_000_000,
            hot_c: Some(90.0),
            limit_c: Some(100.0),
            critical_c: Some(115.0),
        };
        let wire = sensors.encode();
        assert_eq!(wire.len(), H7Sensors::LEN);
        assert_eq!(H7Sensors::decode(&wire).unwrap(), sensors);
        assert_eq!(sensors.hottest_c(), Some(91.0));
        let unread = H7Sensors { dts_c: None, adc_c: Some(40.0), ..sensors };
        assert_eq!(H7Sensors::decode(&unread.encode()).unwrap().dts_c, None);
        assert_eq!(unread.hottest_c(), Some(40.0));
        assert_eq!(s.encode(), b);
        // wrong version / length
        let mut bad = b.clone();
        bad[0] = 2;
        assert!(matches!(H7Status::decode(&bad), Err(CodecError::Version { .. })));
        assert!(matches!(H7Status::decode(&b[..63]), Err(CodecError::Length { .. })));
    }

    #[test]
    fn adc_samples_layout() {
        let b = encode_adc_samples(&[0.5, 1.0, 1.5, 2.0]);
        assert_eq!(b.len(), 16);
        assert_eq!(&b[4..8], &1.0f32.to_le_bytes());
        assert_eq!(decode_adc_samples(&b).unwrap(), [0.5, 1.0, 1.5, 2.0]);
        assert!(decode_adc_samples(&b[..12]).is_err());
        assert!((code_to_volts(65535, 1.0, 0.0) - 3.0).abs() < 1e-6);
        assert!((code_to_volts(32768, 2.0, -0.5) - (32768.0 / 65535.0 * 3.0 * 2.0 - 0.5)).abs() < 1e-5);
    }

    #[test]
    fn adc_block_layout() {
        let mut b = vec![1u8, 0b0101];
        b.extend(3u16.to_le_bytes());
        b.extend(1000u32.to_le_bytes());
        b.extend(50_000u32.to_le_bytes());
        b.extend(42u32.to_le_bytes());
        for c in [10u16, 11, 20, 21, 30, 31] {
            b.extend(c.to_le_bytes());
        }
        let blk = AdcBlock::decode(&b).unwrap();
        assert_eq!(blk.channel_list(), vec![0, 2]);
        assert_eq!(blk.frame_count, 3);
        assert_eq!(blk.first_frame_index, 1000);
        assert_eq!(blk.sample_rate_hz, 50_000);
        assert_eq!(blk.capture_id, 42);
        assert_eq!(blk.code(1, 0), 20);
        assert_eq!(blk.code(2, 1), 31);
        assert_eq!(blk.encode(), b);
        assert!(AdcBlock::decode(&b[..b.len() - 2]).is_err());
        let mut big = b.clone();
        big.resize(498, 0);
        assert!(AdcBlock::decode(&big).is_err());
    }

    #[test]
    fn capture_status_layout() {
        let mut b = vec![1u8, 1, 0x0F, 0x03];
        for v in 1..=11u32 {
            b.extend(v.to_le_bytes());
        }
        let s = CaptureStatus::decode(&b).unwrap();
        assert_eq!(s.state, 1);
        assert_eq!(s.flags, 3);
        assert_eq!(s.capture_id, 1);
        assert_eq!(s.sample_rate_hz, 2);
        assert_eq!(s.frames_dropped, 4);
        assert_eq!(s.ring_size_kib, 6);
        assert_eq!(s.sd_written_kib, 7);
        assert_eq!(s.file_index, 10);
        assert_eq!(s.elapsed_ms, 11);
        assert_eq!(s.file_name(), "CAP_1_10.BIN");
        assert_eq!(s.encode(), b);
    }

    #[test]
    fn led_state_layout() {
        let b = [1u8, 2, 3, 51, 0xFF, 0x01, 5, 0, 9, 0, 0, 0];
        let s = LedState::decode(&b).unwrap();
        assert_eq!(s.mode, 2);
        assert_eq!(s.pattern_id, 3);
        assert_eq!(s.led_bits, 0x1FF);
        assert_eq!(s.step_index, 5);
        assert_eq!(s.loops_done, 9);
        assert_eq!(s.brightness, Some(50));
        assert_eq!(s.encode(), b);
        let old = LedState::decode(&[1u8, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0]).unwrap();
        assert_eq!(old.brightness, None);
    }

    #[test]
    fn dac_status_layout() {
        let mut b = vec![1u8, 0, 0, 0];
        for (wf, run, tl, a, o, f, d) in [(2u8, 1u8, 256u16, 1.0f32, 1.5f32, 999.5f32, 0.5f32), (3, 0, 128, 0.25, 0.5, 10.0, 0.1)] {
            b.extend([wf, run]);
            b.extend(tl.to_le_bytes());
            for x in [a, o, f, d] {
                b.extend(x.to_le_bytes());
            }
        }
        b.extend([0u8; 4]);
        assert_eq!(b.len(), 48);
        let s = DacStatus::decode(&b).unwrap();
        assert_eq!(s.channels[0].waveform, 2);
        assert_eq!(s.channels[0].table_len, 256);
        assert_eq!(s.channels[0].actual_frequency_hz, 999.5);
        assert_eq!(s.channels[1].waveform, 3);
        assert_eq!(s.channels[1].duty, 0.1);
        assert_eq!(&b[24..26], &[3, 0]);
        assert_eq!(s.encode(), b);
    }

    #[test]
    fn dac_command_layout() {
        let c = DacCommand { channel: 2, waveform: Waveform::Triangle, amplitude_v: 1.25, offset_v: 1.5, frequency_hz: 440.0, duty: 0.3 };
        let b = c.encode();
        assert_eq!(b.len(), 32);
        assert_eq!(&b[..4], &[1, 2, 4, 0]);
        assert_eq!(&b[4..8], &1.25f32.to_le_bytes());
        assert_eq!(&b[12..16], &440.0f32.to_le_bytes());
        assert_eq!(&b[16..20], &0.3f32.to_le_bytes());
        assert!(b[20..].iter().all(|&x| x == 0));
        assert_eq!(DacCommand::decode(&b).unwrap(), c);
        assert!(c.validate().is_ok());
        assert!(DacCommand { channel: 3, ..c }.validate().is_err());
        assert!(DacCommand { duty: 1.5, ..c }.validate().is_err());
    }

    #[test]
    fn config_layout_and_validation() {
        let c = H7Config {
            channel_mask: 0x0B,
            flags: 0x05,
            reserved: 0,
            capture_rate_hz: 100_000,
            live_rate_hz: 50,
            gain: [1.0, 2.0, 3.0, 4.0],
            offset_v: [-0.1, 0.0, 0.1, 0.2],
            status_period_ms: 500,
            sd_chunk_kib: 128,
            ring_kib: 32768,
            reserved_tail: [0; 8],
        };
        let b = c.encode();
        assert_eq!(b.len(), 64);
        assert_eq!(&b[..4], &[1, 0x0B, 0x05, 0]);
        assert_eq!(le32(&b, 4), 100_000);
        assert_eq!(le32(&b, 8), 50);
        assert_eq!(&b[12..16], &1.0f32.to_le_bytes());
        assert_eq!(&b[24..28], &4.0f32.to_le_bytes());
        assert_eq!(&b[28..32], &(-0.1f32).to_le_bytes());
        assert_eq!(le32(&b, 44), 500);
        assert_eq!(le32(&b, 48), 128);
        assert_eq!(le32(&b, 52), 32768);
        assert_eq!(H7Config::decode(&b).unwrap(), c);
        assert!(c.validate().is_ok());
        assert!(H7Config::default().validate().is_ok());
        let bad = H7Config { sd_chunk_kib: 96, capture_rate_hz: 0, live_rate_hz: 201, status_period_ms: 50, ring_kib: 512, ..c };
        let errs = bad.validate().unwrap_err();
        assert_eq!(errs.len(), 5, "{errs:?}");
        assert!(H7Config { sd_chunk_kib: 2048, ..c }.validate().is_err());
        assert!(H7Config { ring_kib: 49_153, ..c }.validate().is_err());
        assert!(H7Config { gain: [f32::NAN, 1.0, 1.0, 1.0], ..c }.validate().is_err());
    }

    #[test]
    fn led_command_layout() {
        let set = LedCommand::set(0x1FF, 0x0A5).encode().unwrap();
        assert_eq!(set, vec![1, 0, 0xFF, 0x01, 0xA5, 0x00, 0, 0, 0, 0, 0, 0]);
        let pat = LedCommand::pattern(3, 150, 2).encode().unwrap();
        assert_eq!(pat, vec![1, 2, 0, 0, 0, 0, 3, 2, 0, 0, 150, 0]);
        let seq = LedCommand::sequence(
            vec![LedStep { led_bits: 0x001, duration_ms: 100 }, LedStep { led_bits: 0x100, duration_ms: 500 }],
            0,
        );
        let b = seq.encode().unwrap();
        assert_eq!(b.len(), 12 + 8);
        assert_eq!(&b[8..10], &[2, 0]);
        assert_eq!(&b[12..20], &[1, 0, 100, 0, 0, 1, 0xF4, 1]);
        assert_eq!(LedCommand::decode(&b).unwrap(), seq);
        assert_eq!(LedCommand::stop().encode().unwrap()[1], 3);
        assert_eq!(LedCommand::colour(0x038, [1, 2, 3]).encode().unwrap(), [1, 5, 0x38, 0, 1, 2, 3, 0, 0, 0, 0, 0]);
        assert_eq!(LedCommand::brightness(40).encode().unwrap(), [1, 4, 0, 0, 40, 0, 0, 0, 0, 0, 0, 0]);
        assert!(LedCommand::sequence(vec![LedStep::default(); 65], 0).encode().is_err());
        assert!(LedCommand::sequence(vec![LedStep::default(); 64], 0).encode().unwrap().len() == 12 + 256);
        assert_eq!(LedCommand::pattern(6, 0, 0).encode().unwrap()[6], 6);
        assert!(LedCommand::pattern(7, 0, 0).encode().is_err());
    }

    #[test]
    fn capture_command_layout() {
        let c = CaptureCommand {
            op: CaptureOp::Start,
            channel_mask: 0x03,
            flags: capture_flags::TO_SD | capture_flags::STREAM_TO_HOST,
            sample_rate_hz: 20_000,
            duration_ms: 5_000,
            stream_decimation: 4,
            label: "bench run".into(),
        };
        let b = c.encode();
        assert_eq!(b.len(), 32);
        assert_eq!(&b[..4], &[1, 1, 3, 3]);
        assert_eq!(le32(&b, 4), 20_000);
        assert_eq!(le32(&b, 8), 5_000);
        assert_eq!(le32(&b, 12), 4);
        assert_eq!(&b[16..25], b"bench run");
        assert!(b[25..].iter().all(|&x| x == 0));
        assert_eq!(CaptureCommand::decode(&b).unwrap(), c);
        assert!(c.validate().is_ok());
        assert!(CaptureCommand { label: "x".repeat(17), ..c.clone() }.validate().is_err());
        let full = CaptureCommand { label: "0123456789abcdef".into(), ..c };
        assert_eq!(&full.encode()[16..32], b"0123456789abcdef");
    }

    #[test]
    fn system_command_layout() {
        let b = encode_system_command(SystemOp::SendConfig);
        assert_eq!(b, vec![1, 4, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0]);
        assert_eq!(decode_system_command(&b).unwrap(), SystemOp::SendConfig);
        for op in 1..=7 {
            assert_eq!(SystemOp::from_u8(op).unwrap() as u8, op);
        }
        assert!(SystemOp::from_u8(8).is_none());
    }
}
