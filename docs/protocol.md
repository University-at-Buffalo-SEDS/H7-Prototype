# H7 Prototype host protocol

Everything here is little-endian and packed. Every structured payload starts
with a `version` byte (currently `1`). Receivers reject an unknown version or a
wrong length. The schema is `config/sedsnet.json`; numeric IDs are in the
generated `App/Inc/sedsnet_ids.h` (`tools/gen_sedsnet_ids.py`).

## 1. Link: SEDSnet over USB CDC

The board enumerates as a USB CDC-ACM device (VID 0x0483, PID 0x5740,
product "H7 Prototype"). The serial line settings are ignored.

Each SEDSnet frame is wrapped in the same envelope the gateway board uses on
its UART uplink and GroundStation calls `raw_uart`:

```
+------+------+--------+--------+------------------------+
| 0xA5 | 0x5A | len_lo | len_hi | SEDSnet packed frame   |
+------+------+--------+--------+------------------------+
```

- `len` is the payload length (1..2048).
- The last 4 bytes of every SEDSnet frame are a CRC32 (IEEE/zlib) of the
  preceding bytes, stored little-endian. A receiver that loses sync scans
  forward for `A5 5A` and accepts a candidate only when that CRC matches.
- Text logs from firmware use the `A7 7A` magic with the same header (ASCII
  payload). Hosts may display or ignore them.

Both ends create their `usb` side with `max_frame_bytes = 2048`
(`seds_router_add_side_packed_small_packets`), so SEDSnet chunks larger frames
such as discovery/schema announcements (~5 KB). Each chunk is a complete frame
with its own CRC32 and fits the envelope.

Router setup on the host:
- hostname `UI`
- one side `usb` with `reliable_enabled=true`
- `router.periodic(0)` every ~5 ms

The board's hostname is `H7`. It announces discovery on connect.

## 2. Board -> host data (endpoint `H7_HOST_UI`)

### H7_STATUS (64 B, ~1 Hz)
| off | type | field |
|---|---|---|
| 0 | u8 | version = 1 |
| 1 | u8 | active_slot (0 = A, 1 = B, 255 = unknown) |
| 2 | u8 | flags: b0 boot pending confirm, b1 SD present, b2 SD mounted, b3 USB host connected, b4 SEDSnet encryption on, b5 HyperRAM OK, b6 HyperFlash OK, b7 two bootloader copies |
| 3 | u8 | capture_state (see H7_CAPTURE_STATUS) |
| 4 | u32 | uptime_ms |
| 8 | u32 | app_version (packed `major<<24 \| minor<<16 \| patch<<8 \| build`) |
| 12 | u32 | bootloader_version (LaunchCore bootloader version integer) |
| 16 | u32 | slot_a_version (packed) |
| 20 | u32 | slot_b_version (packed) |
| 24 | u32 | ext_heap_free_bytes (HyperRAM heap) |
| 28 | u32 | rtos_pool_free_bytes |
| 32 | f32 | mcu_temp_c |
| 36 | f32 | ADC reference VREF+ in volts, measured through VREFINT (3.0 V REF3430; NaN until read; older firmware sent a fixed 3.3) |
| 40 | u32 | usb_rx_frames (the board received, from the host) |
| 44 | u32 | usb_tx_frames (the board sent, to the host) |
| 48 | u32 | usb_rx_errors (CRC/framing) |
| 52 | u32 | reset_reason (RCC_RSR snapshot) |
| 56 | u32 | sd_free_kib |
| 60 | u8 | HyperFlash clock in MHz (0 = not reported, as in older firmware) |
| 61 | u8 | HyperRAM clock in MHz |
| 62 | u8 | SD card clock in MHz (0 = no card mounted) |
| 63 | u8 | CPU clock in units of 5 MHz |

### H7_SENSORS (32 B, 1 Hz)
Temperatures and the thermal speed step (`App/Inc/h7_thermal.h`,
`App/Inc/h7_sensors.h`). Temperatures are i16 tenths of a degree C;
-32768 = not readable.

