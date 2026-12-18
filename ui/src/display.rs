//! Human-readable formatting shared by the CLI and GUI.

use crate::codec::*;
use crate::session::BoardPacket;

pub fn uptime(ms: u32) -> String {
    let s = ms / 1000;
    format!("{}d {:02}:{:02}:{:02}.{:03}", s / 86400, (s / 3600) % 24, (s / 60) % 60, s % 60, ms % 1000)
}

pub fn bytes(n: u64) -> String {
    if n >= 1 << 20 {
        format!("{:.2} MiB", n as f64 / (1u64 << 20) as f64)
    } else if n >= 1 << 10 {
        format!("{:.1} KiB", n as f64 / 1024.0)
    } else {
        format!("{n} B")
    }
}

/// RCC_RSR reset-cause bits of the STM32H72x/73x (RM0468; CMSIS RCC_RSR_*RSTF_Pos).
/// The flags are sticky until RMVF, which nothing clears, so they accumulate
/// since the last power-on.
pub fn reset_reason(rsr: u32) -> String {
    const BITS: [(u32, &str); 10] = [
        (1 << 30, "LPWR"),
        (1 << 28, "WWDG1"),
        (1 << 26, "IWDG1"),
        (1 << 24, "SFT"),
        (1 << 23, "POR"),
        (1 << 22, "PIN"),
        (1 << 21, "BOR"),
        (1 << 20, "D2"),
        (1 << 19, "D1"),
        (1 << 17, "CPU"),
    ];
    let names: Vec<_> = BITS.iter().filter(|(b, _)| rsr & b != 0).map(|(_, n)| *n).collect();
    if names.is_empty() { format!("0x{rsr:08x}") } else { format!("0x{rsr:08x} ({})", names.join("|")) }
}

/// NaN = not measured (older firmware sent a fixed 3.3).
fn volts(v: f32) -> String {
    if v.is_nan() { "not measured".into() } else { format!("{v:.3} V") }
}

pub fn celsius(c: Option<f32>) -> String {
    c.map_or("not readable".into(), |c| format!("{c:.1} °C"))
}

pub fn thermal_step(s: &H7Sensors) -> String {
    match s.step {
        0 => "full speed".into(),
        1 => "CPU at half speed".into(),
        _ => format!("CPU at half speed, awake {} %", s.awake_percent),
    }
}

pub fn sensor_lines(s: &H7Sensors) -> Vec<(String, String)> {
    let limits = format!(
        "slows from {}, limit {}, powers down at {}",
        celsius(s.hot_c),
        celsius(s.limit_c),
        celsius(s.critical_c)
    );
    vec![
        ("Chip temperature (DTS)".into(), celsius(s.dts_c)),
        ("Chip temperature (ADC sensor)".into(), celsius(s.adc_c)),
        ("Hottest since start".into(), celsius(s.max_c)),
        ("Thermal step".into(), format!("{} ({})", s.step, thermal_step(s))),
        ("CPU clock".into(), mhz(s.cpu_hz / 1_000_000)),
        ("ADC reference".into(), if s.vref_mv == 0 { "not measured".into() } else { format!("{:.3} V", s.vref_mv as f32 / 1000.0) }),
        ("Thermal limits".into(), limits),
        ("HyperFlash, HyperRAM, SD card".into(), "no readable temperature sensor".into()),
    ]
}

/// 0 = the firmware is too old to report it.
fn mhz(n: u32) -> String {
    if n == 0 { "not reported".into() } else { format!("{n} MHz") }
}

pub fn status_lines(s: &H7Status) -> Vec<(String, String)> {
    let flags = s.flag_names();
    vec![
        ("Active slot".into(), slot_name(s.active_slot).into()),
        ("App version".into(), format_packed_version(s.app_version)),
        ("Bootloader".into(), s.bootloader_version.to_string()),
        ("Slot A".into(), format_packed_version(s.slot_a_version)),
        ("Slot B".into(), format_packed_version(s.slot_b_version)),
        ("Flags".into(), if flags.is_empty() { "-".into() } else { flags.join(", ") }),
        ("Capture".into(), capture_state_name(s.capture_state).into()),
        ("Uptime".into(), uptime(s.uptime_ms)),
        ("MCU temp".into(), format!("{:.1} °C", s.mcu_temp_c)),
        ("ADC reference".into(), volts(s.vdda_v)),
        ("HyperRAM heap free".into(), bytes(s.ext_heap_free_bytes as u64)),
        ("RTOS pool free".into(), bytes(s.rtos_pool_free_bytes as u64)),
        ("SD free".into(), bytes(s.sd_free_kib as u64 * 1024)),
        ("CPU clock".into(), mhz(s.cpu_5mhz as u32 * 5)),
        ("HyperFlash clock".into(), mhz(s.flash_mhz as u32)),
        ("HyperRAM clock".into(), mhz(s.ram_mhz as u32)),
        ("SD card clock".into(), if s.flag(status_flags::SD_MOUNTED) { mhz(s.sd_mhz as u32) } else { "no card mounted".into() }),
        ("USB frames, board to computer".into(), s.usb_tx_frames.to_string()),
        ("USB frames, computer to board".into(), s.usb_rx_frames.to_string()),
        ("USB errors seen by the board".into(), s.usb_rx_errors.to_string()),
        ("Reset reason".into(), reset_reason(s.reset_reason)),
    ]
}

