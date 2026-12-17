# h7-ui — H7 Prototype host UI and CLI

Desktop GUI (egui/eframe) and headless CLI for the STM32H735 "H7 Prototype"
board. It talks SEDSnet over the board's USB CDC virtual COM port
(VID 0x0483, PID 0x5740) using the link envelope and payloads in
[`../docs/protocol.md`](../docs/protocol.md).

## Build

```sh
cd ui
cargo build --release        # binary: target/release/h7-ui
cargo test                   # unit + integration tests (no hardware needed)
```

Requirements: a stable Rust toolchain (edition 2024). On Linux you also need
the usual eframe/winit system libraries (X11/Wayland, `libudev-dev` for
serialport).

The SEDSnet schema `../config/sedsnet.json` is embedded into the binary at
compile time and registered with SEDSnet at startup
(`sedsnet::config::register_schema_json_bytes`). Rebuild after changing the
schema. A unit test checks the resolved IDs against `App/Inc/sedsnet_ids.h`.

## GUI

```sh
h7-ui                                   # start the GUI
h7-ui --port /dev/cu.usbmodem1234       # preselect the port and connect
h7-ui --encrypt --key-file ../config/dev_e2e.key
```

The window follows the SEDS ground station, the HTFP UI and FlightForge: the
colours and sizes in `src/theme.rs` are theirs and should stay equal to them
(the thermocouple board's UI has the same file). Pages are in a rail on the
left, or in a row of tabs when the window is narrower than 900 points.

Above every page are the port, Connect / Disconnect, badges (link, status age,
firmware on trial, capture, recording, update) and the last error.

- **Live**: the four H7_ADC_SAMPLES channels with minimum and maximum, and a
  chart of the last 5 s to 2 min.
- **Capture**: H7_CAPTURE_STATUS; start / stop with channels, rate, duration,
  decimation, SD card / this computer / board settings, and label; recording to
  CSV and/or raw `.bin`; a chart of the newest H7_ADC_BLOCK data. Gaps come
  from `first_frame_index`.
- **LEDs**: what LED1..LED9 (D2, D11, D12) show now, set them, play a built-in
  pattern, or edit and play a sequence of up to 64 steps (export / import JSON).
- **DAC**: waveform, amplitude, offset, frequency and duty of both channels, and
  H7_DAC_STATUS.
- **Settings**: every H7_CONFIG field, with the range checks of protocol.md. A
  field that differs from the board shows the board's value beside it. Settings
  from the board do not overwrite unsaved changes.
- **System**: refresh, remount SD, confirm firmware; restore defaults, reboot and
  reboot to recovery need a second press. Automatic reconnect, encryption and
  key file (change them while disconnected), link counters, all of H7_STATUS.
- **Update**: see OTA below; progress, rate, retries, cancel.
- **Console**: firmware `A7 7A` log lines and host messages.

All serial and SEDSnet work happens on one background thread (`worker.rs`)
that pumps the router every ~5 ms. The GUI talks to it through channels.

### Recording formats

- CSV: `capture_id,frame_index,time_s,ch1_code..ch4_code,ch1_v..ch4_v`.
  Cells are empty for channels not in the block's mask. Volts use the gains
  and offsets from the board's last H7_CONFIG.
- `.bin`: a sequence of records, each `u16 len (LE)` followed by the exact
  H7_ADC_BLOCK payload (`h7_ui::capture::read_bin` reads it back).

LED sequence JSON: `{"repeat": 0, "steps": [{"led_bits": 1, "duration_ms": 300}, ...]}`
(bit n = LED(n+1)).

## CLI

```sh
h7-ui ports                                   # list ports (* = H7 Prototype)
h7-ui status  --port /dev/cu.usbmodemXXXX     # print H7_STATUS
h7-ui monitor --port /dev/cu.usbmodemXXXX     # print every decoded packet + logs
h7-ui monitor --quiet-data                    # hide ADC sample/block lines
h7-ui ota --port /dev/cu.usbmodemXXXX build/H7-Prototype.h7fw
h7-ui ota --port ... H7-Prototype.slotB.launchcore.img --chunk 256
h7-ui ota --port ... build/H7-Prototype.h7fw --bootloader     # package's bundle
h7-ui ota --port ... bootloader.lcbundle                      # bootloader update
```

`--port` is optional everywhere; without it the first USB 0483:5740 device is
used. Every command accepts `--encrypt [--key-file FILE]`.

`ota` options: `--chunk N` (default 448, a multiple of 32, capped by the
board's `max_chunk`), `--retries N` (per request, default 5), `--timeout-ms`
(per response, default 2000), `--no-wait` (skip the post-reboot check).

Exit codes: 0 = success (and, unless `--no-wait`, the board came back
running the expected slot/version), 1 = error, 2 = the transfer succeeded but
after the reboot the board reports a different slot/version (validation
failed or rollback).

## OTA

1. The file is validated before anything is sent.
   - `.h7fw`: ZIP with `manifest.json`. The tool checks the board name,
     format 1, the sha256 of every member, and that each image's
     `slot_base_addr` matches `slot_base`.
   - `.launchcore.img`: magic, header version and size, header CRC, payload
     CRC32 and SHA-256, and vector/entry sanity.
   - `.lcbundle`: magic, version, header CRC, `total_size`, section ranges,
     bootloader CRC32 and SHA-256, signature size. It must be bootloader-only.
2. The host binds an ephemeral stream port (49152..65535) and calls
   `open_p2p_stream_to_hostname("H7", 4510, port)`.
3. STATUS. For an application update the tool picks the image whose
   `slot_base_addr == target_slot_base`. A raw image linked for the wrong
   slot is refused with a clear error before BEGIN.
4. BEGIN (kind 0 = application, 1 = bundle), then CHUNKs. Offsets and lengths
   are multiples of 32 except the last chunk. The tool honours `max_chunk`
   from responses and retries a request on timeout. If a retry races a chunk
   the board already applied, the tool resumes at the board's
   `expected_offset`. Then FINISH.
5. Cancel sends ABORT.
6. The board resets about 500 ms after FINISH OK. The GUI auto-reconnects
   (the CLI waits up to 90 s) and compares the first post-reboot H7_STATUS
   with the installed image: active slot and app version, or bootloader
   version.

## Encryption

The firmware, when built with encryption, uses SEDSnet E2E mode `FORCE_ALL`
with key id `0x48370001` and a 32-byte key read from a file of 64 hex
characters (default `config/dev_e2e.key`). With `--encrypt` (or
Encryption on the GUI's System page) the host configures its router the same way:

```rust
sedsnet::crypto::register_software_key(0x4837_0001, &key)?;
RouterConfig::new(handlers)
    .with_hostname("UI")
    .with_e2e_encryption(RouterE2eEncryptionMode::ForceAll)
    .with_e2e_key_id(0x4837_0001)
```

Without encryption the host uses `RouterE2eEncryptionMode::Disabled`. The
setting must match the firmware build. H7_STATUS flag b4 shows whether the
board has encryption on. Discovery is control traffic, so the board can be
visible even when the keys differ; data packets then fail to decode.

## Link details

- Host router: hostname `UI`, one packed side `usb` with
  `reliable_enabled = true` and `max_frame_bytes = 2048`, `periodic(0)`
  every ~5 ms.
- SEDSnet discovery/schema frames are about 4.8 KB, larger than the
  envelope's 2048-byte limit. With `max_frame_bytes` SEDSnet splits them into
  side-transport chunks, each ending in its own CRC32, and the receiving
  router reassembles them. The firmware's `usb` side must be configured the
  same way.
- Deframer: scans for `A5 5A` / `A7 7A`, requires length 1..2048 (at least 5
  for SEDSnet frames). It accepts an `A5` frame only when the trailing LE
  CRC32 matches; otherwise it rescans from the byte after the rejected magic,
  so no buffered data is lost. `A7` payloads must be printable ASCII
  (`\t\r\n` allowed), which rejects false syncs on binary data.

## Layout

```
src/framing.rs     A5 5A / A7 7A envelope, CRC32, resyncing deframer
src/codec.rs       encode/decode of every payload in protocol.md
src/image.rs       LaunchCore image / bundle validation, .h7fw packages
src/ota.rs         OTA messages, sans-IO client state machine, reference fake board
src/ota_runner.rs  drives the OTA client over a SEDSnet P2P stream
src/schema.rs      schema registration, IDs, key files
src/session.rs     host router + transport + deframer (one I/O cycle = pump)
src/serial.rs      serial port listing / transport (pty fallback)
src/capture.rs     ADC block gap tracker, CSV/.bin recorder
src/worker.rs      background I/O thread used by the GUI
src/display.rs     text formatting shared by CLI and GUI
src/theme.rs       colours, sizes and widgets shared with the other SEDS UIs
src/cli.rs, src/gui.rs, src/main.rs   binary
tests/ota_integration.rs  fake board (second SEDSnet router) over an in-memory link
tests/cli_pty.rs          runs the real binary (status, ota) over a pseudo-terminal
```