| off | type | field |
|---|---|---|
| 0 | u8 | version = 1 |
| 1 | u8 | thermal step: 0 = 520 MHz, 1 = 260 MHz, 2..4 = 260 MHz and asleep 25/50/75 % |
| 2 | u8 | flags: b0 DTS read, b1 ADC3 sensor read, b2 at or above the slow-down temperature, b3 at or above the limit, b4 this start follows a thermal power-down, b5 VREF+ measured |
| 3 | u8 | percent of the time the CPU is awake (100/75/50/25) |
| 4 | i16 | DTS temperature |
| 6 | i16 | ADC3 temperature sensor |
| 8 | i16 | hottest reading since start |
| 10 | u16 | ADC reference VREF+ in mV (0 = not measured) |
| 12 | u32 | CPU clock in Hz |
| 16 | i16 | slow-down temperature (90 °C) |
| 18 | i16 | limit (100 °C) |
| 20 | i16 | emergency power-down (115 °C) |
| 22 | 10 B | reserved (0) |

At the emergency temperature the board stops the ADC capture and the DAC,
sends a `GENERIC_ERROR` string ("H7 CRITICAL: chip at ... C, powering down")
and enters Standby. The HyperFlash, HyperRAM and SD card have no readable
temperature sensor.

### H7_ADC_SAMPLES (4 × f32)
Calibrated volts for BUFFER1..BUFFER4, sent at `live_rate_hz` while live
streaming is on: `volts = (code / 65535 * 3.0) * gain[ch] + offset[ch]`. The
ADC reference is the 3.0 V REF3430. It drives VREF+, so the MCU's internal
reference buffer (VREFBUF), which drives the same pin, must never be enabled:
that would damage the chip. `tests/test_regeneration_safety.py` checks that no
code or CubeMX setting uses it.

### H7_ADC_BLOCK (dynamic, header 16 B + samples, total <= 496 B)
| off | type | field |
|---|---|---|
| 0 | u8 | version = 1 |
| 1 | u8 | channel_mask (bit n = BUFFER(n+1)) |
| 2 | u16 | frame_count |
| 4 | u32 | first_frame_index (since capture start; gaps mean dropped frames) |
| 8 | u32 | sample_rate_hz |
| 12 | u32 | capture_id |
| 16 | u16[] | `frame_count × popcount(channel_mask)` raw 16-bit codes, frame-interleaved, ascending channel order |

### H7_CAPTURE_STATUS (48 B)
| off | type | field |
|---|---|---|
| 0 | u8 | version |
| 1 | u8 | state: 0 idle, 1 running, 2 stopping/flushing, 3 error |
| 2 | u8 | channel_mask |
| 3 | u8 | flags: b0 to SD, b1 stream to host |
| 4 | u32 | capture_id |
| 8 | u32 | sample_rate_hz |
| 12 | u32 | frames_captured |
| 16 | u32 | frames_dropped (ring overflow) |
| 20 | u32 | ring_used_kib |
| 24 | u32 | ring_size_kib |
| 28 | u32 | sd_written_kib |
| 32 | u32 | frames_streamed |
| 36 | u32 | sd_errors |
| 40 | u32 | file_index (`CAP_<capture_id>_<file_index>.BIN`) |
| 44 | u32 | elapsed_ms |

### H7_LED_STATE (12 B)
`u8 version, u8 mode (0 static, 1 sequence, 2 pattern), u8 pattern_id,
u8 brightness (percent + 1; 0 from firmware that cannot dim), u16 led_bits (bit n = LED(n+1)), u16 step_index, u32 loops_done`

### H7_DAC_STATUS (48 B)
`u8 version, u8 reserved[3]`, then two 20-byte channel records (channel 1 at
offset 4, channel 2 at offset 24):
`u8 waveform, u8 running, u16 table_len, f32 amplitude_v, f32 offset_v,
f32 actual_frequency_hz, f32 duty`. Bytes 44..47 are reserved.

### H7_CONFIG (64 B) — the same layout is used by H7_CONFIG_SET
| off | type | field |
|---|---|---|
| 0 | u8 | version |
| 1 | u8 | channel_mask (default capture/live channels) |
| 2 | u8 | flags: b0 live stream on, b1 start capture on boot, b2 capture to SD by default, b3 stream captures to host by default |
| 3 | u8 | reserved |
| 4 | u32 | capture_rate_hz (1..50000 frames/s; one frame = one scan of the enabled channels) |
| 8 | u32 | live_rate_hz (H7_ADC_SAMPLES rate, 0..200) |
| 12 | f32[4] | gain |
| 28 | f32[4] | offset_v |
| 44 | u32 | status_period_ms (100..10000) |
| 48 | u32 | sd_chunk_kib (SD write unit, 16..1024, power of two) |
| 52 | u32 | ring_kib (HyperRAM capture ring, 1024..49152) |
| 56 | u8[8] | reserved |

The board persists the config in the LaunchCore persistent store (key
`0x48374346`, "H7CF").

