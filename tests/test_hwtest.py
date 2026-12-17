"""Hardware test firmware (HwTest/) and ./build.py hwtest. No hardware: the
programmer, the serial port and the processes are all mocked."""
import io
import os
import re
import subprocess
import tempfile
import unittest
from contextlib import redirect_stderr, redirect_stdout
from pathlib import Path
from unittest import mock

from test_core_pure import CC
from test_tools_support import REPO_ROOT, load_build_module

import hwtest
import hwtest_sim
import hwtest_tui

build = load_build_module()
QUIET = build.UI("off")
HW = REPO_ROOT / "HwTest"


def parse(*argv):
    return build.make_parser().parse_args(["hwtest", *argv])


class TestList(unittest.TestCase):
    def test_same_names_everywhere(self):
        cmake = re.search(r"set\(H7_HWTEST_NAMES ([^)]*)\)", (HW / "CMakeLists.txt").read_text()).group(1).split()
        main = (HW / "Src" / "main.c").read_text()
        guards = re.findall(r'#if HWTEST_(\w+)\n    \{"([\w-]+)"', main)
        self.assertEqual(tuple(cmake), hwtest.NAMES)
        self.assertEqual(tuple(name for _, name in guards), hwtest.NAMES)
        self.assertTrue(all(guard == name.upper().replace("-", "_") for guard, name in guards))

    def test_selection(self):
        self.assertEqual(hwtest.select(["flash", "ram"], False), ["ram", "flash"])  # firmware order
        every = hwtest.select([], True)
        self.assertEqual([n for n in hwtest.NAMES if n not in every], ["led-fun", "usb", "uart", "loop"])
        self.assertEqual(hwtest.select(["led-fun"], False), ["led-fun"])
        self.assertIn("usb", hwtest.select(["usb"], True))
        without_sd = hwtest.select([], False, all_but_sd=True)
        self.assertEqual(without_sd, [name for name in every if name != "sd"])
        self.assertIn("sd", every)
        self.assertEqual(hwtest.select([], False, full=True), [n for n in hwtest.NAMES if n != "led-fun"])
        self.assertEqual(len(hwtest.needs(["uart", "ram"])), 1)

    def test_help_lists_every_test(self):
        out = io.StringIO()
        with redirect_stdout(out), self.assertRaises(SystemExit):
            parse("-h")
        for test in hwtest.TESTS:
            self.assertIn(f"--{test.name}", out.getvalue())
        self.assertIn("hwtest", build.make_parser().format_help())

    def test_doc_covers_every_test(self):
        doc = (REPO_ROOT / "docs" / "hardware-tests.md").read_text()
        for name in hwtest.NAMES:
            self.assertIn(f"`--{name}`", doc)


