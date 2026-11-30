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
   - If not, try the other CR0 latency code for the 512 Mb die. 7 clocks is `0x8F2F`; also change `RAM_TACC` in `Bootloader/hyperbus.c` and `OCTOSPI2.AccessTime` in `tools/gen_ioc.py`.
4. **Recovery.**
   - Run `./build.py flash --stage app`.
   - The VCP should show LCRP responses, and slot A gets written.
   - The board then boots the app: the LEDs go off and USB enumerates as "H7 Prototype".
5. **USB + SEDSnet.** Run `h7-ui status --port /dev/cu.usbmodem…`, then the GUI.
6. **A/B OTA.**
   - Run `./build.py ota`.
   - Watch `g_hyperflash_stats` (pages, erase slices, timeouts) and confirm the board comes back on slot B.
   - Erase suspend/resume is what keeps the app responsive during the 256 KiB erases. If `erase_timeouts` rises, increase `ERASE_SLICE_US` in `App/Src/hyperflash_app.c`.
7. **SD card.** Check the card-detect polarity on PG2 (see `App/Src/sd_logger.c`) and a capture to SD.
8. **Bootloader OTA.** Rebuild with `--bootloader-version 3`, then send the bundle from the UI. Keep an ST-Link attached for this test.
9. **Watchdog.** It is on by default (IWDG1, 4 s). For a debugging session where you halt the core, use `./build.py build --no-watchdog`.