## 3. Host -> board commands (endpoint `H7_PROTOTYPE`)

### H7_LED_COMMAND (dynamic, 12 + 4·steps bytes, steps <= 64)
| off | type | field |
|---|---|---|
| 0 | u8 | version |
| 1 | u8 | op: 0 SET, 1 PLAY_SEQUENCE, 2 PLAY_PATTERN, 3 STOP, 4 BRIGHTNESS (everything the LEDs show; playback goes on; fading patterns peak at it; 100 after a reset), 5 COLOUR (bytes 4, 5, 6 = level 0..255 of the red, green and blue LEDs in the mask) |
| 2 | u16 | mask (SET, COLOUR: LEDs to change) |
| 4 | u16 | values (SET: 1 = on; BRIGHTNESS: 0..100 percent) |
| 6 | u8 | pattern_id (PLAY_PATTERN): 0 chase, 1 blink all, 2 RGB cycle, 3 heartbeat, 4 binary counter, 5 breathe (7 colours, one fade up and down per step), 6 unicorn vomit (drifts round the colour wheel, 6 steps per turn) |
| 7 | u8 | repeat (0 = forever) |
| 8 | u16 | step_count (PLAY_SEQUENCE) |
| 10 | u16 | period_ms (PLAY_PATTERN step period; 0 = default: 200, or 2000 for patterns 5 and 6) |
| 12 | {u16 led_bits, u16 duration_ms}[step_count] | steps |

LED map:
- LED1..3 = RGB LED D2 (R, G, B)
- LED4..6 = RGB LED D11
- LED7..9 = RGB LED D12

The exact colour order per LED follows the schematic; the UI labels them
LED1..LED9.

### H7_DAC_COMMAND (32 B)
`u8 version, u8 channel (1|2), u8 waveform (0 off, 1 DC, 2 sine, 3 square,
4 triangle, 5 sawtooth), u8 reserved, f32 amplitude_v (peak), f32 offset_v,
f32 frequency_hz, f32 duty (0..1, square)`. Bytes 20..31 are reserved.

The output is clamped to 0..3.0 V (VREF+) at the DAC pin.

### H7_CAPTURE_COMMAND (32 B)
| off | type | field |
|---|---|---|
| 0 | u8 | version |
| 1 | u8 | op: 1 start, 2 stop, 3 report status |
| 2 | u8 | channel_mask (0 = config default) |
| 3 | u8 | flags: b0 to SD, b1 stream to host, b7 use config defaults for flags |
| 4 | u32 | sample_rate_hz (0 = config default) |
| 8 | u32 | duration_ms (0 = until stop) |
| 12 | u32 | stream_decimation (1 = every frame) |
| 16 | char[16] | label (NUL-padded, informational) |

### H7_CONFIG_SET (64 B)
Same layout as H7_CONFIG. The board validates the fields, applies them,
persists them, and answers with H7_CONFIG.

### H7_SYSTEM_COMMAND (16 B)
`u8 version, u8 op, u8 reserved[14]`. Ops:
- 1 reboot
- 2 reboot into bootloader recovery
- 3 send status now
- 4 send config now
- 5 restore default config
- 6 remount SD
- 7 confirm the running image now (LaunchCore)

## 4. OTA over SEDSnet (P2P stream, board port 4510)

The host binds a stream port in 49152..65535 and calls
`open_p2p_stream_to_hostname("H7", 4510, src_port)`. It sends one request at a
time and waits for its response.

Requests:
| op | payload | meaning |
|---|---|---|
| 0x05 STATUS | — | query slots/versions |
| 0x01 BEGIN | `u32 total_len, u8 kind` | kind 0 = application image (`.launchcore.img` linked for the inactive slot), 1 = LaunchCore bundle (`.lcbundle`): a bootloader, or a bootloader and an application for the inactive slot |
| 0x02 CHUNK | `u32 offset, data[1..448]` | offset == expected_offset, multiple of 32; data length multiple of 32 except the final chunk |
| 0x03 FINISH | — | validate and arm; the board resets ~500 ms after an OK response |
| 0x04 ABORT | — | abandon |

Response (32 B):
`u8 op|0x80, u8 status, u16 reserved, u32 expected_offset, u32 max_chunk,
u8 active_slot, u8 target_slot, u8 bootloader_copies, u8 reserved, u32 target_slot_base,
u32 active_app_version, u32 bootloader_version, u32 reserved`

