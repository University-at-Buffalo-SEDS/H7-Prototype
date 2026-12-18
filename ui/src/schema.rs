//! SEDSnet schema registration and H7 identifiers.
//!
//! The crates.io `SEDSnet` crate ships without an embedded application schema,
//! so the host registers `config/sedsnet.json` (embedded into this binary at
//! compile time) through `sedsnet::config::register_schema_json_bytes` before
//! creating a router. IDs are derived from names (FNV rule) by SEDSnet itself,
//! which yields the same numbers as `App/Inc/sedsnet_ids.h`.

use anyhow::{Result, anyhow};
use sedsnet::config::{DataEndpoint, DataType};
use std::sync::OnceLock;

/// `config/sedsnet.json`, embedded at build time.
pub const SCHEMA_JSON: &[u8] = include_bytes!("../../config/sedsnet.json");

pub const BOARD_HOSTNAME: &str = "H7";
pub const HOST_HOSTNAME: &str = "UI";
pub const SIDE_NAME: &str = "usb";

/// USB identity of the board.
pub const USB_VID: u16 = 0x0483;
pub const USB_PID: u16 = 0x5740;
pub const USB_PRODUCT: &str = "H7 Prototype";

/// E2E key id the firmware uses when built with encryption.
pub const E2E_KEY_ID: u32 = 0x4837_0001;

/// Numeric IDs from `App/Inc/sedsnet_ids.h` (checked in tests).
pub mod ids {
    pub const EP_H7_PROTOTYPE: u32 = 12_026_513;
    pub const EP_H7_HOST_UI: u32 = 78_975_306;
    pub const DT_H7_STATUS: u32 = 47_962_580;
    pub const DT_H7_ADC_SAMPLES: u32 = 148_971_880;
    pub const DT_H7_ADC_BLOCK: u32 = 216_343_606;
    pub const DT_H7_CAPTURE_STATUS: u32 = 169_330_143;
    pub const DT_H7_LED_STATE: u32 = 257_919_305;
    pub const DT_H7_DAC_STATUS: u32 = 260_437_277;
    pub const DT_H7_CONFIG: u32 = 168_817_732;
    pub const DT_H7_SENSORS: u32 = 77_014_669;
    pub const DT_H7_LED_COMMAND: u32 = 101_538_653;
    pub const DT_H7_DAC_COMMAND: u32 = 99_056_008;
    pub const DT_H7_CAPTURE_COMMAND: u32 = 110_830_786;
    pub const DT_H7_CONFIG_SET: u32 = 106_775_751;
    pub const DT_H7_SYSTEM_COMMAND: u32 = 228_795_565;
}

/// Resolved data types / endpoints used by the host.
#[derive(Debug, Clone, Copy)]
pub struct H7Types {
    pub ep_board: DataEndpoint,
    pub ep_host: DataEndpoint,
    pub status: DataType,
    pub adc_samples: DataType,
    pub adc_block: DataType,
    pub capture_status: DataType,
    pub led_state: DataType,
    pub dac_status: DataType,
    pub config: DataType,
    pub sensors: DataType,
    pub led_command: DataType,
    pub dac_command: DataType,
    pub capture_command: DataType,
    pub config_set: DataType,
    pub system_command: DataType,
}

static TYPES: OnceLock<Result<H7Types, String>> = OnceLock::new();

fn register() -> Result<H7Types, String> {
    sedsnet::config::register_schema_json_bytes(SCHEMA_JSON)
        .map_err(|e| format!("registering config/sedsnet.json with SEDSnet: {e:?}"))?;
    let dt = |n: &str| DataType::try_named(n).ok_or_else(|| format!("schema lacks data type {n}"));
    let ep = |n: &str| DataEndpoint::try_named(n).ok_or_else(|| format!("schema lacks endpoint {n}"));
    Ok(H7Types {
        ep_board: ep("H7_PROTOTYPE")?,
        ep_host: ep("H7_HOST_UI")?,
        status: dt("H7_STATUS")?,
        adc_samples: dt("H7_ADC_SAMPLES")?,
        adc_block: dt("H7_ADC_BLOCK")?,
        capture_status: dt("H7_CAPTURE_STATUS")?,
        led_state: dt("H7_LED_STATE")?,
        dac_status: dt("H7_DAC_STATUS")?,
        config: dt("H7_CONFIG")?,
        sensors: dt("H7_SENSORS")?,
        led_command: dt("H7_LED_COMMAND")?,
        dac_command: dt("H7_DAC_COMMAND")?,
        capture_command: dt("H7_CAPTURE_COMMAND")?,
        config_set: dt("H7_CONFIG_SET")?,
        system_command: dt("H7_SYSTEM_COMMAND")?,
    })
}

