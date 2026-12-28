# H7 Prototype firmware

**Firmware design** · [SDD (PDF)](docs/H7-Prototype-SDD.pdf) · [Editable source](docs/sdd/README.md) · [Overleaf ZIP](docs/H7-Prototype-SDD-Overleaf.zip)

Firmware, bootloader, tooling and host UI for the **H7 Prototype** board
(schematic: `H7 Prototype FK.pdf`).

The board is an STM32H735IGK6 at 520 MHz with:
- 64 MB Infineon S26HL512T HyperFlash on OCTOSPI1
- 64 MB ISSI IS66WVH64M8 HyperRAM on OCTOSPI2
- micro-SD on SDMMC1
- 4 buffered ADC inputs
- 2 buffered DAC outputs (SMA)
- 3 RGB status LEDs: D2 breathes blue while the bootloader runs (never off); all three turn green once the application runs
- CAN-FD
- USB-C (CDC)
- UART4 and USART2 (ST-Link VCP header)

The board speaks SEDSnet over USB to the `h7-ui` host app. It follows the
conventions of the other SEDS boards: LaunchCore bootloader, SEDSnet,
ThreadX/USBX/FileX, CubeMX-generated drivers with board-owned code beside them.

```
./build.py build                       # bootloader + slot A/B app images + bootloader bundle + .seds (Release: signed)
./build.py flash                       # bootloader over SWD, then app (+ provisioning) through it; an ST-Link V2 is enough
./build.py ota --port /dev/cu.usbmodemXXXX   # OTA over USB/SEDSnet (A/B), uses ui/ CLI
./build.py test                        # host tests (no hardware)
./build.py hwtest --all --run          # test a new board's hardware first (docs/hardware-tests.md)
cd ui && cargo run --release           # host UI
```

## Architecture

```
internal flash (1 MiB)                    HyperFlash (64 MiB, XIP @ 0x90000000)
0x08000000 first stage (never changes) 128K 0x90000000 guard sector (never written)
0x08020000 metadata copy 0          128K  0x90040000 slot A  16 MiB  (vector table +0x400)
0x08040000 metadata copy 1          128K  0x91040000 slot B  16 MiB  (vector table +0x400)
0x08060000 persistent store         256K  0x92040000 free
0x080A0000 bootloader copy A        128K
0x080C0000 provisioning record      128K  HyperRAM (64 MiB @ 0x70000000)
0x080E0000 bootloader copy B        128K  16 MiB heap (malloc + SEDSnet TLSF), 48 MiB capture ring
```

The memory map lives in `Bootloader/board_config.h`. Linker scripts,
packaging and tests read it from there. The bootloader also compiles
LaunchCore's template `board_config.h`, and CMake fails if any value differs
between the two.

- **Bootloader**, from internal flash. It is almost entirely LaunchCore:
  - the core, the `stm32h7_external_basic` template (platform, storage routing, HyperRAM bring-up) and the STM32H7/HyperBus drivers in `bootloader/drivers/`;
  - plus `Bootloader/board_port.c` (clock config, CubeMX OCTOSPI init, LCRP over SWD, USB and USART2) and `Bootloader/board_launchcore_config.h`.

  It:
  - Brings up the full clock tree (direct SMPS, VOS0, 25 MHz TCXO → 520 MHz).
  - Configures and **probes** both HyperBus devices.
    - HyperFlash: command byte order and latency mode are proved by reading the Infineon ID.
    - HyperRAM: CR0 is written to 6-clock fixed latency, then checked with a memory test.
  - Validates the selected slot and maps both devices. A signing bootloader (Release/flight) checks CRC32, SHA-256 and the Ed25519 signature of the slot on every boot (verify-at-boot, on the CRC unit and HASH peripheral) and falls back to the other slot when a confirmed one fails.
  - Jumps to the application, which **executes in place** from HyperFlash.
  - Passes what it learned (memory status, probed HyperBus settings, bootloader version) to the application in LaunchCore's boot-info block, in the first 128 bytes of DTCM (`App/Src/h7_boot_info.c` reads it).
