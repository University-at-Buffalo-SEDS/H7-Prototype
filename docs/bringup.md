# First-board bring-up checklist

Everything below was designed from the schematic and the datasheets and has been
checked by building and host testing only. On the first board, go in this order:

1. **Power and clocks.**
   - Flash only the bootloader (`./build.py flash --stage bootloader`).
   - With a debugger, check `SystemCoreClock == 520000000` and `PWR->CR3` (SMPSEN set, LDOEN clear).
   - The schematic wires direct SMPS: VLXSMPS → L1 → VFBSMPS/VCAP/VDDLDO. A wrong supply setting locks the part until a power cycle; recover by connecting under reset.
2. **HyperFlash probe.** Inspect `g_hb_flash` in the bootloader:
   - `probed=1`
   - `id = {0x0034, 0x006A, 0x001A}`
   - `cmd_lo_index` and `variable_latency` show which of the four probe combinations worked.

   If none worked:
   - Check FLASH_RESET# (PF14) is high.
   - Check the 52 MHz clock (OCTOSPI1 prescaler 5 on 260 MHz HCLK).
   - The flash expects 16 latency clocks by default (CFR1 MEMLAT = 1011b).
3. **HyperRAM.** `g_hb_ram.ok=1` means CR0 = 0x8F1F (6-clock fixed latency) was written and the memory test passed.
   - If not, try the other CR0 latency code for the 512 Mb die. 7 clocks is `0x8F2F` with tacc 7.
   - LaunchCore's template hard-codes `HB_RAM_PARAMS_IS66WVH64M8`, so that change needs a board-owned copy of the template's `external_ram.c` passing custom `hb_ram_params_t`. Also change `OCTOSPI2.AccessTime` in `tools/gen_ioc.py`.
   - `g_h7_mx_init_errors` and `g_h7_clock_status` (`Bootloader/board_port.c`) show whether the CubeMX OCTOSPI init or the clock setup failed.
4. **Recovery.**
   - Run `./build.py flash --stage app`.
   - The VCP should show LCRP responses, and slot A gets written.
   - The board then boots the app: the LEDs go off and USB enumerates as "H7 Prototype".
5. **USB + SEDSnet.** Run `h7-ui status --port /dev/cu.usbmodem…`, then the GUI.
6. **A/B OTA.**
   - Run `./build.py ota`.
   - Watch `launchcore_xip_writer_stats()` (pages, erase slices, timeouts) and confirm the board comes back on slot B.
   - Erase suspend/resume is what keeps the app responsive during the 256 KiB erases. If `erase_timeouts` rises, raise `LAUNCHCORE_XIP_ERASE_SLICE_US` (default 2000) in `Bootloader/board_launchcore_config.h`.
7. **SD card.** Check the card-detect polarity on PG2 (see `App/Src/sd_logger.c`) and a capture to SD.
8. **Bootloader OTA.** Rebuild with `--bootloader-version 3`, then send the bundle from the UI. Keep an ST-Link attached for this test.
9. **Watchdog.** It is on by default (IWDG1, 4 s). For a debugging session where you halt the core, use `./build.py build --no-watchdog`.
