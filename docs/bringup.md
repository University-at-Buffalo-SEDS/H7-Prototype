# First-board bring-up checklist

Everything here was designed from the schematic and datasheets and checked by
building and host testing only. Do the steps **in this order** on the first
board, and stop at the first step whose *stop and report* condition is met:
report the step, the command, its full output and the values read.

The handoff listed seven checks (a–g). They appear below in the order the
hardware allows. The application has to be installed through recovery (e)
before its boot-info (b) can be checked:

| Step | Handoff item | What it proves |
|---|---|---|
| 0 | | Tools, builds, option bytes as shipped |
| 0b | | The board's hardware, part by part, with the test firmware |
| 1 | (a) | Supply, clock tree, OCTOSPI init, HyperFlash/HyperRAM probes in the bootloader |
| 2 | (e) | LCRP recovery over SWD (or USART2) installs slot A |
| 3 | (b) | The app receives the bootloader's boot-info (HyperRAM/HyperFlash OK) |
| 4 | (c) | The app executes in place from slot A; an OTA writes slot B |
| 5 | (d) | Erasing slot B while running from A stalls nothing and never trips IWDG1 (4 s) |
| 6 | (f) | Trial boot: a crashing image rolls back, a good image confirms |
| 7 | (g) | Bootloader self-update from a bundle (riskiest, last, SWD attached) |
| 8 | | SD card, watchdog, protection decisions |

Conventions:

- `CLI` is `STM32_Programmer_CLI` from STM32CubeCLT/CubeProgrammer.
  `./build.py` finds it on `PATH`, through `$STM32_PROGRAMMER_CLI`, or in the
  standard install locations.
- An ST-Link V2 is enough (P6: 2 SWDIO, 3 SWCLK; P5: 3 GND; 3V3 only with ST's
  own probe, see [hardware-tests.md](hardware-tests.md)): flashing and the
  hardware tests use SWD only, with OpenOCD 0.12 or newer. With a serial port on
  USART2, `--link uart` uses that instead.
