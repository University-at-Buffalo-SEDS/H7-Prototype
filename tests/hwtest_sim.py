"""A board that is not there: plays a hardware-test report at about the real
speed. `python3 tests/hwtest_sim.py [--fail] [--fast]` shows the live view of
./build.py hwtest --run with it (r runs it again)."""
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))

import hwtest_tui  # noqa: E402

NAMES = ["h7", "rtc", "ram", "flash", "adc", "sd", "can", "leds", "usb"]


def ram_step(mhz, mib, pause=0.4):
    return [(0.1, f"  ..    {mhz} MHz: chip reset, configuration, quick memory test"),
            (pause, f"  ..    {mhz} MHz: writing {mib} MiB"), (pause, f"  ..    {mhz} MHz: reading it back")]


def script(fail=False):
    """(seconds before it, line)"""
    out = [(0.5, ""), (0, f"HWTEST START: H7 Prototype hardware test, {len(NAMES)} test(s): " + " ".join(NAMES)), (0, "")]
    out += [(0.1, "[h7] MCU, 50 to 520 MHz, internal RAM, CRC/HASH/AES/RNG, temperature"),
            (0, "  ok    device ID 0x483 (STM32H73x = 0x483), revision 0x1001"),
            (0, "  --    unique ID 00000001 00000002 00000003")]
    for mhz in ("50.0", "100.0", "200.0", "300.0", "400.0", "480.0", "520.0"):
        out += [(0, f"  ..    {mhz} MHz: changing the core clock"),
                (0.05, f"  ..    {mhz} MHz: internal flash, internal RAM, CRC/HASH/AES"),
                (0.3, f"  ok    {mhz} MHz: internal flash ok, internal RAM ok, CRC/HASH/AES ok")]
    out += [(0.1, "  ok    die temperature 34 C (expected 1..94)"), (0, "[h7] PASS (2451 ms)"), (0, ""),
            (0, "[rtc] 32.768 kHz crystal against the 25 MHz oscillator"),
            (0, "  ..    starting the crystal (up to 5 s)"), (0.4, "  ok    32.768 kHz crystal (Y2) starts"),
            (0, "  ..    timing 2 s of the crystal with the 25 MHz oscillator"),
            (2.5, "  ok    crystal against the 25 MHz oscillator: 12 ppm apart (limit 200)"), (0, "[rtc] PASS (2903 ms)"),
            (0, ""), (0, "[ram] HyperRAM, 13 to 100 MHz, all 64 MiB"), (0, "  ok    OCTOSPI2 controller initialises")]
    for mhz in ("13.0", "26.0", "37.1", "52.0"):
        out += ram_step(mhz, 8) + [(0.3, f"  ok    {mhz} MHz{' (firmware, safe)' if mhz == '52.0' else ''}: 8 MiB, 2097152 good, 0 bad words, "
                                         "write 40 MB/s, read 38 MB/s")]
    if fail:
        out += [(0.1, "  FAIL  data lines (walking 1 and 0): 56 good, 8 bad words"),
                (0, "  --    first at 0x70000000: expected 0x00000008, read 0x00000000; bad bits 0x08080808"),
                (0, "  --    suspect data lines: DQ3"), (0, "[ram] FAIL (4120 ms)")]
    else:
        out += [(0.1, "  ok    data lines (walking 1 and 0): 64 good, 0 bad words"),
                (0, "  ..    all 64 MiB: holding the data for 3 s (refresh)"),
                (3, "  ok    all 64 MiB, inverted, after 3 s: 16777216 good, 0 bad words")]
        out += ram_step("65.0", 64) + [(0.5, "  ok    65.0 MHz: 64 MiB, 16777216 good, 0 bad words, write 60 MB/s, read 58 MB/s")]
        out += ram_step("86.6", 64) + [(0.5, "  --    LIMIT: 86.6 MHz does not work: 64 MiB, 16776304 good, 912 bad words, write 80 MB/s, "
                                             "read 77 MB/s"), (0, "[ram] PASS (11842 ms)")]
    out += [(0, ""), (0, "[flash] HyperFlash, 13 to 100 MHz: ID, erase, program, verify")]
    for mhz in ("13.0", "52.0", "65.0"):
        out += [(0, f"  ..    {mhz} MHz: erasing 256 KiB"), (0.8, f"  ..    {mhz} MHz: blank; programming 256 KiB"),
                (0.6, f"  ok    {mhz} MHz: erase 800 ms, program 600 ms (status 0), 65536 good, 0 bad words")]
    out += [(0, "  ..    86.6 MHz: chip reset, ID, reading what the slower step wrote"), (3, ""),
            (0, "HWTEST RESUME: test 'flash' hung and the watchdog reset the board"), (0, "  --    it was trying 86.6 MHz"),
            (0, "  --    the firmware can run it slower, so this is its limit and not a fault; the steps after "
                "it were not run"), (0, ""),
            (0, "[adc] reference, 3V3 rail, input buffers, ADC DMA"), (0, "  ..    sampling all inputs for 200 ms"),
            (0.2, "  ok    VREF+ (U2, REF3430) 3.001 V (expected 3.000 +/- 0.075)"), (0, "[adc] PASS (412 ms)"), (0, ""),
            (0, "[sd] micro-SD card"), (0, "  skip  card detect (PG2) is high: no card in J7"), (0, "[sd] SKIP (2 ms)"),
            (0, ""), (0, "[can] CAN transceiver and controller"), (0.1, "  ok    controller loopback, 64-byte CAN FD frame"),
            (0, "[can] PASS (64 ms)"), (0, ""), (0, "[leds] LED gate nets, then colours to check by eye")]
    out += [(0.7, f"  ..    lit: {name}") for name in ("D2 red", "D2 green", "D2 blue", "D11 red")]
    out += [(0, "  --    now all three LEDs together, fading up and down through every colour")]
    out += [(2, f"  ..    breathing: {name}") for name in ("red", "yellow", "green", "cyan", "blue", "magenta", "white")]
    out += [(2, "  --    unicorn vomit: all LEDs drift together through the whole colour wheel"),
            *[(12 if lap > 1 else 0, f"  ..    unicorn vomit, lap {lap} of 5") for lap in range(1, 6)], (12, "  --    chaos: a new random colour on each LED every 50 ms, for 30 s"),
            *[(5 if left < 30 else 0, f"  ..    chaos, {left} s left") for left in range(30, 0, -5)], (5, "  ok    RNG picked every colour"), (0, "[leds] PASS (110400 ms)"), (0, ""), (0, "[usb] USB-C enumeration by a host"),
            (0, "  ..    waiting up to 20 s for the computer"), (2, "  ok    enumerated at address 5, configured"),
            (0, "[usb] PASS (2100 ms)"), (0, "")]
    clocks = {"h7": "520.0 MHz", "ram": "52.0 MHz" if fail else "65.0 MHz", "flash": "65.0 MHz"}
    for name in NAMES:
        state = "SKIP" if name == "sd" else "FAIL" if fail and name == "ram" else "PASS"
        out.append((0, f"  {name:<8} {state}" + (f", passed up to {clocks[name]}" if name in clocks else "")))
    out += [(0, f"HWTEST RESULT: {'FAIL (7 passed, 1 failed' if fail else 'INCOMPLETE (8 passed, 0 failed'}, 1 skipped)"),
            (0, "Press r to run again.")]
    out += [(1, f"adc: IN1 0.00{i % 10} V  IN2 1.500 V  IN3 0.002 V  IN4 2.99{i % 10} V") for i in range(600)]
    return out


class SimPort:
    """The part of pyserial's Serial that the live view uses."""
    port = "simulated board"
    in_waiting = 4096

    def __init__(self, lines, speed=1.0):
        self.lines, self.speed = lines, speed
        self.restart()

    def restart(self):
        self.queue, self.due = list(self.lines), time.monotonic()

    def read(self, _size):
        if self.queue and time.monotonic() >= self.due + self.queue[0][0] / self.speed:
            wait, line = self.queue.pop(0)
            self.due += wait / self.speed
            return line.encode() + b"\r\n"
        time.sleep(0.01)
        return b""

    def write(self, data):
        if data == b"r":
            self.restart()


if __name__ == "__main__":
    sim = SimPort(script("--fail" in sys.argv), 8.0 if "--fast" in sys.argv else 1.0)
    result = hwtest_tui.run(sim, NAMES, sim.restart, 120.0)
    print("\n".join(hwtest_tui.summary(result)))
    print(f"result: {result.verdict}")
