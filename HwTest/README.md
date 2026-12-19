# H7 Prototype hardware tests on SparkCore

The hardware test firmware of the H7 Prototype board (STM32H735), built on
[SEDS SparkCore](https://github.com/University-at-Buffalo-SEDS/SEDSSparkCore)
(pinned in `../cmake/sparkcore_fetch.cmake`). Run it with `./build.py hwtest`
(`docs/hardware-tests.md`). This directory started as SparkCore's
`boards/h7-prototype` reference port at v0.1.0.

## Power

Power the board through **J13 (XT30) with 6 to 8.4 V, never above 10 V**: the
surge clamp D13 conducts just above 11 V. USB does not supply the board.

## History

The port was written in SparkCore (`boards/h7-prototype`) while its API
settled, building against an H7-Prototype checkout, and moved here at v0.1.0.
LaunchCore comes from this repository's pin (`../cmake/launchcore_fetch.cmake`).

## Build

```sh
./build.py hwtest --all --all-bench              # or by hand:
cmake -S HwTest -B build/HwTest -G Ninja \
      -DCMAKE_TOOLCHAIN_FILE=$PWD/cmake/gcc-arm-none-eabi.cmake \
      "-DSPARKCORE_TESTS=h7;rtc;ram;flash;adc;dac;sd;can;header;leds;usb;uart;loop" \
      "-DSPARKCORE_BENCHMARKS="
cmake --build build/HwTest
```

The image goes into the first two internal flash sectors (256 KiB, see
`hwtest.ld`), enough for all 14 tests and all nine benchmarks (about 138 KiB).
It **erases the bootloader (sector 0) and LaunchCore metadata copy 0
(sector 1, 0x08020000)**, so after testing the board needs a FULL
`./build.py flash` from H7-Prototype (not `--stage bootloader` or
`--stage app`). Metadata copy 1, persist (0x08060000), the provisioning record
(0x080C0000) and the HyperFlash firmware slots are not touched by the image.

The flash region stays a whole number of 128 KiB sectors. Link-time
assertions in `hwtest.ld` stop the build when the image does not fit, when the
region is not whole sectors or larger than the internal flash, or when the
scratch sector the flash test and the HyperFlash exec benchmark write
(HyperFlash 0x93000000, 256 KiB) is not past firmware slot B (0x92040000) or
not inside the 64 MiB chip; `tests/test_ports.py` checks the same against the
C sources and H7-Prototype's `Bootloader/board_config.h`. Benchmarks run only when every test in
the image passed.

## Tests

| test | what | sweep (most the hardware supports) |
|---|---|---|
| h7 | MCU ID, supply, internal RAM, CRC/HASH/AES at each core clock, RNG, temperature | core clock 50 to 520 MHz; 550 MHz only when CPUFREQ_BOOST is already set (read, never written) |
| rtc | 32.768 kHz crystal against the 25 MHz oscillator | |
| ram | HyperRAM: data/address lines, all 64 MiB | 13 to 166.25 MHz (rated 100; above that the limit) |
| flash | HyperFlash: ID, erase, program, verify the unused test sector | 13 to 166.25 MHz |
| adc | VREF+ (REF3430, measured; VREFBUF never used), 3V3, input buffers, timer + DMA | 1 to 80 kHz 4-input scans |
| dac | DAC pins, DAC2 amplifier, DMA | 10 kS/s to 1 MS/s |
| sd | micro-SD read 1 MiB, write/verify/restore the last 4 KiB | 5 to 50 MHz |
| can | transceiver echo, controller loopback, frames on the bus | data phase 500 kbit/s to 5 Mbit/s |
| header | P3 GPIOs: shorts to GND/3V3 and to each other | |
| leds | gate nets, each colour blinks once | |
| led-fun | light show (only when named) | |
| usb | enumeration by a computer (needs a cable to J12) | |
| uart | UART4 loop-back (needs a jumper on J10 1-2) | 115200 baud to 16.25 Mbaud |
| loop | DAC through the output and input buffers into the ADC (needs wires) | |

## Benchmarks and their hooks

`src/bench_port.c`: memory regions ITCM, DTCM, the free part of AXI SRAM,
SRAM1/2, internal flash, HyperRAM (requires ram) and HyperFlash XIP (requires
flash; the exec kernel goes into the flash test's sector and is erased again);
HASH, CRYP and CRC against software; LaunchCore's Ed25519 check; DMA1
memory-to-memory; ADC capture by TIM6 + ADC1 + DMA at 320 kS/s (requires
adc); the 16 SD blocks below the sd test's last 4 KiB, saved and put back
(requires sd; a power cut during the benchmark can lose them); the SAI4 interrupt line
for latency. The HwTest image does not link SEDSnet, so `frame` skips.

## What came from H7-Prototype's HwTest, what is new

| from HwTest (now generic in SparkCore) | stays here (board-specific) |
|---|---|
| runner, report block, watchdog resume, summary (`main.c`) | `port.c`: clocks, MPU, caches, watchdog, LED status, USART2 |
| reporting calls, sweep bookkeeping | the tests' hardware code in `test_*.c` |
| fault analysis (`hwt_pure.c`) | pins, rates and limits of each bus |
| memory march and bus lines | HyperBus clocking and trials |
| P3 shorts, CAN echo, UART loop, LED blink and show | P3 pin list, CAN timing, UART4 set-up, LED pins and gate nets |
| SWD link (`Bootloader/swd_link.c`) | its address (board.json) |
| host monitor and TUI (`tools/hwtest*.py`, `swd_link.py`) | descriptions, needs, timeouts (board.json) |

Output differences against HwTest: a `HWTEST BOARD:` line after the start
line; `all LEDs together` instead of `all three LEDs together` in the leds
test; a sweep table that does not rise to the board's maximum now fails its
test before any access (it cannot happen with the tables here).