- Device paths are Linux ones: `/dev/ttyACM0` for an ST-Link V3 VCP (wired to
  the board's USART2 header P5/P6, PD5/PD6), and `/dev/ttyACM1` for the
  board's own USB CDC port. On macOS they are `/dev/cu.usbmodem…`.
  `h7-ui ports` marks the board's port.
- `h7-ui` is `ui/target/release/h7-ui`. `./build.py ota` builds it on first
  use.
- **Live reads.** Run `./build.py symbols` (or `--release`) after every build.
  It prints the address of each variable named below, with a ready-made
  `CLI -c port=SWD mode=HOTPLUG -r32 <addr> <len>` command. HOTPLUG attaches
  without resetting or halting the core, so IWDG1 keeps being fed. Save a
  read's output to a file and decode it with
  `./build.py decode {bootinfo|xipstats|hbflash|hbram} <file>`. The addresses
  change with every build, so always take them from the build that is
  flashed.
- **Halting the core** under GDB (OpenOCD `openocd -f interface/stlink-dap.cfg
  -f target/stm32h7x.cfg`, or CubeCLT's `ST-LINK_gdbserver`, then
  `arm-none-eabi-gdb <elf> -ex "target extended-remote :3333"`). Once the app
  has started IWDG1, a halt longer than 4 s resets the board. Before halting,
  freeze the watchdog with `set *(unsigned int *)0x5C001054 |= 0x40000`
  (DBGMCU_APB4FZ1.DBG_IWDG1), or use a `./build.py build --no-watchdog` image.

## 0. Before power: tools, builds, option bytes

1. Run `./build.py test`. Expect `OK` and `[OK] All tests passed.`
2. Run `./build.py build`, then `./build.py build --release --encryption`.
   Both must finish with all eight artifacts listed as `[OK]`.
3. Run `./build.py symbols`. Every row must be `[OK]`, none `not found`.
4. Plug in the ST-Link and power the board from the bench supply: 6 V on J13,
   never above 10 V ([hardware-tests.md](hardware-tests.md)). Set the
   current limit to about 300 mA for the first power-up, and note the idle
   current. The current figures in this checklist are estimates; adjust them
   once one board has been characterised.
5. Run `CLI -c port=SWD mode=UR`. Expect `Device ID : 0x483`.
6. Read the option bytes. Both commands only read:

   ```sh
   CLI -c port=SWD mode=UR -ob displ > ob-displ.txt
   CLI -c port=SWD mode=UR -r32 0x5200201C 0x28 > ob-regs.txt
   ./build.py protect --decode OPTSR=0x<word at 0x5200201C> --decode WPSN=0x<word at 0x52002038>
   ```

   Expect `RDP 0xAA = level 0`, `WRP sectors: none`, PCROP area disabled,
   secure area disabled, and SECURITY clear. Write down the BOR level and the
   field names that `-ob displ` prints for write protection. That settles the
   unconfirmed `nWRP0` name in [flash-protection.md](flash-protection.md).

**Stop and report if:**

- the supply current exceeds 200 mA with no firmware;
- there is no device ID, or it is not 0x483;
- RDP is not 0xAA;
- any write protection, PCROP area or secure area is set.

## 0b. Test the hardware by itself

Before any of the firmware below, run the stand-alone hardware tests
([hardware-tests.md](hardware-tests.md)). They name the faulty part or pin,
which the steps below cannot.

```sh
./build.py hwtest --h7 --run     # MCU, clocks and supply first
./build.py hwtest --all --run    # then everything that needs no wiring
```

**Stop and report if** the result is `FAIL`. The test firmware replaces the
bootloader; step 1 puts it back.

## 1. (a) Power, clocks and HyperBus probes, bootloader only

```sh
./build.py flash --stage bootloader
```

Expected output, in this order:

- `[OK] Connected to STM32H735 (device ID 0x483)`
- CubeProgrammer's `Download verified successfully`
- `[OK] Bootloader programmed at 0x08000000 and verified; target reset.`

The metadata sectors (1–2) are now erased, so the bootloader stays in LCRP
recovery and keeps running. Its variables can be read live.

| Check | How | Expected | If it fails, look at |
|---|---|---|---|
| Clock init | HOTPLUG read of `g_h7_clock_status` (u32) | `0` | `1`: PLL1/HSE failed and the clock is still on HSI. Check the 25 MHz HSE-bypass oscillator on PH0 and its enable/supply (the template uses `LAUNCHCORE_STM32H7_CLOCK_H7_PROTOTYPE`: M5 N104 P1, 520 MHz). `2`: the bus clock switch failed (VOS0 not ready: PWR). |
| CubeMX init | `g_h7_mx_init_errors` (u32) | `0` | `MX_OCTOSPI1_Init` / `MX_OCTOSPI2_Init` in `Core/Src/octospi.c` failed (HAL_OSPI_Init, HAL_OSPIM_Config, HAL_OSPI_HyperbusCfg). Check the OCTOSPI kernel clock. |
| Core clock | `SystemCoreClock` | `0x1EFE9200` (520000000) | Same as the clock init row |
| Supply mode | `-r32 0x5802480C 4` (PWR_CR3) | bit 2 SMPSEN = 1, bit 1 LDOEN = 0 | The schematic wires direct SMPS (VLXSMPS → L1 → VFBSMPS/VCAP/VDDLDO). A wrong supply setting locks the part until a power cycle. Recover by connecting under reset: `CLI -c port=SWD mode=UR reset=HWrst`. |
| Clock source | `-r32 0x58024410 4` (RCC_CFGR) | bits [5:3] SWS = 3 (PLL1) | Same as the clock init row |
| HyperFlash probe | read `g_hb_flash` (56 B), then `./build.py decode hbflash <file>` | `probed 1`, `id {0x0034, 0x006A, 0x001A}`, `id_ok True` | `cmd_lo_index` / `variable_latency` show which of the four probe combinations worked. If none worked: FLASH_RESET# (PF14) must be high; the HyperBus clock must be 52 MHz (OCTOSPI1 prescaler 5 on the 260 MHz HCLK); the flash defaults to 16 latency clocks (CFR1 MEMLAT = 1011b). |
| HyperRAM | read `g_hb_ram` (8 B), then `./build.py decode hbram <file>` | `ok 1`, `cr0 0x8F1F` (6-clock fixed latency, memory test passed) | RAM_RESET# (PD13); OCTOSPI2 pins; then the CR0 latency. The part is IS66WVH64M8DBLL-166B1LI (schematic), which matches the template's `HB_RAM_PARAMS_IS66WVH64M8`. To try 7 clocks (`0x8F2F`, tacc 7) you need a board-owned copy of the template's `external_ram.c` passing a custom `hb_ram_params_t`, plus `OCTOSPI2.AccessTime` in `tools/gen_ioc.py`. |

The LCRP listener answers when `./build.py flash --stage app` starts (step 2).
With a serial port on USART2 it can also be checked by itself:

```sh
.venv/bin/python build/Debug/_deps/sedslaunchcore-src/tools/launchcore_recover.py /dev/ttyACM0 --caps
```

Expected (Debug, no-sign bench bootloader): `LCRP revision 2, bootloader
version 3, signing off (keys none), slot A 0x90040000, write align 16,
provisioning up to 1024 bytes, device UID <24 hex digits, zero padded>`. A
Release or flight bootloader reports `signing on` and the team key's id.

**Stop and report if:**

- either counter is non-zero;
- `SystemCoreClock` is not 520 MHz;
- PWR_CR3 shows LDO mode;
- `g_hb_flash.probed` or `g_hb_ram.ok` is not 1;
- `--caps` gets no answer;
- the supply current is above about 250 mA.

## 2. (e) LCRP recovery installs slot A

```sh
./build.py flash --stage app --no-build
```

build.py writes the board profile `build/Debug/h7-prototype.flash.json` and
runs LaunchCore's flash tool with `--stage app,verify`. Add `--dry-run` to see
every step first. LaunchCore reads CAPS, then checks the image's signing
state against the bootloader before it sends anything. It refuses an image
linked for the wrong slot.

Expected output:

- `LCRP revision 2, bootloader version 3, signing off …` (the CAPS line);
- `stage 2: H7-Prototype.slotA.launchcore.img v1.0.0, <n> bytes, UNSIGNED …`
  and a warning that a no-sign bench bootloader checks no signatures;
- a progress bar. Over USART2 it runs at about 11 KiB/s, so the Debug image
  (about 900 KB) takes roughly 80 s; the speed over SWD is not measured yet. The bar pauses for about a second at every 256 KiB boundary:
  the lazy erase of the next sector;
- `application installed and validated by the bootloader`, then
  `board reset into the application`.

With `--provision-e2e <secret>` the tool also stores a provisioning record
(the vehicle's SEDSnet E2E key) and checks its digest before the reset; see
[flight-keys.md](flight-keys.md).
- `[OK] Application installed in slot A; the board is booting it.`

The board then boots the app: the LEDs go off and USB enumerates as "H7
Prototype" (`h7-ui ports` shows it with `*`).

If something fails:

- `refusing image`: the image is linked for the wrong slot; rebuild.
- No answer within 30 s:
  - check the SWD wires (P6 pins 2 and 3, GND on P5 pin 3; with `--link uart`: P5/P6, PD5 TX, PD6 RX, AF7);
  - make sure no other program uses the ST-Link or the serial port;
  - check the bootloader is still in recovery (step 1);
  - retry with `--manual-reset`.
- `recovery failed: …` with a status: LaunchCore `docs/recovery_protocol.md`
  lists the codes.

**Stop and report if:**

- the upload fails twice;
- validation fails;
- the board does not enumerate on USB within 10 s of `image validated`.

## 3. (b) Boot-info hand-off reaches the app

The bootloader writes a 96-byte boot-info block at 0x20000000 (DTCM) just
before it jumps. The app reads it once (`App/Src/h7_boot_info.c`).

| Check | How | Expected | If it fails, look at |
|---|---|---|---|
| Block valid | `CLI -c port=SWD mode=HOTPLUG -r32 0x20000000 0x60 > bi.txt`, then `./build.py decode bootinfo bi.txt` | `magic_ok True`, `crc_ok True`, `version 1.0`, `bootloader_version 3` | A debugger that loaded the app directly, without the bootloader, leaves no block. The app then runs without HyperRAM (32 KiB fallback heap) and without the XIP writer. |
| `h7_boot_info_valid()` | Same block. In GDB (watchdog frozen): `p h7_boot_info_valid()` | `true` | `launchcore_boot_info_read()` status: magic, CRC or version |
| `h7_boot_hyperram_ok()` | `hyperram_ok True`; `h7-ui status --port /dev/ttyACM1`: Flags include `HyperRAM OK` | `true` | Step 1 HyperRAM row. `h7-ui status` "HyperRAM heap free" is near 0 when it failed. |
| `h7_boot_hyperflash_ok()` | `hyperflash_ok True`; Flags include `HyperFlash OK`; `s_hyperflash_ok` = 1 | `true` | Step 1 HyperFlash row. `board_tag_ok` must be `True` (tag "H7HB"), or `hb_flash_adopt` has no probe results. |
| Hand-off details | the same decode | `booted_slot A`, `xip True`, `slot_base 0x90040000`, `vector_table 0x90040400`, `confirmed True` (recovery installs a confirmed image) | `docs/boot_info.md` in LaunchCore |

**Stop and report if:**

- the block does not decode with `magic_ok` and `crc_ok`;
- `h7-ui status` lacks `HyperRAM OK` or `HyperFlash OK`.

## 4. (c) Executing in place from slot A; an OTA writes slot B

1. Read the active vector table: `CLI -c port=SWD mode=HOTPLUG -r32 0xE000ED08 4`
   (SCB_VTOR). Expect `90040400`.
2. Run `h7-ui status --port /dev/ttyACM1`. Expect `Active slot A`,
   `App version 1.0.0`, `Bootloader 3`, and Flags without
   `boot pending confirm`.
3. Build a new version and send it:

   ```sh
   ./build.py build --app-version 1.0.1
   ./build.py ota --port /dev/ttyACM1
   ```

   h7-ui reads STATUS first and sends the variant linked for the reported
   target slot: `slotB.launchcore.img`, target base 0x91040000.

   Expected output:

   - `board: slot A app 1.0.0 bootloader 2`
   - `sending …slot B…`
   - progress
   - FINISH ok; the board resets about 500 ms later
   - `update verified: slot B 1.0.1 (confirms itself once the link is up, 5-10 s)`
4. Check the result:

   - `h7-ui status` reports `Active slot B`, `Slot B 1.0.1`.
   - VTOR reads `91040400`.
   - `h7-ui monitor --port /dev/ttyACM1` shows
     `boot confirmed (slot B, ground link up)` within about 5 s of the board
     coming back with the host connected.

If something fails:

- STATUS shows `target_slot 0xFF` (OTA "no target"): the running image is
  still an unconfirmed trial. Wait for `boot confirmed`, or send system op 7.
- BEGIN `bad state`: same cause as above.
- `wrong slot`: the package's images are swapped.
- `storage`: see step 5.

**Stop and report if:**

- the OTA fails twice;
- the board comes back on slot A without a rollback reason;
- VTOR does not match the active slot.

## 5. (d) Erasing slot B does not stall slot A or trip IWDG1

The application erases each 256 KiB slot-B sector lazily, right before the
first write. It erases in suspend/resume slices of
`LAUNCHCORE_XIP_ERASE_SLICE_US` (2000 µs by default), with interrupts masked,
running from ITCM. Between slices, `launchcore_xip_yield()` sleeps one
ThreadX tick.

Run this step during the OTA of step 4, or during a second OTA (1.0.2, back to
slot A).

1. Power-cycle first, so that RCC_RSR only holds the power-on flags. RCC_RSR
   flags are sticky, and the bootloader never clears them.
2. In one terminal, poll the writer statistics while the transfer runs. The
   board resets after FINISH and the counters are lost, so the last read
   before the reset is the final one:

   ```sh
   while true; do CLI -c port=SWD mode=HOTPLUG -r32 <s_stats addr> 0x14 | grep '^0x'; sleep 1; done
   ```

   Decode one saved read with `./build.py decode xipstats <file>`. The fields are
   `launchcore_xip_writer_stats()`.
3. In another terminal, run `h7-ui monitor --port /dev/ttyACM1`, and watch
   the `H7_STATUS` lines.

| Check | Expected | If not |
|---|---|---|
| `erase_timeouts` | 0 | An erase did not finish within 12 s. The slices may be too short to make progress against suspend/resume overhead: raise `LAUNCHCORE_XIP_ERASE_SLICE_US` in `Bootloader/board_launchcore_config.h` (try 4000) and rebuild both images. |
| `program_errors` | 0 | A HyperFlash program error, or a verify through the mapped window failed. Check the HLCR/latency adopted from the boot facts (step 3 `board_tag_ok`). |
| `sectors_erased` | ceil(image / 256 KiB): 4 for both the Debug and the Release image | Lazy erase / routing (`App/Src/h7_storage_driver.c`) |
| `erase_slices_max` | About 400 at 2000 µs, for a sector erase of about 0.8 s | Far higher means slow erases or a too-short slice |
| `pages_programmed` | ceil(image / 512): about 1800 for Debug | |
| Telemetry | `H7_STATUS` keeps arriving at the configured period (1 s by default) with no gap over 2 periods; USB never drops | A slice too long for the USB/telemetry latency: lower `LAUNCHCORE_XIP_ERASE_SLICE_US` (try 1000) and check `erase_timeouts` stays 0 |
| No watchdog reset | After the OTA, `h7-ui status` "Reset reason" shows `SFTRST` (the post-FINISH reset) but **not** `IWDG1`. Bit 26 of RCC_RSR (`-r32 0x580244D0 4`) is clear. | The telemetry thread stopped making progress for more than 3 s (`g_telemetry_heartbeat` stopped), so IWDG1 (4 s) fired. Capture `s_stats` and the last log lines. |

**Stop and report if:**

- IWDG1 is set;
- `erase_timeouts` or `program_errors` is non-zero;
- telemetry stops for more than 2 s during the transfer.

## 6. (f) Trial boot and rollback

A new image boots as a trial. `App/Inc/boot_confirm.h` confirms it on the
first of:

- system op 7;
- link up: a host command reached the H7 endpoint, the port is open, the
  telemetry thread was alive within 1 s, and uptime is at least
  `BOOT_CONFIRM_LINK_MIN_MS` (5 s);
- 10 s of healthy running.

Three unconfirmed boots roll back to the confirmed slot.

**Bad image.** Build an image that resets itself 3 s after boot, before it
can confirm. Then send it over OTA:

```sh
./build.py build --app-version 1.0.98 --test-crash-after-ms 3000
./build.py ota --port /dev/ttyACM1
```

The build prints `ROLLBACK TEST IMAGE`. `--flight` refuses this option.

Expected:

1. The board boots the new slot.
2. `h7-ui monitor` shows `H7_TEST_CRASH_AFTER_MS: simulated crash before confirm`.
3. The board resets, and this repeats three times in all.
4. The bootloader marks that slot bad and boots the confirmed image.

Check the result:

- `h7-ui status`: active slot = the previous slot, app = the previous
  version, no `boot pending confirm`.
- The boot-info decode: `confirmed True`, `trial False`.
- `boot_attempts`, while the test runs, shows 1, 2, 3.
- `s_boot_confirmed` stayed 0 on the crashing image.

**Good image.**

```sh
./build.py build --app-version 1.0.99
./build.py ota --port /dev/ttyACM1
```

Check, with the host connected:

- `boot confirmed (slot X, ground link up)` appears about 5 s after the boot;
- `s_boot_confirmed` = 1;
- `boot pending confirm` disappears from the status flags.

Then repeat with USB unplugged right after FINISH. Plug it back in after 15 s:
the image must have confirmed through the fallback, and the log shows
`(slot X, 10 s healthy)`.

**Metadata, if needed.**

```sh
CLI -c port=SWD mode=HOTPLUG -u 0x08020000 0x100 md0.bin
CLI -c port=SWD mode=HOTPLUG -u 0x08040000 0x100 md1.bin
python3 build/Debug/_deps/sedslaunchcore-src/tools/metadata_decode.py md0.bin
```

The copy with `crc_ok: True` and the higher `sequence` is current.

**Stop and report if:**

- the crashing image is ever reported as confirmed;
- the board does not roll back after the third crash;
- a good image does not confirm within 10 s.

Rebuild without the test option afterwards: build.py always passes
`-DH7_TEST_CRASH_AFTER_MS`, so a plain `./build.py build` turns it off again.

## 7. (g) Bootloader self-update, last, with SWD attached

This is the riskiest step. The bootloader erases sector 0 and rewrites itself
from RAM, which takes a few hundred milliseconds. A power loss in that window,
or a bad image, leaves no bootloader, and only SWD can recover the board.

**Prerequisites:**

- steps 0–6 passed;
- the board is on the bench supply, not on USB power alone;
- the ST-Link is attached and `CLI -c port=SWD mode=HOTPLUG` connects;
- RDP is level 0 and there is no WRP (step 0).

**Back up first** (read only):

```sh
CLI -c port=SWD mode=HOTPLUG -u 0x08000000 0x20000 bl-v3-backup.bin
CLI -c port=SWD mode=HOTPLUG -u 0x08060000 0x40000 persist-backup.bin
```

Run this step on a **signing** bootloader, so the signature check is part of
the test: `./build.py flash --release` (Release builds sign with the team key
and ask for its passphrase once). `--caps` must say `signing on`.

**Negative tests first.** Neither one erases sector 0.

1. *Wrong key.* Make a throwaway key file and build a version 4 bundle with it:

   ```sh
   mkdir -p /tmp/h7-wrong
   .venv/bin/python build/Release/_deps/sedslaunchcore-src/tools/launchcore_keys.py new --key-file /tmp/h7-wrong/wrong.lckey
   ./build.py build --release --bootloader-version 4 --signing-key /tmp/h7-wrong/wrong.lckey --public-key /tmp/h7-wrong/wrong.pub
   ./build.py ota --release --port /dev/ttyACM1 --bootloader
   ```

   The running bootloader checks the bundle's Ed25519 signature against *its
   own* key table (the team key) before it erases anything. Expect: the board
   boots the app, and `h7-ui status` still says `Bootloader 3`. The metadata
   records a failed bootloader update with the signature reason.
2. *Same version.* Run `./build.py build --release` (bootloader version 3,
   the team key), then `./build.py ota --release --port /dev/ttyACM1
   --bootloader`. Expect it to be refused, or ignored at the reset; the board
   stays at `Bootloader 3`.

**The update.**

```sh
./build.py build --release --bootloader-version 4
./build.py ota --release --port /dev/ttyACM1 --bootloader
```

The build ends with `sign_release: signed the bootloader in
H7-Prototype.bootloader.lcbundle (key id 0x…)`. The bundle is version 4,
signed with the team key.

Expected: the OTA finishes, and the board resets twice in quick succession:
once to apply the update, once into the new bootloader. The app comes back.
`h7-ui status` shows `Bootloader 4`, and the boot-info decode shows
`bootloader_version 4`.

Verify the flash contents:

```sh
CLI -c port=SWD mode=HOTPLUG -u 0x08000000 <size of build/Release/H7-PrototypeBootloader.bin> bl-readback.bin
cmp bl-readback.bin build/Release/H7-PrototypeBootloader.bin
```

**Stop and report if:**

- the board does not come back on USB within 30 s;
- the bootloader version did not change;
- `cmp` differs;
- the LEDs and USB stay dead.

**Recovery if it bricks.** The board is at RDP 0 and sector 0 is either empty
or garbage.

1. Connect under reset, and mass-erase internal flash. Option bytes are kept.

   ```sh
   CLI -c port=SWD mode=UR reset=HWrst -e all
   ```

2. Put the calibration back before the app can write defaults:

   ```sh
   CLI -c port=SWD mode=UR -w persist-backup.bin 0x08060000 -v
   ```

3. Factory flash: the bootloader over SWD (this erases only the metadata),
   then the app over LCRP to slot A.

   ```sh
   ./build.py flash
   ```

   Or put back the exact previous bootloader with
   `CLI -c port=SWD mode=UR -w bl-v3-backup.bin 0x08000000 -v -rst`, then
   `./build.py flash --stage app --no-build`.

4. If SWD will not connect at all: power-cycle while holding NRST low, then
   connect with `mode=UR`. A wrong SMPS/LDO setting from a bad bootloader
   needs a full power cycle.

HyperFlash is untouched throughout. Once the metadata is gone, the bootloader
goes into recovery, and LCRP reinstalls slot A.

## 8. Remaining checks

- **SD card.** Check the card-detect polarity on PG2 (`App/Src/sd_logger.c`)
  and a capture to SD (`SD present`, `SD mounted` flags).
- **Watchdog.** IWDG1 (4 s) is on by default. For a debugging session that
  halts the core, use `./build.py build --no-watchdog`, or freeze it under the
  debugger as described in the conventions.
- **Brown-out.** Measure the 3V3 rail's worst-case droop, which sets the BOR
  level in [flash-protection.md](flash-protection.md) (decision D4).
- **Protection.** After everything above passes, see
  [flash-protection.md](flash-protection.md) for the option-byte plan
  (`./build.py protect` prints it as a dry run) and the decisions for Rylan.
  Flight images are signed with the team key and carry no E2E key; the key is
  provisioned at flash time: see [flight-keys.md](flight-keys.md).