class FirmwareSources(unittest.TestCase):
    def test_pll2_matches_the_application(self):
        pick = lambda text: dict(re.findall(r"PLL2\.(PLL2\w+) = (\w+);", text))
        app = pick((REPO_ROOT / "Core" / "Src" / "main.c").read_text())
        self.assertEqual(len(app), 8)
        self.assertEqual(pick((HW / "Src" / "main.c").read_text()), app)

    def test_flash_test_stays_out_of_the_slots(self):
        offset = int(re.search(r"#define FLASH_TEST_OFFSET (0x\w+?)u", (HW / "Src" / "test_memory.c").read_text()).group(1), 16)
        text = (REPO_ROOT / "Bootloader" / "board_config.h").read_text()
        end = build.board_macro(text, "BOARD_SLOT_B_BASE") + build.board_macro(text, "BOARD_SLOT_B_SIZE")
        self.assertGreaterEqual(0x90000000 + offset, end)
        self.assertLessEqual(offset + 0x40000, 0x04000000)
        self.assertEqual(offset % 0x40000, 0)

    def test_memory_clock_sweep(self):
        """Steps rise from slow to the chip's 100 MHz limit and include exactly
        what CubeMX sets up for the bootloader and the application."""
        source = (HW / "Src" / "test_memory.c").read_text()
        octospi = (REPO_ROOT / "Core" / "Src" / "octospi.c").read_text()
        bus = "".join((REPO_ROOT / "Bootloader" / f).read_text() for f in ("memory_bus.h", "memory_bus.c"))
        define = lambda name: int(re.search(rf"#define {name} (\d+)u", source + bus).group(1))
        kernel = {"D1HCLK": 260000, "PLL2": 200000}
        steps = []
        for khz, src, div, pll2n in re.findall(r"\{(\d+)u, RCC_OSPICLKSOURCE_(\w+), (\d+)u, (\w+)\}", source):
            n = 80 if pll2n == "PLL2N" else int(pll2n.rstrip("u"))
            self.assertEqual(int(khz), (5000 * n // 2 if src == "PLL2" else kernel[src]) // int(div))
            steps.append((int(khz), src, int(div)))
        self.assertEqual(define("PLL2N"), 80)
        self.assertEqual(steps, sorted(steps))
        self.assertIn((define("MEMORY_BUS_MAX_KHZ"), "PLL2", define("MEMORY_BUS_MAX_PRESCALER")), steps)
        self.assertEqual(define("MEMORY_BUS_MAX_KHZ"), 100000)  # what the STM32H735 is rated for
        self.assertEqual(re.findall(r"OspiClockSelection = RCC_OSPICLKSOURCE_(\w+);", octospi), ["D1HCLK"] * 2)
        self.assertEqual(re.findall(r"ClockPrescaler = (\d+);", octospi), [str(steps[define("FIRMWARE_STEP")][2])] * 2)
        self.assertEqual(steps[define("FIRMWARE_STEP")][0], define("MEMORY_BUS_KHZ"))
        self.assertEqual(steps[define("FAST_STEP")], (define("MEMORY_BUS_FAST_KHZ"), "D1HCLK", define("MEMORY_BUS_FAST_PRESCALER")))
        self.assertIn(f"hospi2.Init.Refresh = {define('RAM_REFRESH')};", octospi)
        self.assertIn(f"hospi1.Init.ChipSelectHighTime = {define('FLASH_CSHT')};", octospi)

    def test_bus_sweeps_rise(self):
        """Every bus goes from slow to the most its parts support."""
        io = (HW / "Src" / "test_io.c").read_text()
        analog = (HW / "Src" / "test_analog.c").read_text()
        sd = [(int(k), int(d)) for k, d in re.findall(r"\{(\d+)u, (\d+)u\}", re.search(r"khz, div;\s*\} steps\[\] = \{(.*)\};", io).group(1))]
        for khz, div in sd:
            self.assertEqual(khz, 200000 // (2 * div))
        can = [tuple(map(int, row)) for row in re.findall(r"\{(\d+)u, (\d+)u, (\d+)u, (\d+)u\}", io)]
        for kbit, prescaler, seg1, seg2 in can:
            self.assertEqual(kbit * prescaler * (1 + seg1 + seg2), 25000)
        rates = lambda name, text: [int(v) for v in re.findall(r"\d+", re.search(rf"{name}\[\] = \{{(.*?)\}}", text).group(1))]
        uart = rates("bauds", io)
        adc, dac = (rates("rates", part) for part in analog.split("static void dac_rate_sweep")[:2])
        for steps, last in ((sd, (50000, 2)), (can, (5000, 1, 3, 1)), (uart, 130000000 // 8), (adc, 80000), (dac, 1000000)):
            self.assertGreater(len(steps), 2)
            self.assertEqual(steps, sorted(steps))
            self.assertEqual(steps[-1], last)

    def test_core_clock_sweep_ends_at_the_maximum(self):
        steps = re.search(r"steps\[\] = \{(.*)\};", (HW / "Src" / "test_h7.c").read_text()).group(1)
        mhz = [5 * int(n) // int(p) for n, p in re.findall(r"\{(\d+), (\d+)\}", steps)]
        self.assertEqual(mhz, sorted(mhz))
        self.assertEqual((mhz[0], *mhz[-2:]), (50, 520, 550))
        self.assertTrue(all(5 * int(n) >= 192 for n, _ in re.findall(r"\{(\d+), (\d+)\}", steps)))  # wide VCO range

    def test_application_boots_without_an_sd_card(self):
        """Start-up must not touch the card (a CubeMX regeneration could add it
        back, and its failure path is the fatal Error_Handler), and the logger
        thread must drop below the USB device thread before it waits for one."""
        self.assertNotIn("MX_SDMMC1_SD_Init", (REPO_ROOT / "Core" / "Src" / "main.c").read_text())
        logger = (REPO_ROOT / "App" / "Src" / "sd_logger.c").read_text()
        priority = int(re.search(r"#define SD_THREAD_PRIORITY (\d+)u", logger).group(1))
        usb = (REPO_ROOT / "USBX" / "App" / "app_usbx_device.h").read_text()
        self.assertGreater(priority, int(re.search(r"UX_DEVICE_APP_THREAD_PRIO +(\d+)", usb).group(1)))
        body = logger[logger.index("void sd_logger_thread_body(void)"):]
        self.assertLess(body.index("tx_thread_priority_change"), body.index("for (;;)"))

    def test_fits_the_bootloader_sector(self):
        ld = (HW / "hwtest.ld").read_text()
        self.assertIn("ORIGIN = 0x08000000, LENGTH = 128K", ld)
        self.assertEqual(build.load_board_layout().bootloader_size, 128 * 1024)

    def test_header_pins_are_unused_by_the_board(self):
        source = (HW / "Src" / "test_io.c").read_text()
        pins = re.findall(r"\{GPIO([A-H]), (\d+), (\d+), '([A-H])'\}", source)
        self.assertEqual(len(pins), 25)
        self.assertTrue(all(port == letter for port, _, _, letter in pins))
        ioc = next(REPO_ROOT.glob("*.ioc")).read_text()
        for port, bit, _, _ in pins:
            self.assertIsNone(re.search(rf"^P{port}{bit}[.\-(]", ioc, re.M), f"P{port}{bit} is used in the IOC")

    @unittest.skipIf(CC is None, "no host C compiler")
    def test_pure_logic(self):
        with tempfile.TemporaryDirectory() as tmp:
            exe = os.path.join(tmp, "h")
            subprocess.run([CC, "-std=c11", "-Wall", "-Wextra", "-Werror", "-I", str(HW / "Inc"),
                            str(REPO_ROOT / "tests" / "native" / "hwt_pure_harness.c"), str(HW / "Src" / "hwt_pure.c"),
                            "-o", exe], check=True)
            out = subprocess.run([exe], capture_output=True, text=True, check=True).stdout.split()
        self.assertEqual(out, ["PASS", "INCOMPLETE", "FAIL", "FAIL", "INCOMPLETE", "INCOMPLETE"])


class FakePort:
    def __init__(self, *chunks):
        self.chunks = list(chunks)

    def read(self, _size):
        return self.chunks.pop(0) if self.chunks else b""


class Monitor(unittest.TestCase):
    def run_monitor(self, *chunks, **kw):
        lines, ticks = [], iter(range(1000))
        verdict = hwtest.monitor(FakePort(*chunks), lambda: None, 20, echo=lines.append, clock=lambda: next(ticks), **kw)
        return verdict, lines

    def test_verdicts(self):
        for word in ("PASS", "FAIL", "INCOMPLETE"):
            verdict, lines = self.run_monitor(b"HWTEST START: x\r\nHWTEST RES", b"ULT: " + word.encode() + b" (1 passed)\r\n")
            self.assertEqual(verdict, word)
            self.assertEqual(len(lines), 2)

    def test_stale_result_before_the_reset_is_ignored(self):
        verdict, lines = self.run_monitor(b"HWTEST RESULT: PASS (old)\r\n", b"HWTEST START: x\r\n",
                                          b"HWTEST RESULT: FAIL (new)\r\n")
        self.assertEqual(verdict, "FAIL")
        self.assertNotIn("old", "".join(lines))

    def test_silence_times_out(self):
        self.assertIsNone(self.run_monitor()[0])


class LiveView(unittest.TestCase):
    def play(self, fail=False, until="HWTEST RESULT"):
        report, now = hwtest_tui.Report(hwtest_sim.NAMES, 0.0), 0.0
        for wait, line in hwtest_sim.script(fail):
            now += wait
            report.feed(line, now)
            if until in line:
                break
        return report, now

    def text(self, report, now, view=None, width=100, height=40, **kw):
        rows = hwtest_tui.frame(report, view or hwtest_tui.View(), width, height, now, **kw)
        self.assertEqual(len(rows), height)
        lines = ["".join(text for text, _ in row) for row in rows]
        self.assertEqual({len(line) for line in lines}, {width})
        return "\n".join(lines)

    def test_firmware_prints_the_lines_that_are_parsed(self):
        main = (HW / "Src" / "main.c").read_text()
        for prefix in hwtest_tui.STEPS:
            self.assertIn(f'"{prefix}"', main)
        for part in ("HWTEST START: H7 Prototype hardware test, %u test(s):", "HWTEST RESUME: test '%s' hung",
                     "so this is its limit", '"[%s] %s (%lu ms)', '"  %-8s %s"', '", passed up to "', "WARNING: "):
            self.assertIn(part, main)
        self.assertIn('"LIMIT: "', (HW / "Src" / "test_memory.c").read_text())

    def test_done_now_and_to_come(self):
        report, now = self.play(until="holding the data")
        self.assertEqual([t.state for t in report.tests], ["PASS", "PASS", "running"] + ["waiting"] * 6)
        text = self.text(report, now + 1)
        self.assertLess(text.index("DONE"), text.index("NOW"))
        self.assertLess(text.index("NOW"), text.index("TO COME"))
        self.assertIn("ram: all 64 MiB: holding the data for 3 s", text)
        self.assertIn("2/9", text)

    def test_stall_above_the_firmware_clock_is_a_limit(self):
        report, now = self.play(until="[adc]")
        self.assertEqual(report.find("flash").state, "PASS")
        self.assertNotIn("fail", [s.kind for s in report.find("flash").steps])
        report, now = self.play()
        self.assertEqual((report.verdict, report.find("flash").top_clock), ("INCOMPLETE", "65.0 MHz"))
        self.assertIn("nothing failed, but skipped: sd", self.text(report, now))

    def test_hang_is_a_failure_with_the_step_it_hung_in(self):
        report = hwtest_tui.Report(["ram"], 0.0)
        for line in ("HWTEST START: H7 Prototype hardware test, 1 test(s): ram", "[ram] HyperRAM", "  ..    13.0 MHz: writing",
                     "HWTEST RESUME: test 'ram' hung and the watchdog reset the board", "  --    it was trying 13.0 MHz",
                     "  ram      FAIL (hung, watchdog reset)", "HWTEST RESULT: FAIL (0 passed, 1 failed, 0 skipped)"):
            report.feed(line, 1.0)
        test = report.tests[0]
        self.assertTrue(test.state == "FAIL" and test.hung and test.steps[0].stalled)
        self.assertEqual(report.verdict, "FAIL")

    def test_failure_is_shown_first_and_summarised(self):
        report, now = self.play(fail=True)
        self.assertIn("failed: ram; skipped: sd", self.text(report, now))
        self.assertIn("suspect data lines: DQ3", self.text(report, now))
        self.assertIn("data lines (walking 1 and 0): 56 good, 8 bad words", "\n".join(hwtest_tui.summary(report)))

    def test_warning_is_shown_and_does_not_fail(self):
        report = hwtest_tui.Report(["flash"], 0.0)
        for line in ("HWTEST START: H7 Prototype hardware test, 1 test(s): flash", "[flash] HyperFlash",
                     "  warn  INT#: pull-up not felt at the pin; the flash works without it", "[flash] PASS (9 ms)",
                     "HWTEST RESULT: PASS (1 passed, 0 failed, 0 skipped)"):
            report.feed(line, 1.0)
        self.assertEqual((report.verdict, report.find("flash").state), ("PASS", "PASS"))
        self.assertIn("!  INT#: pull-up not felt", self.text(report, 1.0, hwtest_tui.View("flash")))
        self.assertIn("warning: INT#: pull-up not felt", "\n".join(hwtest_tui.summary(report)))

    def test_good_and_bad_reads_are_added_up(self):
        report, now = self.play(until="[flash]")
        ram = report.find("ram")
        self.assertEqual((ram.good, ram.bad), (4 * 2097152 + 64 + 3 * 16777216 - 912, 912))
        shown = self.text(report, now, hwtest_tui.View("ram"))
        self.assertIn(f"{ram.good:,} good", shown)
        self.assertIn("912 bad", shown)
        self.assertIn("99.99", shown)  # never rounded up to 100%
        report, now = self.play(fail=True)
        self.assertIn("8,388,664 good, 8 bad", "\n".join(hwtest_tui.summary(report)))

    def test_log_scrolls_with_the_arrow_keys_and_stays_put(self):
        import curses
        report = hwtest_tui.Report(["h7"], 0.0)
        report.feed("HWTEST START: H7 Prototype hardware test, 1 test(s): h7", 0.0)
        for i in range(100):
            report.feed(f"line {i:03}", 1.0)
        view = hwtest_tui.View(show_log=True)
        self.assertIn("line 099", self.text(report, 1.0, view))
        for _ in range(5):
            hwtest_tui.press(curses, curses.KEY_UP, report, view)
        shown = self.text(report, 1.0, view)
        self.assertTrue(view.show_log)
        self.assertIn("line 094", shown)
        self.assertNotIn("line 095", shown)
        report.feed("one more", 2.0)  # new text does not move what is being read
        shown = self.text(report, 2.0, view)
        self.assertIn("line 094", shown)
        self.assertNotIn("line 095", shown)
        hwtest_tui.press(curses, ord("g"), report, view)
        self.assertIn("HWTEST START", self.text(report, 2.0, view))
        hwtest_tui.press(curses, ord("G"), report, view)
        self.assertIn("one more", self.text(report, 2.0, view))

    def test_every_size_scroll_and_glyph_set_draws(self):
        for stop in ("HWTEST START", "[rtc]", "86.6 MHz", "HWTEST RESULT"):
            report, now = self.play(until=stop)
            for width, height in ((20, 5), (64, 16), (80, 24), (200, 60)):
                for view in (hwtest_tui.View(), hwtest_tui.View("usb"), hwtest_tui.View("h7", scroll=999),
                             hwtest_tui.View(show_log=True)):
                    self.text(report, now, view, width, height, glyphs=hwtest_tui.ASCII).encode("ascii")

    def test_old_output_before_the_reset_is_ignored(self):
        report = hwtest_tui.Report(["ram"], 0.0)
        report.feed("HWTEST RESULT: PASS (old)", 1.0)
        self.assertIsNone(report.verdict)
        self.assertIn("waiting for the board", self.text(report, 1.0))


class Command(unittest.TestCase):
    def run_cmd(self, *argv, device=0x483, verdict="PASS"):
        ran = []
        with tempfile.TemporaryDirectory() as tmp, \
                mock.patch.object(build, "run", lambda ui, cmd, **kw: ran.append([str(c) for c in cmd])), \
                mock.patch.object(build, "ensure_toolchain_on_path"), \
                mock.patch.object(build, "require_artifact", return_value=Path(tmp, "H7-HwTest.bin")), \
                mock.patch.object(build, "require_cli", return_value="/cli"), \
                mock.patch.object(build, "resolve_vcp_port", return_value="/dev/vcp"), \
                mock.patch.object(build.stlink, "probe_device_id", return_value=(device, "no target\n")), \
                mock.patch.object(build, "hwtest_monitor", return_value=verdict) as monitor, \
                redirect_stdout(io.StringIO()):
            Path(tmp, "H7-HwTest.bin").write_bytes(b"x")
            code = build.do_hwtest(QUIET, parse(*argv))
        return code, ran, monitor

    def test_build_only(self):
        code, ran, monitor = self.run_cmd("--flash", "--ram")
        self.assertEqual((code, len(ran)), (0, 2))
        self.assertIn("-DH7_HWTEST=ram;flash", ran[0])
        monitor.assert_not_called()

    def test_run_programs_sector_0_and_returns_the_verdict(self):
        for verdict, expected in (("PASS", 0), ("FAIL", 1), ("INCOMPLETE", 3), (None, 1)):
            code, ran, monitor = self.run_cmd("--leds", "--run", verdict=verdict)
            self.assertEqual(code, expected)
        self.assertEqual(ran[2][0], "/cli")
        self.assertEqual(ran[2][-2:], ["0x08000000", "-v"])  # the monitor resets, once it is listening
        self.assertEqual(monitor.call_args.args[1], ["/cli", "-c", *build.SWD_CONNECT.split(), "-rst"])
        with mock.patch.object(build.hwtest_tui, "available", return_value=True):
            self.assertTrue(self.run_cmd("--leds", "--run")[2].call_args.kwargs["tui"])
            self.assertFalse(self.run_cmd("--leds", "--run", "--no-tui")[2].call_args.kwargs["tui"])

    def test_refusals(self):
        with self.assertRaisesRegex(build.FriendlyError, "Choose what to test"):
            build.do_hwtest(QUIET, parse())
        with self.assertRaisesRegex(build.FriendlyError, "power on J13"):
            self.run_cmd("--ram", "--run", device=None)
        with redirect_stderr(io.StringIO()), self.assertRaises(SystemExit):
            parse("--nope")

    def test_exit_code_reaches_the_shell(self):
        with mock.patch.object(build, "do_hwtest", return_value=3):
            self.assertEqual(build.main(["hwtest", "--ram"]), 3)


if __name__ == "__main__":
    unittest.main()