`bootloader_copies`: 0 = one bootloader in sector 0 and no first stage (it
cannot take a bootloader of version 5 or newer over USB), 1 = copy A runs,
2 = copy B runs, +4 while that copy is on trial.

Status codes:
- 0 ok
- 1 bad message
- 2 bad state
- 3 bad offset
- 4 no space
- 5 storage error
- 6 bad image
- 7 internal
- 8 image linked for the wrong slot (send the other variant)

Application images are position dependent because they execute in place
from HyperFlash. The build produces `H7-Prototype.slotA.launchcore.img` and
`H7-Prototype.slotB.launchcore.img`. The host calls STATUS and sends the
variant whose header `slot_base_addr` equals `target_slot_base`. The board
also checks that header on the first chunk and rejects a mismatch with status
8.

After reset the bootloader validates the pending slot (CRC32 + SHA-256) and
boots it. The application confirms itself (App/Inc/boot_confirm.h) on the
first of: system op 7; the ground link being up (a host command reached the
H7 endpoint, the port is open, the telemetry thread is alive, and at least
5 s of uptime); or 10 s of healthy running. Until then the image is an
unconfirmed trial and OTA BEGIN/STATUS report no target slot (`target_slot`
0xFF; BEGIN answers bad state), because the other slot holds the confirmed
fallback. Three unconfirmed boots roll back to the previous slot.

A combined bundle carries a bootloader and an application for the inactive
slot. The board takes it apart while it arrives: the application goes to the
slot, the bootloader to the staging area in internal flash. FINISH checks both
and arms them together, so a damaged part stops the whole update. After the
reset the bootloader updates itself, resets, and starts the new application on
trial. If the bootloader in the bundle is not newer, only the application is
installed. The host builds the bundle from the `.seds` package for the slot the board
asks for. Firmware from before this answers BEGIN with status 4: install the
application first.

The bootloader part is staged in internal flash and applied by the running bootloader on the next
reset, from RAM. It requires `bootloader_version` greater than the running
bootloader's. A signing bootloader also requires an Ed25519 signature (over
the bootloader's SHA-256, version and size) by a key in its table, checked
before anything is erased; a no-sign bench bootloader accepts an unsigned
bundle (signature size 0). See [flight-keys.md](flight-keys.md). A power loss
while the bootloader rewrites itself needs an ST-Link to recover.

## 5. Bootloader recovery (SWD, USB, or USART2 at 115200 8N1)

The bootloader listens on all of them and answers on the one the request came from.
USB (J12, a serial port with ID 1209:0002, `Bootloader/usb_serial.c`) is only
there while the bootloader waits in recovery, not in the 300 ms after a reset.
Over SWD the bytes pass through two rings in DTCM at 0x2001E000 (SEGGER RTT
layout, `Bootloader/swd_link.h`), which the host (`tools/swd_link.py`) reads and
writes through OpenOCD while the CPU runs. The bootloader removes them before it
starts the application, so the host never writes into application memory.

The ActuatorBoard26 "LCRP" protocol:
- Frame: `u32 magic 0x5052434C, u8 version 1, u8 opcode, u16 length, u32 offset, u32 crc32`, then the payload.
- The CRC32 covers the first 12 header bytes, then the payload.
- Opcodes (revision 1): INFO 1, BEGIN 2 (offset = image size), DATA 3 (offset must equal expected; multiple of 16 except the last), FINISH 4, ABORT 5, RESET 6.
- Revision 2 (LaunchCore 3.0, same frame format): CAPS 7 (revision, bootloader version, signing mode and key ids, slot A base, write alignment, provisioning size, device UID), PROV_BEGIN 8 / PROV_DATA 9 / PROV_COMMIT 10 (send a provisioning record), PROV_STATUS 11 (its sequence and SHA-256 only; no command reads the record back). FINISH can ask the bootloader to stay in recovery so provisioning can follow.
- Responses use `opcode | 0x80`. The header `offset` field carries the status. The INFO payload is `{u32 expected_offset, u32 slot_a_size}`.
- New statuses: SIGNATURE 7, ROLLBACK 8 (provisioning sequence not newer), DEVICE 9 (record bound to another MCU UID).
- Host side: LaunchCore's `tools/launchcore_flash.py` (`./build.py flash`) and `tools/launchcore_recover.py` (`--caps`, `--provision`, `--provision-status`).

Recovery always installs a slot-A-linked image. The bootloader enters
recovery when:
- the metadata is blank or invalid,
- no valid slot exists,
- the app requested it (system op 2), or
- the host sends a valid INFO frame within 300 ms of reset.