/// Register the schema once per process and return the resolved H7 types.
pub fn types() -> Result<H7Types> {
    TYPES.get_or_init(register).clone().map_err(|e| anyhow!(e))
}

/// Name for any registered data type id (for the monitor).
pub fn type_name(ty: DataType) -> String {
    format!("{ty:?}")
}

/// Parse a key file: 64 hex characters (whitespace ignored) -> 32 bytes.
pub fn parse_key_hex(text: &str) -> Result<[u8; 32]> {
    let hex: String = text.chars().filter(|c| !c.is_whitespace()).collect();
    if hex.len() != 64 {
        return Err(anyhow!("key file must contain exactly 64 hex characters (found {})", hex.len()));
    }
    let mut key = [0u8; 32];
    for (i, k) in key.iter_mut().enumerate() {
        *k = u8::from_str_radix(&hex[2 * i..2 * i + 2], 16)
            .map_err(|_| anyhow!("key file contains a non-hex character near position {}", 2 * i))?;
    }
    Ok(key)
}

pub fn load_key_file(path: &std::path::Path) -> Result<[u8; 32]> {
    let text = std::fs::read_to_string(path).map_err(|e| anyhow!("reading key file {}: {e}", path.display()))?;
    parse_key_hex(&text).map_err(|e| anyhow!("{}: {e}", path.display()))
}

/// Default key path (`config/dev_e2e.key` in the repository).
pub fn default_key_path() -> std::path::PathBuf {
    std::path::Path::new(env!("CARGO_MANIFEST_DIR")).join("../config/dev_e2e.key")
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn ids_match_generated_header() {
        let t = types().unwrap();
        assert_eq!(t.ep_board.as_u32(), ids::EP_H7_PROTOTYPE);
        assert_eq!(t.ep_host.as_u32(), ids::EP_H7_HOST_UI);
        let pairs = [
            (t.status, ids::DT_H7_STATUS),
            (t.adc_samples, ids::DT_H7_ADC_SAMPLES),
            (t.adc_block, ids::DT_H7_ADC_BLOCK),
            (t.capture_status, ids::DT_H7_CAPTURE_STATUS),
            (t.led_state, ids::DT_H7_LED_STATE),
            (t.dac_status, ids::DT_H7_DAC_STATUS),
            (t.config, ids::DT_H7_CONFIG),
            (t.sensors, ids::DT_H7_SENSORS),
            (t.led_command, ids::DT_H7_LED_COMMAND),
            (t.dac_command, ids::DT_H7_DAC_COMMAND),
            (t.capture_command, ids::DT_H7_CAPTURE_COMMAND),
            (t.config_set, ids::DT_H7_CONFIG_SET),
            (t.system_command, ids::DT_H7_SYSTEM_COMMAND),
        ];
        for (ty, id) in pairs {
            assert_eq!(ty.as_u32(), id, "{ty:?}");
        }
    }

    #[test]
    fn header_file_agrees_when_present() {
        // Cross-check against the generated C header if the repo layout is intact.
        let p = std::path::Path::new(env!("CARGO_MANIFEST_DIR")).join("../App/Inc/sedsnet_ids.h");
        let Ok(text) = std::fs::read_to_string(p) else { return };
        let t = types().unwrap();
        for (name, ty) in [("H7_STATUS", t.status), ("H7_ADC_BLOCK", t.adc_block), ("H7_SYSTEM_COMMAND", t.system_command)] {
            let needle = format!("SEDS_DT_{name} ((uint32_t){}U)", ty.as_u32());
            assert!(text.contains(&needle), "{needle} not in sedsnet_ids.h");
        }
    }

    #[test]
    fn key_parsing() {
        let k = parse_key_hex("eed3cb09e73603a4cae6234299ab4e974ce95af133f08d4186ab15ee76cf61c4\n").unwrap();
        assert_eq!(k[0], 0xEE);
        assert_eq!(k[31], 0xC4);
        assert!(parse_key_hex("abcd").is_err());
        assert!(parse_key_hex(&"zz".repeat(32)).is_err());
    }
}
