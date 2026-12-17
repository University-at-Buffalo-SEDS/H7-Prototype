# Hardware tests

A small separate firmware (`HwTest/`) that tests the board itself before the
main firmware goes on. It is bare metal: no bootloader, RTOS, SEDSnet or
`h7-ui`. It uses the same CubeMX peripheral set-up as the application and the
same HyperBus drivers as the bootloader.

```sh
./build.py hwtest -h                  # lists every test
./build.py hwtest --h7 --run          # one part
./build.py hwtest --ram --flash --run # any combination
./build.py hwtest --all --run         # everything that needs no wiring
./build.py hwtest --all-sdmmc --run   # the same without the SD card test
./build.py hwtest --full --run        # every test, with the wiring below in place
```

Without `--run` it only builds `build/HwTest/H7-HwTest.bin`.

## Before you start

- Power the board through J13 (XT30) with 6 to 8.4 V, e.g. a bench supply at
  6 V. **Never above 10 V**: the surge clamp D13 (SMAJ10CA) starts to conduct
  just above 11 V, so a 12 V supply or a 3S battery can burn it. USB does not
  supply the board, and the LEDs run from the 5 V rail.
- Connect the ST-Link: SWDIO to P6 pin 2, SWCLK to P6 pin 3, GND to P5 pin 3, 4
  or 6. NRST (P6 pin 6) is optional. Whether to wire 3V3 (P5 pin 2) depends on the
  probe. ST's own ST-LINK/V2 (the box with the 20-pin connector) needs it: there
  it is an input that senses the board's voltage. On the small USB-stick clones
  the 3.3V pin is an output: leave it off, the board has its own supply.
  An ST-Link V2 is enough: the report comes over SWD too, through
  OpenOCD. No other program may use the ST-Link meanwhile.
- Without OpenOCD, wire a serial port to USART2 on P5/P6 and add `--link uart`.
- `--run` programs internal flash sector 0, so it **replaces the bootloader**.
  Metadata, settings, the provisioning record and both HyperFlash slots stay.
  When you are done: `./build.py flash` (or `--stage bootloader` if the
  application is already in HyperFlash).

## Reading the result

The report is plain text, sent over SWD and at 115200 8N1 on USART2 at the same
time. `--run` resets the board and opens a live view in the terminal:

- top: progress, what runs now, and at the end the overall result
- left: the tests that are done (result, time, fastest clock that passed), the
  one running now, and the ones to come
- right: every step of the running test with its result. `·` is work that was
  done, `✓` a check that passed, `✗` one that failed, `▲` the limit found above
  the firmware's clock
  Under the test's name: how many memory words read back right and wrong so far
- bottom: live ADC voltages once the tests are over

Up/Down picks another test, `b` and Space (or PgUp/PgDn) scroll, `f` goes back to
the running one. `l` shows the raw text: there Up/Down or the mouse wheel scroll,
`g` and `G` go to the start and the end, and `l` goes back. `r` runs again after the end, `q` closes it. Closing
prints a summary and saves the raw text in `build/HwTest/hwtest.log`.
`python3 tests/hwtest_sim.py` (or with `--fail`) shows the view without a board.

The exit code is 0 (pass), 1 (fail or no answer) or 3 (incomplete). With
`--no-tui`, or when the output is not a terminal, `--run` prints the plain text
and exits by itself. Each test prints its steps, then a summary (`..` is what it
does next, `ok` / `FAIL` / `skip` a result, `--` a detail):

```
[ram] HyperRAM, 13 to 100 MHz, all 64 MiB
  ok    OCTOSPI2 controller initialises
  ..    13.0 MHz: writing 8 MiB
  FAIL  data lines (walking 1 and 0): 56 good, 8 bad words
  --    suspect data lines: DQ3
[ram] FAIL (412 ms)
HWTEST RESULT: FAIL (1 passed, 1 failed, 0 skipped)
```

The LEDs show the same without a terminal:

