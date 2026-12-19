"""Hardware test firmware on SparkCore (HwTest/) and ./build.py hwtest. No
hardware: the programmer and the SparkCore host tool are mocked. SparkCore's
own runner, protocol and live view are tested in SparkCore."""
import io
import re
import subprocess
import tempfile
import unittest
from contextlib import redirect_stderr, redirect_stdout
from pathlib import Path
from unittest import mock

from test_tools_support import REPO_ROOT, load_build_module

import json

import hwtest

build = load_build_module()
QUIET = build.UI("off")
HW = REPO_ROOT / "HwTest"


def parse(*argv):
    return build.make_parser().parse_args(["hwtest", *argv])


class TestList(unittest.TestCase):
    def test_same_names_everywhere(self):
        """board.json is the one list; every test and benchmark it names has its function."""
        manifest = json.loads((HW / "board.json").read_text())
        self.assertEqual(hwtest.NAMES, tuple(t["name"] for t in manifest["tests"]))
        sources = "".join(p.read_text() for p in (HW / "src").glob("*.c"))
        for name in hwtest.NAMES:
            self.assertRegex(sources, rf"void test_{name.replace('-', '_')}_run\(void\)")
        self.assertEqual(hwtest.BENCH_NAMES, tuple(b["name"] for b in manifest["benchmarks"]))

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
        self.assertEqual(pick((HW / "src" / "port.c").read_text()), app)

    def test_flash_test_stays_out_of_the_slots(self):
        offset = int(re.search(r"#define FLASH_TEST_OFFSET (0x\w+?)u", (HW / "src" / "test_memory.c").read_text()).group(1), 16)
        text = (REPO_ROOT / "Bootloader" / "board_config.h").read_text()
        end = build.board_macro(text, "BOARD_SLOT_B_BASE") + build.board_macro(text, "BOARD_SLOT_B_SIZE")
        self.assertGreaterEqual(0x90000000 + offset, end)
        self.assertLessEqual(offset + 0x40000, 0x04000000)
        self.assertEqual(offset % 0x40000, 0)

    def test_memory_clock_sweep(self):
        """Steps rise from slow to the chip's 100 MHz limit and include exactly
        what CubeMX sets up for the bootloader and the application."""
        source = (HW / "src" / "test_memory.c").read_text()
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
        io = (HW / "src" / "test_io.c").read_text()
        analog = (HW / "src" / "test_analog.c").read_text()
        arr = lambda name, text: [int(v) for v in re.findall(r"\d+", re.search(rf"\b{name}\[\] = \{{(.*?)\}};", text, re.S).group(1))]
        sd = list(zip(arr("s_sd_khz", io), arr("s_sd_div", io)))
        for khz, div in sd:
            self.assertEqual(khz, 200000 // (2 * div))
        can = [tuple(map(int, row)) for row in re.findall(r"\{(\d+)u, (\d+)u, (\d+)u, (\d+)u\}", re.search(r"s_can_steps\[\] = (.*);", io).group(1))]
        for kbit, prescaler, seg1, seg2 in can:
            self.assertEqual(kbit * prescaler * (1 + seg1 + seg2), 25000)
        uart, adc, dac = arr("s_bauds", io), arr("s_adc_rates", analog), arr("s_dac_rates", analog)
        for steps, last in ((sd, (50000, 2)), (can, (5000, 1, 3, 1)), (uart, 130000000 // 8), (adc, 80000), (dac, 1000000)):
            self.assertGreater(len(steps), 2)
            self.assertEqual(steps, sorted(steps))
            self.assertEqual(steps[-1], last)
        bus_max = {b["test"]: b["max"] for b in json.loads((HW / "board.json").read_text())["buses"]}
        self.assertEqual((bus_max["sd"], bus_max["can"], bus_max["uart"], bus_max["adc"], bus_max["dac"]),
                         (sd[-1][0], can[-1][0], uart[-1], adc[-1], dac[-1]))

    def test_core_clock_sweep_ends_at_the_maximum(self):
        steps = re.search(r"steps\[\] = \{(.*)\};", (HW / "src" / "test_h7.c").read_text()).group(1)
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

    def test_image_is_the_first_two_sectors(self):
        """256 KiB: the bootloader sector and metadata copy 0; copy 1, persist
        and provisioning lie past it (and a full ./build.py flash restores)."""
        ld = (HW / "hwtest.ld").read_text()
        self.assertIn("ORIGIN = 0x08000000, LENGTH = 256K", ld)
        text = (REPO_ROOT / "Bootloader" / "board_config.h").read_text()
        self.assertEqual(build.load_board_layout().bootloader_size, 128 * 1024)
        for macro in ("BOARD_META_COPY1_ADDR", "BOARD_PERSIST_ADDR", "BOARD_PROVISION_ADDR"):
            if re.search(rf"#define {macro}\b", text):
                self.assertGreaterEqual(build.board_macro(text, macro), 0x08040000, macro)

    def test_image_opts_out_of_bootloader_copies(self):
        self.assertIn("LAUNCHCORE_BOOTLOADER_COPIES=0", (HW / "CMakeLists.txt").read_text())

    def test_sparkcore_is_pinned_to_a_commit(self):
        fetch = (REPO_ROOT / "cmake" / "sparkcore_fetch.cmake").read_text()
        self.assertRegex(fetch, r"GIT_TAG [0-9a-f]{40}\b")
        self.assertIn('include("${H7_ROOT}/cmake/sparkcore_fetch.cmake")', (HW / "CMakeLists.txt").read_text())

    def test_no_vrefbuf(self):
        """VREFBUF damages the chip: the test image never names it."""
        for path in [*(HW / "src").glob("*"), HW / "CMakeLists.txt"]:
            self.assertNotRegex(path.read_text(), r"(?i)vrefbuf\w*\s*(->|_|\()", path.name)

    def test_header_pins_are_unused_by_the_board(self):
        source = (HW / "src" / "test_io.c").read_text()
        pins = re.findall(r"HP\(([A-H]), (\d+), (\d+)\)", source)
        self.assertEqual(len(pins), 25)
        ioc = next(REPO_ROOT.glob("*.ioc")).read_text()
        for port, bit, _ in pins:
            self.assertIsNone(re.search(rf"^P{port}{bit}[.\-(]", ioc, re.M), f"P{port}{bit} is used in the IOC")


class Command(unittest.TestCase):
    def run_cmd(self, *argv, device=0x483, code=0):
        ran, host = [], []

        def fake_subprocess_run(cmd, **kw):
            host.append([str(c) for c in cmd])
            return subprocess.CompletedProcess(cmd, code)

        with tempfile.TemporaryDirectory() as tmp, \
                mock.patch.object(build, "run", lambda ui, cmd, **kw: ran.append([str(c) for c in cmd])), \
                mock.patch.object(build, "ensure_toolchain_on_path"), \
                mock.patch.object(build, "require_artifact", return_value=Path(tmp, "H7-HwTest.bin")), \
                mock.patch.object(build, "require_cli", return_value="/cli"), \
                mock.patch.object(build, "resolve_vcp_port", return_value="/dev/vcp"), \
                mock.patch.object(build.swd_link, "find_openocd", return_value="/openocd"), \
                mock.patch.object(build.hwtest, "sparkcore_dir", return_value=Path(tmp, "sc")), \
                mock.patch.object(build.stlink, "probe_device_id", return_value=(device, "no target\n")), \
                mock.patch.object(build.subprocess, "run", fake_subprocess_run), \
                redirect_stdout(io.StringIO()):
            Path(tmp, "H7-HwTest.bin").write_bytes(b"x")
            Path(tmp, "sc", "tools").mkdir(parents=True)
            Path(tmp, "sc", "tools", "sparkcore.py").write_text("")
            result = build.do_hwtest(QUIET, parse(*argv))
        return result, ran, host

    def test_build_only(self):
        code, ran, host = self.run_cmd("--flash", "--ram", "--bench", "memory", "cpu")
        self.assertEqual((code, len(ran), host), (0, 2, []))
        self.assertIn("-DSPARKCORE_TESTS=ram;flash", ran[0])
        self.assertIn("-DSPARKCORE_BENCHMARKS=cpu;memory", ran[0])  # board.json order
        self.assertIn("-UFETCHCONTENT_SOURCE_DIR_SEDSSPARKCORE", ran[0])

    def test_local_sparkcore(self):
        with tempfile.TemporaryDirectory() as tmp:
            Path(tmp, "cmake").mkdir()
            Path(tmp, "cmake", "sparkcore.cmake").write_text("")
            _, ran, _ = self.run_cmd("--ram", "--sparkcore", tmp)
        self.assertIn(f"-DFETCHCONTENT_SOURCE_DIR_SEDSSPARKCORE={Path(tmp).resolve()}", ran[0])

    def test_run_programs_and_hands_over_to_sparkcore(self):
        for exit_code, expected in ((0, 0), (1, 1), (3, 3), (4, 1)):
            code, ran, host = self.run_cmd("--leds", "--run", "--no-tui", code=exit_code)
            self.assertEqual(code, expected)
        self.assertEqual(ran[2][0], "/cli")
        self.assertEqual(ran[2][-2:], ["0x08000000", "-v"])  # SparkCore resets once it is listening
        cmd = host[0]
        self.assertEqual(cmd[2:5], ["run", "--board", str(HW)])
        self.assertIn("leds", cmd)
        self.assertIn("--plain", cmd)
        self.assertEqual(cmd[cmd.index("--connect") + 1], build.SWD_CONNECT)
        _, _, host = self.run_cmd("--all", "--all-bench", "--run", "--port", "/dev/x")
        self.assertEqual(host[0][host[0].index("--uart") + 1], "/dev/vcp")
        self.assertNotIn("--connect", host[0])
        self.assertEqual(host[0][host[0].index("--bench") + 1:host[0].index("--bench") + 1 + len(hwtest.BENCH_NAMES)],
                         list(hwtest.BENCH_NAMES))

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
