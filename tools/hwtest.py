"""Hardware test firmware (HwTest/, docs/hardware-tests.md): the list of tests
behind `./build.py hwtest` and the serial monitor that turns the firmware's
report into an exit code. Plain text on the ST-Link VCP; no SEDSnet, no h7-ui."""

from __future__ import annotations

import re
import time
from dataclasses import dataclass
from typing import Callable, Iterable, Optional

PROJECT = "H7-HwTest"
BUILD_DIR = "HwTest"
BAUD = 115200
START = "HWTEST START"
RESULT_RE = re.compile(r"HWTEST RESULT: (PASS|FAIL|INCOMPLETE)\b")
EXIT_CODES = {"PASS": 0, "FAIL": 1, "INCOMPLETE": 3}


@dataclass(frozen=True)
class HwTest:
    name: str
    help: str
    needs: str = ""  # external set-up; such tests are not part of --all


# Same names and order as H7_HWTEST_NAMES in HwTest/CMakeLists.txt and
# s_tests[] in HwTest/Src/main.c (tests/test_hwtest.py).
TESTS = (
    HwTest("h7", "MCU: ID, supply, internal flash/RAM and CRC/HASH/AES at 50 to 520 MHz, RNG, temperature."),
    HwTest("rtc", "32.768 kHz crystal: starts, and agrees with the 25 MHz oscillator."),
    HwTest("ram", "HyperRAM: write and read back at 13 to 100 MHz, data/address lines, all 64 MiB (names bad DQ lines)."),
    HwTest("flash", "HyperFlash: ID, erase, program, verify one unused sector at 13 to 100 MHz. Firmware slots are not touched."),
    HwTest("adc", "VREF+, 3V3 rail, the four input buffers, timer + DMA sampling. Then prints the input voltages."),
    HwTest("dac", "DAC pins and the DAC2 amplifier. Then outputs a 1 kHz sine (J8) and triangle (J6) for a scope."),
    HwTest("sd", "micro-SD: read 1 MiB, write/verify/restore the last 4 KiB. Skipped without a card."),
    HwTest("can", "CAN: transceiver echo, controller loopback, one frame on the bus. No other node needed."),
    HwTest("header", "P3 GPIOs: shorts to GND/3V3 and to each other. Nothing may be plugged into P3."),
    HwTest("leds", "LED gate nets, then each colour in turn, then all LEDs breathe through the colours, then unicorn vomit, then 30 s of random colours every 50 ms (check by eye)."),
    HwTest("usb", "USB-C: a computer enumerates the board.", "a USB data cable from J12 to a computer"),
    HwTest("uart", "UART4: 256 bytes looped back.", "a jumper across J10 pins 1-2"),
    HwTest("loop", "DAC outputs through the output buffers, wires and input buffers into the ADC.",
           "wires J8 to P1-3 and P2-3, J6 to P1-4 and P2-4"),
)
NAMES = tuple(test.name for test in TESTS)


def select(wanted: Iterable[str], everything: bool, all_but_sd: bool = False,
           full: bool = False) -> list[str]:
    """Chosen tests in firmware order. --all adds every test that needs no wiring,
    --all-sdmmc the same without the SD card, whose absence makes --all INCOMPLETE. --full is every test there is."""
    chosen = set(wanted)
    if everything:
        chosen |= {test.name for test in TESTS if not test.needs}
    if all_but_sd:
        chosen |= {test.name for test in TESTS if not test.needs and test.name != "sd"}
    if full:
        chosen |= set(NAMES)
    return [name for name in NAMES if name in chosen]


def needs(names: Iterable[str]) -> list[str]:
    chosen = set(names)
    return [f"{test.name}: {test.needs}" for test in TESTS if test.name in chosen and test.needs]


def timeout_for(names: Iterable[str]) -> float:
    """Generous: a hung test costs up to 14 s until the watchdog moves on."""
    slow = {"h7": 30.0, "ram": 90.0, "flash": 90.0, "usb": 30.0, "leds": 150.0, "sd": 30.0}
    return 20.0 + sum(slow.get(name, 15.0) for name in names)


def monitor(port, reset: Callable[[], None], timeout: float, follow: bool = False,
            echo: Callable[[str], None] = print, clock: Callable[[], float] = time.monotonic) -> Optional[str]:
    """Resets the board and echoes its report. Returns the verdict, or None when
    it never came. `port` is an open pyserial port with a short read timeout.
    Only a result after the start banner counts: the previous run's image
    repeats its own result until the reset."""
    reset()
    started, verdict, buffer = False, None, b""
    deadline = clock() + timeout
    while follow and verdict is not None or clock() < deadline:
        buffer += port.read(256)
        *lines, buffer = buffer.split(b"\n")
        for raw in lines:
            line = raw.decode("ascii", "replace").rstrip("\r")
            if START in line:
                started = True
            if not started:
                continue
            echo(line)
            match = RESULT_RE.search(line)
            if match and verdict is None:
                verdict = match.group(1)
                if not follow:
                    return verdict
    return verdict