pub fn led_bits(bits: u16) -> String {
    (0..LED_COUNT).map(|i| if bits & (1 << i) != 0 { '#' } else { '.' }).collect()
}

/// One-line description of a decoded packet (for `monitor`).
pub fn packet_line(p: &BoardPacket) -> String {
    match p {
        BoardPacket::Status(s) => format!(
            "H7_STATUS slot={} app={} bl={} A={} B={} flags=[{}] cap={} up={} temp={:.1}C vdda={:.3}V heap={} pool={} usb board rx/tx/err={}/{}/{} rsr={} sd_free={}KiB clocks cpu/flash/ram/sd={}/{}/{}/{}MHz",
            slot_name(s.active_slot),
            format_packed_version(s.app_version),
            s.bootloader_version,
            format_packed_version(s.slot_a_version),
            format_packed_version(s.slot_b_version),
            s.flag_names().join(","),
            capture_state_name(s.capture_state),
            uptime(s.uptime_ms),
            s.mcu_temp_c,
            s.vdda_v,
            s.ext_heap_free_bytes,
            s.rtos_pool_free_bytes,
            s.usb_rx_frames,
            s.usb_tx_frames,
            s.usb_rx_errors,
            reset_reason(s.reset_reason),
            s.sd_free_kib,
            s.cpu_5mhz as u32 * 5,
            s.flash_mhz,
            s.ram_mhz,
            s.sd_mhz
        ),
        BoardPacket::AdcSamples(v) => {
            format!("H7_ADC_SAMPLES {:.4} {:.4} {:.4} {:.4} V", v[0], v[1], v[2], v[3])
        }
        BoardPacket::AdcBlock(b) => format!(
            "H7_ADC_BLOCK capture={} mask=0x{:x} frames={} first={} rate={}Hz",
            b.capture_id, b.channel_mask, b.frame_count, b.first_frame_index, b.sample_rate_hz
        ),
        BoardPacket::CaptureStatus(c) => format!(
            "H7_CAPTURE_STATUS {} id={} mask=0x{:x} flags=0x{:x} rate={} captured={} dropped={} ring={}/{}KiB sd={}KiB streamed={} sd_err={} file={} elapsed={}ms",
            capture_state_name(c.state),
            c.capture_id,
            c.channel_mask,
            c.flags,
            c.sample_rate_hz,
            c.frames_captured,
            c.frames_dropped,
            c.ring_used_kib,
            c.ring_size_kib,
            c.sd_written_kib,
            c.frames_streamed,
            c.sd_errors,
            c.file_name(),
            c.elapsed_ms
        ),
        BoardPacket::LedState(l) => format!(
            "H7_LED_STATE mode={} pattern={} leds={} step={} loops={}",
            led_mode_name(l.mode),
            l.pattern_id,
            led_bits(l.led_bits),
            l.step_index,
            l.loops_done
        ),
        BoardPacket::Sensors(s) => format!(
            "H7_SENSORS dts={} adc={} max={} step={} awake={}% cpu={}MHz vref={}mV flags=0x{:02x}",
            celsius(s.dts_c),
            celsius(s.adc_c),
            celsius(s.max_c),
            s.step,
            s.awake_percent,
            s.cpu_hz / 1_000_000,
            s.vref_mv,
            s.flags
        ),
        BoardPacket::DacStatus(d) => {
            let ch = |c: &DacChannelStatus| {
                format!(
                    "{}{} amp={:.3} off={:.3} f={:.2}Hz duty={:.2} table={}",
                    waveform_name(c.waveform),
                    if c.running != 0 { "(run)" } else { "" },
                    c.amplitude_v,
                    c.offset_v,
                    c.actual_frequency_hz,
                    c.duty,
                    c.table_len
                )
            };
            format!("H7_DAC_STATUS ch1: {} | ch2: {}", ch(&d.channels[0]), ch(&d.channels[1]))
        }
        BoardPacket::Config(c) => format!(
            "H7_CONFIG mask=0x{:x} flags=0x{:x} capture={}Hz live={}Hz gain={:?} offset={:?} status={}ms sd_chunk={}KiB ring={}KiB",
            c.channel_mask,
            c.flags,
            c.capture_rate_hz,
            c.live_rate_hz,
            c.gain,
            c.offset_v,
            c.status_period_ms,
            c.sd_chunk_kib,
            c.ring_kib
        ),
        BoardPacket::Other { type_name, len } => format!("{type_name} ({len} bytes)"),
        BoardPacket::DecodeError { type_name, error } => format!("{type_name} DECODE ERROR: {error}"),
    }
}

#[cfg(test)]
mod reset_reason_tests {
    use super::reset_reason;

    #[test]
    fn rcc_rsr_bits_match_the_reference_manual() {
        assert_eq!(reset_reason(1 << 26), "0x04000000 (IWDG1)");
        assert_eq!(reset_reason(1 << 24), "0x01000000 (SFT)");
        assert_eq!(reset_reason(1 << 28), "0x10000000 (WWDG1)");
        // Power-on: POR + PIN + BOR + D1 + D2 + CPU.
        assert_eq!(reset_reason(0x00FA_0000), "0x00fa0000 (POR|PIN|BOR|D2|D1|CPU)");
        assert_eq!(reset_reason(0), "0x00000000");
    }
}
