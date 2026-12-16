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
```

Without `--run` it only builds `build/HwTest/H7-HwTest.bin`.

## Before you start

- Power the board through J13 (XT30). USB does not supply it, and the LEDs
  run from the 5 V rail.
- Connect the ST-Link to P6 (SWD) and its virtual COM port to P5/P6 (USART2).
- `--run` programs internal flash sector 0, so it **replaces the bootloader**.
  Metadata, settings, the provisioning record and both HyperFlash slots stay.
  When you are done: `./build.py flash` (or `--stage bootloader` if the
  application is already in HyperFlash).

## Reading the result

The report is plain text at 115200 8N1; any terminal works. `--run` resets the
board, prints the report, and exits with 0 (pass), 1 (fail or no answer) or 3
(incomplete). Each test prints its checks, then a summary:

```
[ram] HyperRAM, all 64 MiB
  ok    OCTOSPI2 controller initialises
  FAIL  data lines (walking 1 and 0): 8 bad words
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
| red, green, blue, white, breathing in turn | `--leds` was built in and nothing failed |

A memory chip that does not answer can stall the processor. The watchdog then
resets the board within about 14 s, the test is reported as
`FAIL (hung, watchdog reset)`, and the remaining tests still run.

Press `r` in a terminal to run again.

## The tests

Start with `--h7`. The others depend on the clocks and supplies it checks.

| Flag | Checks | What it cannot see |
|---|---|---|
| `--h7` | device ID, flash size, 520 MHz from the 25 MHz oscillator (Y1), SMPS supply, every internal RAM, CRC/HASH/AES/RNG units, die temperature | |
| `--rtc` | the 32.768 kHz crystal (Y2) starts and agrees with Y1 within 200 ppm | |
| `--ram` | HyperRAM: walking bits, one cell per address bit, byte writes, then all 64 MiB with a pattern and its inverse, the second after a 3 s hold. Names suspect DQ lines | |
| `--flash` | HyperFlash: RSTO#/INT# levels, ID, then erase, program and verify of one sector with a pattern and its inverse | the rest of the array |
| `--adc` | VREF+ (U2), the 3V3D rail, the four input buffers (U3), timer + DMA sampling. Then prints the four voltages every second (`--follow`) | accuracy: apply a known voltage to P1/P2 and compare |
| `--dac` | both DAC pins, and that the DAC2 amplifier (U9) regulates. Then a 1 kHz sine on J8 (0.5 to 2.5 V) and triangle on J6 | the output buffers (U8) and SMAs: use a scope or `--loop` |
| `--sd` | card detect, reads 1 MiB, writes and verifies the last 4 KiB and puts the data back. Skipped without a card | |
| `--can` | the transceiver (U10) echoes dominant and recessive bits, controller loopback, one frame on the bus | the connector: attach another node to see it acknowledged |
| `--header` | the 25 GPIOs on P3 are not shorted to GND, 3V3 or each other. **Unplug everything from P3 first** | open joints |
| `--leds` | all nine gate nets, then lights each colour by itself for 0.7 s in the order it prints, then breathes | the LEDs and their transistors: look at them |
| `--usb` | a computer resets, addresses and reads the board. Needs a data cable on J12. Flip the plug and repeat for the other side | |
| `--uart` | UART4, 256 bytes. Needs a jumper across J10 pins 1 and 2 | |
| `--loop` | DAC output buffers through to the ADC inputs, at five levels. Needs wires: J8 to P1-3 and P2-3, J6 to P1-4 and P2-4 | |

`--all` is every test except `--usb`, `--uart` and `--loop`; add those to it
when the wiring is in place.

Notes:

- `--flash` uses the sector at `0x93000000`, past both application slots, and
  leaves it blank. The sector is rated for far more erases than testing needs.
- DAC2 is inverted on this board: U9 turns the DAC voltage around 1.5 V, with a
  gain that depends on the DAC's own output resistance (about 0.8 to 1.3).
- `--can` sends two kinds of test signal on the bus. Do not run it on a bus
  that is in use.

## Adding a test

Add its name to `H7_HWTEST_NAMES` in `HwTest/CMakeLists.txt`, to `TESTS` in
`tools/hwtest.py` and to `s_tests[]` in `HwTest/Src/main.c`, in the same place
in all three, and a row to the table above. `tests/test_hwtest.py` checks that
they agree.