- **Application** (`App/`, plus CubeMX code in `Core/`, `USBX/`, `FileX/`, `AZURE_RTOS/`):
  - Uses ThreadX threads for telemetry, USB RX/TX, capture/streaming, SD logging and service.
  - Never re-initialises OCTOSPI or reprograms the clocks it runs from.
    - LaunchCore's `update_lib/src/system_xip.c` replaces CubeMX's `SystemInit`. It compiles the generated `system_stm32h7xx.c` with `SystemInit` renamed, so regeneration keeps working.
    - The OCTOSPI kernel clock is HCLK, not a PLL.
    - The IOC disables the generated `MX_OCTOSPIx_Init` calls.
  - D-cache and I-cache are on.
  - DMA buffers sit in SRAM1/2, which the MPU marks non-cacheable (`.dma_buffer`).
  - Big data goes in HyperRAM.
- **A/B updates in HyperFlash.** The app writes the *inactive* slot while executing from the active one.
  - The S26HL has no read-while-write, so every HyperFlash command sequence runs from ITCM with interrupts masked. This is LaunchCore's XIP flash writer, wired up in `App/Src/h7_storage_driver.c`.
  - A 512 B page program is one ~1 ms critical section.
  - A 256 KiB sector erase runs in ~2 ms slices, using erase suspend/resume so code keeps running between slices.
  - Every link runs LaunchCore's `check_section_isolation.py`. It fails the build if anything in `.itcm_text` could reach the HyperFlash.
  - Images are position-dependent, so the build links **two variants** (`slotA`/`slotB`). OTA sends the one for the inactive slot. No old firmware or delta is needed.

## LaunchCore version

`cmake/launchcore_fetch.cmake` pins LaunchCore to the `v4.2.0` release (`543945e`):

- Ed25519-signed images, bundles and provisioning records;
- a provisioning record in internal flash sector 6;
- LCRP revision 2;
- CRC-32 on the CRC unit and SHA-256 on the HASH peripheral, in both images;
- two bootloader copies behind the frozen first stage;
- every bootloader storage read guarded against a flash word torn by a power
  loss (`LAUNCHCORE_FLASH_TORN_BUS_FAULT 1`: the bus fault counts as damaged
  data, so the other metadata page or slot is used instead of a hard fault);
- a strict store write checks the older bank's history in one scan of each
  bank, not one whole-store read per older record (4.2.0; the bootloader does
  not use the strict writers and is unchanged).

To build against a checkout instead: `./build.py build --launchcore
../SEDSLauchCore`. Each build directory remembers it; `--launchcore pinned` goes back.

No local patches are carried. `mkimage.py` takes the vector count from each
slot's ELF and refuses a vector table that isn't aligned for VTOR.

Signing depends on the build mode ([docs/flight-keys.md](docs/flight-keys.md)):

- **Debug** builds a no-sign bench bootloader and unsigned images.
- **Release and `--flight`** build a signing bootloader. They sign both slot
  images and the bootloader bundle with the team key, LaunchCore's
  `keys/seds-signing.lckey`. The passphrase is asked once per build, unless it
  is stored with `launchcore_keys.py remember`.

## Fast functions

The application runs from HyperFlash. A function that runs often or must be quick
can run from the STM32's own memory instead, with one word in front of it:

```c
#include "launchcore/fast.h"

LAUNCHCORE_FAST static void process_half(...)        /* ITCM RAM: fastest */
```

Examples in use: `process_half` (`App/Src/capture.c`), `capture_ring_write`
(`App/Src/capture_ring.c`) and `link_crc32` with its table in DTCM
(`App/Src/link_framing.c`). `cmake/launchcore_h7.cmake` also moves the library's
`memcpy` and `memset`. The build prints how much ITCM is used. The macros, a Kalman
filter example and the set-up for another board are in LaunchCore's
`docs/fast_functions.md`. Generated interrupt handlers and HAL functions cannot carry
the macro: name them in `_h7_fast_functions` in `cmake/launchcore_h7.cmake`. The second macro, `LAUNCHCORE_FLASH_FAST`, needs a free
sector of internal flash; this board has none, they hold the two bootloader copies.