| LEDs | Meaning |
|---|---|
| D2 steady red | stopped while starting the clocks, or no code running past that point |
| blue, breathing | testing |
| green, breathing | all passed |
| red, blinking | something failed |
| amber, breathing | nothing failed, but a test was skipped |
| drifting round the colour wheel for ever | `--leds` was built in and nothing failed |

A memory chip that does not answer can stall the processor. The watchdog then
resets the board within about 14 s, the test is reported as
`FAIL (hung, watchdog reset)`, and the remaining tests still run. If nothing
arrives for 30 s the live view says so, and `r` resets the board and starts again.

Press `r` in a terminal to run again.

## The tests

Start with `--h7`. The others depend on the clocks and supplies it checks.

| Flag | Checks | What it cannot see |
|---|---|---|
| `--h7` | device ID, flash size, 520 MHz from the 25 MHz oscillator (Y1), SMPS supply, then a clock sweep from 50 to 520 MHz, every internal RAM, CRC/HASH/AES/RNG units, die temperature | |
| `--rtc` | the 32.768 kHz crystal (Y2) starts and agrees with Y1 within 200 ppm | |
| `--ram` | HyperRAM: clock sweep from 13 to 100 MHz. At 52 MHz also walking bits, one cell per address bit, byte writes, and all 64 MiB with a pattern and its inverse, the second after a 3 s hold. Names suspect DQ lines | |
| `--flash` | HyperFlash: RSTO#/INT# pull-ups (R32, R59; INT# only warns: on rev A it is not routed to the STM32, because the top sheet calls it `FLASH_INT` and the other sheets `FLASH_INT#`), the DS line is not shorted, the chip switches from SPI to HyperBus mode, then ID, erase, program and verify of one sector at each clock from 13 to 100 MHz | the rest of the array |
| `--adc` | VREF+ (U2), the 3V3D rail, the four input buffers (U3), timer + DMA sampling. Then prints the four voltages every second (`--follow`) | accuracy: apply a known voltage to P1/P2 and compare |
| `--dac` | both DAC pins, and that the DAC2 amplifier (U9) regulates. Then a 1 kHz sine on J8 (0.5 to 2.5 V) and triangle on J6 | the output buffers (U8) and SMAs: use a scope or `--loop` |
| `--sd` | card detect, reads 1 MiB, writes and verifies the last 4 KiB and puts the data back. Skipped without a card | |
| `--can` | the transceiver (U10) echoes dominant and recessive bits, controller loopback, one frame on the bus | the connector: attach another node to see it acknowledged |
| `--header` | the 25 GPIOs on P3 are not shorted to GND, 3V3 or each other. **Unplug everything from P3 first** | open joints |
| `--leds` | all nine gate nets (a missing pull-down only warns), then lights each colour by itself for 0.7 s in the order it prints, then fades all three up and down with PWM in red, yellow, green, cyan, blue, magenta and white, then unicorn vomit: all three drift together through the whole colour wheel five times, 12 s each, without fading, then 30 s of chaos: a new strong random colour from the RNG on each LED every 50 ms (fast flashing) | the LEDs and their transistors: look at them |
| `--usb` | a computer resets, addresses and reads the board. Needs a data cable on J12. Flip the plug and repeat for the other side | |
| `--uart` | UART4, 256 bytes. Needs a jumper across J10 pins 1 and 2 | |
| `--loop` | DAC output buffers through to the ADC inputs, at five levels. Needs wires: J8 to P1-3 and P2-3, J6 to P1-4 and P2-4 | |

`--all` is every test except `--usb`, `--uart` and `--loop`; add those to it
when the wiring is in place.

`--full` is every test. Before starting it:

- insert an SD card in J7 (without one the result is `INCOMPLETE`)
- connect J12 to a computer with a USB data cable
- put a jumper across J10 pins 1 and 2 (UART4)
- wire J8 to P1-3 and P2-3, and J6 to P1-4 and P2-4
- unplug everything from P3

USB, UART and loop fail if theirs is missing. CAN needs nothing: the test passes
without another node, and says so when one acknowledges the frame.

### Clock sweeps