## Memory clocks

The bootloader starts HyperRAM and HyperFlash at 52 MHz, tries 86.6 MHz and keeps it
if the memory passes. It also tries 100 MHz, the most the STM32H735 is rated for. If
both memories pass that too, the bootloader and the application run at it, and the
application logs the clock ([docs/hardware-tests.md](docs/hardware-tests.md)).

The SD card runs at 50 MHz (High Speed) if it can, else at 25 MHz.

## Flashing (multi-stage)

ST-Link cannot program the HyperFlash (no external loader), so flashing happens in stages. `build.py flash` runs LaunchCore's `tools/launchcore_flash.py` with a board profile (`config/h7-prototype.flash.json` plus the layout from `board_config.h`, written to `build/<config>/h7-prototype.flash.json`):

1. **Bootloader**, over SWD with `STM32_Programmer_CLI`.
   - `build.py` checks the device ID (0x483) and writes `H7-PrototypeBootloader.bin` at 0x08000000.
   - It erases the LaunchCore metadata sectors so the bootloader enters recovery.
   - It then resets the target.
2. **Application**, through the bootloader's recovery protocol (LCRP).
   - Connection: the same SWD pins. OpenOCD moves the data through a buffer in RAM (`Bootloader/swd_link.h`), so an ST-Link V2, which has no serial port, is enough.
   - `--link usb` sends the application through the bootloader's own USB port on J12 (serial port 1209:0002, only there while the bootloader waits in recovery). With `--stage app` it needs no ST-Link: a running application is asked to reboot into recovery. The bootloader itself goes in over SWD once; later ones with `./build.py ota --bootloader`.
   - `--link uart` (or `--port`) uses USART2 on the P5/P6 header at 115200 baud instead, e.g. with an ST-Link V3 VCP.
   - LCRP CAPS reports the bootloader's signing mode and keys. The tool refuses an image the bootloader would refuse before it sends anything.
   - It streams `H7-Prototype.slotA.launchcore.img`; the bootloader writes slot A and validates it (CRC32, SHA-256, and the Ed25519 signature on a signing bootloader).
3. **Provisioning** (optional, `--provision-e2e <secret>`): a signed record with the vehicle's SEDSnet E2E key, bound to the MCU UID, stored by the bootloader in sector 6. Then the board resets into the application.

```
./build.py flash                         # all stages, over SWD
./build.py flash --stage bootloader [--erase-persist]
./build.py flash --stage app [--link uart | --port /dev/cu.usbmodemXXXX]
./build.py flash --flight --provision-e2e e2e-h7-prototype   # + the vehicle's E2E key
./build.py flash --dry-run               # print every SWD/LCRP step, touch nothing
```

The bootloader also enters recovery:
- when no slot is bootable,
- when the app requests it (UI → System → "Reboot to bootloader recovery"), or
- when a host sends a recovery INFO frame within 300 ms of reset.

So stage 2 also works as the unbrick path.