`--h7`, `--ram` and `--flash` start slow and go one step faster each time the
previous step passed. The summary shows the fastest clock that passed:

```
  ram      PASS, passed up to 86.6 MHz
```

| Test | Steps (MHz) | Must pass | At each step |
|---|---|---|---|
| `--h7` | 50, 100, 200, 300, 400, 480, 520 | all | internal flash reads the same, internal RAM march, CRC/HASH/AES |
| `--ram` | 13, 26, 37, 52, 65, 86.6, 100 | up to 52 | chip reset, configure, write and read back 8 MiB (all 64 MiB above 52) |
| `--flash` | 13, 26, 37, 52, 65, 86.6, 100 | up to 52 | chip reset, ID, read what the previous step wrote, erase, program, verify 256 KiB |

- 520 MHz is what the firmware uses for the core. 100 MHz is the most the
  STM32H735 allows on HyperBus (DS13312 table 82).
- The bootloader starts both memories at 52 MHz, tries 86.6 MHz at every start
  and keeps it if that works; the application runs at the same clock. A failure
  up to 52 MHz fails the test. Above it the sweep only looks for the limit: it
  prints `LIMIT`, or the watchdog resets the board, and the test still passes.
- A failure at the slowest clock points to wiring, power or a dead chip. A pass
  when slow and a failure when fast points to signal integrity or timing.
- The I/O compensation cell stays off, as in the firmware.

### Read timing and flash mode

`Bootloader/memory_bus.c` does this for the bootloader and for these tests:

- **Read delay.** Both memories send data edge-aligned with their strobe, so the
  OCTOSPI delay block has to delay the strobe. Without it the first board read
  about one word in 4000 (13 MHz) to 100000 (52 MHz) wrong. Measured there with
  the HyperRAM, tap 12: UNIT 1 to 16 reads without an error at 52 and 65 MHz, 0 to
  3 at 86.6 and 100 MHz. The firmware uses 6, and 2 above 65 MHz.
  The flash uses the same values, which are not yet measured on it.
- **Fast clock.** The trial writes and reads 64 KiB spread over the HyperRAM, and
  compares 128 KiB of the HyperFlash with what 52 MHz reads. It must pass at the
  normal read delay and one unit to each side. If not, or if the flash is blank,
  the memory stays at 52 MHz. The last line of `--ram` and `--flash` runs the
  same trial and says which clock the firmware will use; staying at 52 MHz is a
  warning. 100 MHz is only tested: it needs PLL2, which the application sets up
  again while it runs from the flash.
- **Flash mode.** The S26HL512TFPBHM010 starts in one-wire SPI mode (model 01 =
  "x1 default boot"). After every reset of the chip a write to its volatile
  register CFR3V switches it to HyperBus.
- **DS check.** If the flash strobe DS is shorted, a read would hang the
  processor. The test then stops with `DS (PC5) is STUCK LOW`, and the bootloader
  leaves the flash alone, so recovery still answers.

Notes:

- `--flash` uses the sector at `0x93000000`, past both application slots, and
  leaves it blank (unless a step above 52 MHz stalled). The sector is rated for far more erases than testing needs.
- DAC2 is inverted on this board: U9 turns the DAC voltage around 1.5 V, with a
  gain that depends on the DAC's own output resistance (about 0.8 to 1.3).
- `--can` sends two kinds of test signal on the bus. Do not run it on a bus
  that is in use.

## No SD card

Without a card, `--sd` is skipped and everything else runs; the overall result
is then `INCOMPLETE` because the socket was not tested. `--all-sdmmc` (also
`--all-no-sd`) is `--all` minus the SD card test, so a board without a card can
end in `PASS`. The main firmware does
not need a card either: it starts, and only SD logging is off until one is
inserted.

## Adding a test

Add its name to `H7_HWTEST_NAMES` in `HwTest/CMakeLists.txt`, to `TESTS` in
`tools/hwtest.py` and to `s_tests[]` in `HwTest/Src/main.c`, in the same place
in all three, and a row to the table above. `tests/test_hwtest.py` checks that
they agree.