Requirements:
- `STM32_Programmer_CLI` (STM32CubeCLT or CubeProgrammer)
- OpenOCD 0.12 or newer (`brew install open-ocd`, `apt install openocd`), except with `--link uart`
- Python dependencies (`tools/requirements.txt`: pyserial plus LaunchCore's pinned `cryptography`, `argon2-cffi`, `keyring`) need no manual install:
  - On first use `build.py` creates `.venv` in the repo and installs them into it. It uses your system `uv` when that is on PATH. A failing uv (often an unwritable cache) is retried without its cache, then with the venv's pip; without uv it uses `python3 -m venv` + pip.
  - LaunchCore's signing, key and flash tools run in the same environment and never create a venv of their own.
  - It reinstalls only when `tools/requirements.txt` changes, and runs itself (plus CMake's Python steps) inside that environment.
  - `--no-venv` or `H7_NO_VENV=1` uses the current Python instead; `./build.py clean --venv` deletes the environment.
- the Arm GCC toolchain and Rust with the `thumbv7em-none-eabihf` target (SEDSnet is fetched and built by CMake)

## SEDSnet version

The firmware builds SEDSnet `main` (11.0.0 or later), fetched at configure;
`ui/` takes SEDSnet 11.0.0 from crates.io (`ui/Cargo.toml`;
`tests/test_tools_build.py` checks that the two use the same major version).
`ui/` builds SEDSnet without `batch-delta`, so it never sends batches either. Configure stops with a
message when the selected firmware source predates 11.0.0
(`cmake/prepare_sedsnet.cmake`), as a stale 10.x offline cache would.
SEDSnet 11's delta batching is off: the build sets `SEDSNET_BATCH_DELTA`,
`SEDSNET_BATCH_ZSTD` and `SEDSNET_ZSTD_WORKSPACE` off
(`cmake/sedsnet_fetch.cmake`) and `App/Src/h7_telemetry.c` sets
`batch_max_delay_ms = 0` in the runtime tuning, which it reads from the SDK
first so the fields 11.0.0 added keep their defaults. Frames and link
capability bits are those of SEDSnet 10.0.x.

## OTA over SEDSnet (USB)

Use the UI's Firmware tab, or the CLI:

```
./build.py ota --port /dev/cu.usbmodemXXXX                        # build/Debug/H7-Prototype.seds
ui/target/release/h7-ui ota --port /dev/cu.usbmodemXXXX H7-Prototype.seds
```

The tools look at the package and at the board and send what is needed: the
firmware, and the bootloader too when the package has a newer one that the board
can take. To choose yourself, use the buttons in the UI or `--application`,
`--bootloader` or `--combined`.

- `.seds` is the same package format for every SEDS board (LaunchCore
  `docs/seds_package.md`); the board's name is inside. These packages contain both slot images and the bootloader bundle, all signed (Release/flight) or all unsigned (Debug, for no-sign bench bootloaders). `manifest.json` records which.
- The image's version label comes from `./build.py build --app-version M.m.p`. A build without it gets `LAUNCHCORE_APP_VERSION` from CMakeLists.txt (1.0.0), never the last build's value; `--bootloader-version` works the same way with `H7_BOOTLOADER_VERSION`.
- The board resets into the new slot and the bootloader validates it.
- The app confirms itself once the ground link is up (a host command arrived, at least 5 s uptime), or
  after 10 s of healthy running (App/Inc/boot_confirm.h). Three unconfirmed boots roll back.

**Bootloader updates:**
- There are two bootloader copies, and a first stage of 700 bytes in sector 0 that starts one of them and is never updated (LaunchCore `docs/two_bootloader_copies.md`). An update goes into the copy that does not run.
- The new bootloader starts on trial. Once the app has confirmed itself, the new copy is the one that starts. After a crash, a hang (a watchdog ends it after about 32 s) or a power loss before that, the old copy starts again and the update counts as failed.
- It is accepted only if `H7_BOOTLOADER_VERSION` is higher than the running bootloader's version.
- A signing bootloader accepts it only with a valid Ed25519 signature by a key in its table (the team key); it checks before erasing anything. A no-sign bench bootloader accepts any bundle.
- Boards with bootloader 4 or older need `./build.py flash --release` with an ST-Link once. Settings are kept. Until then the tools send them only the firmware.

Protocol details: `docs/protocol.md`.

## Encryption

```
./build.py build [--key-file config/dev_e2e.key]
ui/target/release/h7-ui [--key-file config/dev_e2e.key]
```

SEDSnet end-to-end encryption (FORCE_ALL, key id 0x48370001) is on by default in the
firmware and in h7-ui. Both must have the same setting and key, or they cannot talk. To
turn it off: `./build.py build --no-encryption`, and `h7-ui --no-encrypt` or the
Encryption switch on the System page.
- The key comes from the board's provisioning record (`./build.py flash --provision-e2e <secret>`). Non-flight builds fall back to the compiled-in `config/dev_e2e.key` when the board has none; flight images contain no key (`App/Src/h7_e2e.c`).
- The firmware registers a native provider (`App/Src/sedsnet_hw_crypto.c`) running SEDSnet's HMAC-SHA256 stream/tag scheme on the H735 **HASH accelerator**.
- The host uses SEDSnet's software implementation of the same scheme with the same key.

## Flight builds

`./build.py build --flight` builds into `build/Flight`. It is always signed
with the team key, and the images carry no E2E key, which is provisioned at flash time. It
refuses `--no-sign`, `--key-file` and `--no-watchdog`. After the build it checks every
signature and scans the artifacts for the development key. Details, the passphrase, vehicle
secrets and rotation: `docs/flight-keys.md`. Bring-up order for a new board: `docs/bringup.md`. Option-byte
protection proposal: `docs/flash-protection.md`.

## Board functions (all from the UI)

| Function | Firmware | Message types |
|---|---|---|
| Live sensor readings (BUFFER1..4, calibrated V) | `capture.c` | H7_ADC_SAMPLES |
| Data capture: TIM6-triggered ADC → circular DMA → HyperRAM ring → host stream + SD files in large chunks | `capture.c`, `capture_ring.c`, `sd_logger.c` | H7_CAPTURE_COMMAND/STATUS, H7_ADC_BLOCK |
| LEDs: set, built-in patterns (also fading: breathe, unicorn vomit), custom sequences | `leds.c`, `led_sequencer.c` | H7_LED_COMMAND/STATE |
| DAC waveforms (DC/sine/square/triangle/saw), TIM2/TIM4 → DMA | `dac_out.c`, `dac_waveform.c` | H7_DAC_COMMAND/STATUS |
| DAQ config (rates, channels, gain/offset, SD chunk, ring size), persisted | `h7_config*.c` | H7_CONFIG(_SET) |
| Status (slot, versions, temps, heap, link stats, SD) | `h7_app.c` | H7_STATUS |
| Reboot / recovery / confirm / remount SD / defaults | `h7_app.c` | H7_SYSTEM_COMMAND |
| OTA (A/B app, bootloader) | `ota_stream.c` | P2P stream port 4510 |

## Regenerating with STM32CubeMX

`H7-Prototype.ioc` is the source of truth for pins, peripherals, clocks, DMA,
the MPU and middleware. It is generated reviewably by `tools/gen_ioc.py`, and
tests require the two to match. After an IOC change:

1. Open the `.ioc` in CubeMX and generate code with the CMake toolchain (or run CubeMX headless).
2. Run `python3 tools/apply_user_code.py`. This is a no-op normally, since the hooks live in USER CODE blocks.
3. Run `./build.py test` and `./build.py build`.

Regeneration rewrites `cmake/stm32cubemx/`, `Core/`, `USBX/`, `FileX/` and
`AZURE_RTOS/` outside USER CODE blocks. These files are board-owned and never
regenerated:
- `CMakeLists.txt`
- `cmake/*.cmake`
- `cmake/linker/*`
- `App/`
- `Bootloader/`

`tests/test_regeneration_safety.py` guards:
- the hooks,
- the init calls the app must not make (OCTOSPI1/2, SDMMC1, IWDG1),
- the IOC invariants (direct SMPS, OCTOSPI on HCLK, D-cache + non-cacheable DMA region, ADC DMA).

## Testing

`./build.py test` runs everything that needs no hardware:
- tools,
- pure-C modules compiled for the host,
- IOC/regeneration/schema/memory-map checks,
- the ITCM isolation check on built ELFs.

`cd ui && cargo test` covers the UI's codecs, deframer and an OTA end-to-end
against a fake board, both plain and encrypted.

**Not yet verified on hardware:**
- the HyperBus probing,
- erase suspend/resume timing,
- the SD card-detect polarity,
- the HyperRAM default latency (the bootloader overrides CR0 anyway).

Bring-up notes are in `docs/bringup.md`.
