"""Hardware test firmware on SparkCore (HwTest/) and ./build.py hwtest. No
hardware: the programmer and the SparkCore host tool are mocked. SparkCore's
own runner, protocol and live view are tested in SparkCore."""
import io
import re
import sys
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
MANIFEST = json.loads((HW / "board.json").read_text())
NAMES = [t["name"] for t in MANIFEST["tests"]]
BENCH_NAMES = [b["name"] for b in MANIFEST["benchmarks"]]


def spark_board():
    """SparkCore's BoardTests for HwTest/board.json: $SPARKCORE_DIR's checkout or the pinned one in
    .deps/ (./build.py hwtest fetches it). Tests that need it skip without it."""
    try:
        return hwtest.board(fetch=False)
    except LookupError as error:
        raise unittest.SkipTest(f"SparkCore not here ({error}); set SPARKCORE_DIR or run ./build.py hwtest") from None


def image_end_problems(config: str, ld: str) -> list[str]:
    """What the docs promise about the 256 KiB test image: metadata copy 0 (0x08020000) is inside it
    and erased by --run; metadata copy 1, persist and provisioning start at or after its end."""
    m = re.search(r"FLASH \(rx\)\s*: ORIGIN = (0x[0-9A-Fa-f]+), LENGTH = (\d+)K", ld)
    end = int(m.group(1), 16) + int(m.group(2)) * 1024
    macro = lambda name: build.board_macro(config, name)
    problems = [f"{name} 0x{macro(name):08X} is inside the image (ends 0x{end:08X})"
                for name in ("BOARD_METADATA1_BASE", "BOARD_PERSIST_BASE", "BOARD_PROVISION_BASE") if macro(name) < end]
    if macro("BOARD_METADATA0_BASE") != 0x08020000 or macro("BOARD_METADATA0_BASE") >= end:
        problems.append("metadata copy 0 is not the sector at 0x08020000 the image erases")
    return problems


def rising_to(values, top) -> bool:
    """Strictly rising, ending exactly at top."""
    return all(a < b for a, b in zip(values, values[1:])) and values[-1] == top


def parse(*argv):
    """The top-level namespace of ./build.py hwtest ...; do_hwtest parses the rest with SparkCore."""
    return build.parse_args(["hwtest", *argv])


def options(*argv):
    """The hardware test options, as do_hwtest sees them."""
    return build.hwtest_args(parse(*argv))


class TestList(unittest.TestCase):
    def test_same_names_everywhere(self):
        """board.json is the one list; every test it names has its function (SparkCore's check too)."""
        sources = "".join(p.read_text() for p in (HW / "src").glob("*.c"))
        for name in NAMES:
            self.assertRegex(sources, rf"void test_{name.replace('-', '_')}_run\(void\)")
        board = spark_board()
        self.assertEqual(board.names, NAMES)
        self.assertEqual(board.bench_names, BENCH_NAMES)
        self.assertEqual(board.port_problems(), [])

    def test_selection(self):
        board = spark_board()
        chosen = lambda *argv: board.chosen(options(*argv)[1])[0]
        self.assertEqual(chosen("--flash", "--ram"), ["ram", "flash"])  # firmware order
        every = chosen("--all")
        self.assertEqual([n for n in NAMES if n not in every], ["led-fun", "usb", "uart", "loop"])
        self.assertEqual(chosen("--led-fun"), ["led-fun"])
        self.assertIn("usb", chosen("--usb", "--all"))
        self.assertEqual(chosen("--all-sdmmc"), [name for name in every if name != "sd"])
        self.assertEqual(chosen("--all-no-sd"), chosen("--all-sdmmc"))
        self.assertIn("sd", every)
        self.assertEqual(chosen("--full"), [n for n in NAMES if n != "led-fun"])
        self.assertEqual(len(board.needs(["uart", "ram"])), 1)

    def test_help_lists_every_test(self):
        out = io.StringIO()
        with redirect_stdout(out), self.assertRaises(SystemExit):
            build.hwtest_parser(spark_board()).parse_args(["-h"])
        for name in NAMES:
            self.assertIn(f"--{name}", out.getvalue())
        for option in ("--all-sdmmc", "--all-bench", "--run", "--link", "--stm32prog-connect"):
            self.assertIn(option, out.getvalue())
        self.assertIn("hwtest", build.make_parser().format_help())

    def test_doc_covers_every_test(self):
        doc = (REPO_ROOT / "docs" / "hardware-tests.md").read_text()
        for name in NAMES:
            self.assertIn(f"`--{name}`", doc)

    def test_the_tool_only_finds_sparkcore(self):
        """tools/hwtest.py is SparkCore's tools/board_hwtest.py.example: no selection, protocol or
        exit-code logic of its own."""
        tool = (REPO_ROOT / "tools" / "hwtest.py").read_text()
        for name in ("def select", "def needs", "EXIT_CODES", "def run_command"):
            self.assertNotIn(name, tool)
        example = spark_board().sparkcore_dir / "tools" / "board_hwtest.py.example"
        self.assertEqual(tool, example.read_text())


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
        self.assertEqual(image_end_problems(text, ld), [])

    def test_image_end_check_catches_a_moved_base(self):
        """Fail first: the check above finds a region that moved into the image."""
        ld = (HW / "hwtest.ld").read_text()
        text = (REPO_ROOT / "Bootloader" / "board_config.h").read_text()
        for name in ("BOARD_METADATA1_BASE", "BOARD_PERSIST_BASE", "BOARD_PROVISION_BASE"):
            moved = re.sub(rf"(#define {name}) 0x[0-9A-Fa-f]+u", r"\1 0x08030000u", text)
            self.assertNotEqual(moved, text, name)
            self.assertEqual(len(image_end_problems(moved, ld)), 1, name)
        moved = re.sub(r"(#define BOARD_METADATA0_BASE) 0x[0-9A-Fa-f]+u", r"\1 0x08040000u", text)
        self.assertEqual(len(image_end_problems(moved, ld)), 1)

    def test_image_opts_out_of_bootloader_copies(self):
        self.assertIn("LAUNCHCORE_BOOTLOADER_COPIES=0", (HW / "CMakeLists.txt").read_text())

    def test_sparkcore_is_pinned_to_a_commit(self):
        fetch = (REPO_ROOT / "cmake" / "sparkcore_fetch.cmake").read_text()
        self.assertRegex(fetch, r"(?m)^set\(SPARKCORE_REF [0-9a-f]{40}\)")
        self.assertIn("GIT_TAG ${SPARKCORE_REF}", fetch)
        self.assertIn('include("${H7_ROOT}/cmake/sparkcore_fetch.cmake")', (HW / "CMakeLists.txt").read_text())

    def test_no_vrefbuf(self):
        """VREFBUF damages the chip: the test image never names it."""
        for path in [*(HW / "src").glob("*"), HW / "CMakeLists.txt"]:
            self.assertNotRegex(path.read_text(), r"(?i)vrefbuf\w*\s*(->|_|\()", path.name)

    def test_no_vrefbuf_and_no_option_byte_writes(self):
        """SparkCore's hard rules over everything HwTest/ compiles, also without SparkCore here
        (its own check, sparkcore.safety, runs in SparkCoreRules when it is)."""
        vrefbuf = re.compile(r"VREFBUF|0x58003C00|RCC_APB4ENR_VREFEN", re.IGNORECASE)
        option = re.compile(r"OPTKEYR|OPTSTART|OPTSTRT|OB_Unlock|OBProgram|OB_Launch|0x08192A3B|0x4C5D6E7F|"
                            r"OPTSR_PRG|OPTSR2_PRG|BOOT_PRG|WPSN_PRG|PRAR_PRG|SCAR_PRG", re.IGNORECASE)
        paths = [*(HW / "src").glob("*.[ch]"), HW / "CMakeLists.txt", HW / "hwtest.ld"]
        self.assertGreater(len(paths), 5)
        for path in paths:
            for n, line in enumerate(path.read_text().splitlines(), 1):
                self.assertNotRegex(line, vrefbuf, f"{path.name}:{n}")
                self.assertNotRegex(line, option, f"{path.name}:{n}")
        self.assertIn("FLASH->OPTSR2_CUR", (HW / "src" / "test_h7.c").read_text())  # read, the _CUR register

    def test_header_pins_are_unused_by_the_board(self):
        source = (HW / "src" / "test_io.c").read_text()
        pins = re.findall(r"HP\(([A-H]), (\d+), (\d+)\)", source)
        self.assertEqual(len(pins), 25)
        ioc = next(REPO_ROOT.glob("*.ioc")).read_text()
        for port, bit, _ in pins:
            self.assertIsNone(re.search(rf"^P{port}{bit}[.\-(]", ioc, re.M), f"P{port}{bit} is used in the IOC")


class Command(unittest.TestCase):
    def setUp(self):
        self.spark = spark_board().sparkcore_dir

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
                mock.patch.object(build.stlink, "probe_device_id", return_value=(device, "no target\n")), \
                mock.patch.object(build.subprocess, "run", fake_subprocess_run), \
                mock.patch.object(build.hwtest, "_head", return_value=""), \
                redirect_stderr(io.StringIO()), \
                redirect_stdout(io.StringIO()):
            Path(tmp, "H7-HwTest.bin").write_bytes(b"x")
            result = build.do_hwtest(QUIET, parse(*argv))
        return result, ran, host

    def test_build_only(self):
        code, ran, host = self.run_cmd("--flash", "--ram", "--bench", "memory", "cpu")
        self.assertEqual((code, len(ran), host), (0, 2, []))
        self.assertIn("-DSPARKCORE_TESTS=ram;flash", ran[0])
        self.assertIn("-DSPARKCORE_BENCHMARKS=cpu;memory", ran[0])  # board.json order
        # The image is built from the SparkCore the host tool comes from.
        self.assertIn(f"-DFETCHCONTENT_SOURCE_DIR_SEDSSPARKCORE={self.spark}", ran[0])

    def test_local_sparkcore(self):
        _, ran, _ = self.run_cmd("--ram", "--sparkcore", str(self.spark))
        self.assertIn(f"-DFETCHCONTENT_SOURCE_DIR_SEDSSPARKCORE={self.spark}", ran[0])
        with tempfile.TemporaryDirectory() as tmp, self.assertRaisesRegex(build.FriendlyError, "not a SparkCore"):
            self.run_cmd("--ram", "--sparkcore", tmp)

    def test_run_programs_and_hands_over_to_sparkcore(self):
        for exit_code, expected in ((0, 0), (1, 1), (3, 3), (4, 1)):
            code, ran, host = self.run_cmd("--leds", "--run", "--no-tui", code=exit_code)
            self.assertEqual(code, expected)
        self.assertEqual(ran[2][0], "/cli")
        self.assertEqual(ran[2][-2:], ["0x08000000", "-v"])  # SparkCore resets once it is listening
        cmd = host[0]
        self.assertEqual(cmd[1], str(self.spark / "tools" / "sparkcore.py"))
        self.assertEqual(cmd[2:5], ["run", "--board", str(HW)])
        self.assertIn("leds", cmd)
        self.assertIn("--plain", cmd)
        self.assertEqual(cmd[cmd.index("--connect") + 1], build.SWD_CONNECT)
        _, _, host = self.run_cmd("--all", "--all-bench", "--run", "--port", "/dev/x")
        self.assertEqual(host[0][host[0].index("--uart") + 1], "/dev/vcp")
        self.assertNotIn("--connect", host[0])
        self.assertEqual(host[0][host[0].index("--bench") + 1:host[0].index("--bench") + 1 + len(BENCH_NAMES)],
                         BENCH_NAMES)

    def test_refusals(self):
        with self.assertRaisesRegex(build.FriendlyError, "Choose what to test"):
            build.do_hwtest(QUIET, parse())
        with self.assertRaisesRegex(build.FriendlyError, "power on J13"):
            self.run_cmd("--ram", "--run", device=None)
        with redirect_stderr(io.StringIO()), self.assertRaises(SystemExit):
            build.do_hwtest(QUIET, parse("--nope"))
        with redirect_stderr(io.StringIO()), self.assertRaises(SystemExit):
            build.parse_args(["build", "--ram"])  # only hwtest takes options the top level does not know



class ExitCode(unittest.TestCase):
    """Without SparkCore: the top level hands everything after "hwtest" over untouched."""

    def test_exit_code_reaches_the_shell(self):
        with mock.patch.object(build, "do_hwtest", return_value=3) as do_hwtest:
            self.assertEqual(build.main(["hwtest", "--ram", "--bench", "cpu"]), 3)
        self.assertEqual(do_hwtest.call_args.args[1].hwtest_argv, ["--ram", "--bench", "cpu"])


class HelpWithoutSparkCore(unittest.TestCase):
    def test_short_list_from_board_json(self):
        out = io.StringIO()
        with mock.patch.object(build.hwtest, "find_sparkcore", side_effect=LookupError("none")), \
                mock.patch.object(build.hwtest, "board", side_effect=AssertionError("would fetch")), \
                redirect_stdout(out), self.assertRaises(SystemExit) as stop:
            build.do_hwtest(QUIET, build.parse_args(["hwtest", "-h"]))
        self.assertEqual(stop.exception.code, 0)
        for name in NAMES:
            self.assertIn(f"--{name}", out.getvalue())
        self.assertIn("is not here yet", out.getvalue())


class SparkCoreRules(unittest.TestCase):
    """The H7 checks SparkCore 0.1 kept for its copy of this port (now here): every bus is swept
    from slow to the most the hardware supports, the core clock's 550 MHz only when CPUFREQ_BOOST
    is already set (read, never written), the test image and its scratch sector, the power rule,
    and SparkCore's safety check over HwTest/."""

    @classmethod
    def setUpClass(cls):
        cls.src = {p.name: p.read_text() for p in (HW / "src").glob("*.c")}
        cls.bus_max = {b["test"]: b["max"] for b in MANIFEST["buses"]}

    def define(self, text, name):
        return int(re.search(rf"#define {name} (\d+)u", text).group(1))

    def test_every_bus_has_a_sweep(self):
        self.assertEqual(set(self.bus_max), {"h7", "ram", "flash", "adc", "dac", "sd", "can", "uart"})

    def table(self, text, name):
        m = re.search(rf"\b{name}\[\]\s*=\s*\{{([^}}]*)\}}", text)
        self.assertTrue(m, name)
        return [int(v.strip().rstrip("u"), 0) for v in m.group(1).split(",") if v.strip()]

    def test_sweeps_rise_strictly_to_the_top(self):
        for test, file, rates in (("adc", "test_analog.c", "s_adc_rates"), ("dac", "test_analog.c", "s_dac_rates"),
                                  ("sd", "test_io.c", "s_sd_khz"), ("uart", "test_io.c", "s_bauds")):
            self.assertTrue(rising_to(self.table(self.src[file], rates), self.bus_max[test]), test)
        io_c = self.src["test_io.c"]
        kbit = [int(m) for m in re.findall(r"\{(\d+)u, \d+u, \d+u, \d+u\}", io_c.split("s_can_steps[] =")[1].split(";")[0])]
        self.assertTrue(rising_to(kbit, self.bus_max["can"]), "can")
        khz = [int(m) for m in re.findall(r"\{(\d+)u, RCC_OSPICLKSOURCE", self.src["test_memory.c"])]
        self.assertTrue(rising_to(khz, self.bus_max["ram"]), "memory table ends at SWEEP_MAX_KHZ")
        self.assertFalse(rising_to([1, 2, 2, 3], 3))  # equal neighbours are not rising

    def test_tops_are_named_in_the_firmware(self):
        for test, file, top in (("adc", "test_analog.c", "ADC_MAX_HZ"), ("dac", "test_analog.c", "DAC_MAX_RATE"),
                                ("sd", "test_io.c", "SD_MAX_KHZ"), ("uart", "test_io.c", "UART_MAX_BAUD"),
                                ("can", "test_io.c", "CAN_MAX_KBIT"), ("ram", "test_memory.c", "SWEEP_MAX_KHZ")):
            self.assertEqual(self.define(self.src[file], top), self.bus_max[test], test)
        for top in ("ADC_MAX_HZ", "DAC_MAX_RATE", "SD_MAX_KHZ", "UART_MAX_BAUD"):
            self.assertRegex("".join(self.src.values()), rf"\.max_(?:rate|baud) = {top}", top)
        self.assertEqual(self.bus_max["ram"], self.bus_max["flash"])
        self.assertEqual(self.src["test_memory.c"].count("if (!steps_ok()) return;"), 2, "both tests check the table first")

    def test_core_clock_boost_is_only_read(self):
        text = self.src["test_h7.c"]
        steps = re.search(r"s_clock_steps\[\] = \{(.*?)\};", text, re.S).group(1)
        khz = [5000 * int(n) // int(p) for n, p in re.findall(r"\{(\d+), (\d+)\}", steps)]
        self.assertTrue(rising_to(khz, self.bus_max["h7"]))
        self.assertIn(520000, khz, "the firmware's own clock is a step")
        self.assertIn("FLASH->OPTSR2_CUR", text)
        self.assertRegex(text, r"\.max_rate = boost \? khz\[CLOCK_STEPS - 1u\] : FIRMWARE_KHZ")

    def test_scratch_sector(self):
        ld = (HW / "hwtest.ld").read_text()

        def number(name):
            m = re.search(rf"\b{name} = (0x[0-9A-Fa-f]+)(?: \+ (0x[0-9A-Fa-f]+))?;", ld)
            self.assertTrue(m, name)
            return int(m.group(1), 16) + (int(m.group(2), 16) if m.group(2) else 0)
        start, end = number("__spk_scratch_start"), number("__spk_scratch_end")
        self.assertGreaterEqual(start, number("__spk_hyperflash_slot_b_end"))
        self.assertLessEqual(end, number("__spk_hyperflash_end"))
        text = (REPO_ROOT / "Bootloader" / "board_config.h").read_text()
        self.assertEqual(number("__spk_hyperflash_slot_b_end"),
                         build.board_macro(text, "BOARD_SLOT_B_BASE") + build.board_macro(text, "BOARD_SLOT_B_SIZE"))
        self.assertEqual(number("__spk_hyperflash_end"),
                         build.board_macro(text, "BOARD_HYPERFLASH_BASE") + build.board_macro(text, "BOARD_HYPERFLASH_BYTES"))
        self.assertEqual((start - number("__spk_hyperflash_slot_b_end")) % 0x40000, 0, "a whole HyperFlash sector")
        mem = self.src["test_memory.c"]
        hexdef = lambda name: int(re.search(rf"#define {name} (0x[0-9A-F]+)u", mem).group(1), 16)
        self.assertEqual((start, end), (hexdef("FLASH_MAP") + hexdef("FLASH_TEST_OFFSET"),
                                        hexdef("FLASH_MAP") + hexdef("FLASH_TEST_OFFSET") + hexdef("FLASH_SECTOR")))
        self.assertIn("FLASH_TEST_OFFSET", mem.split("h7_flash_bench_place")[1], "the exec benchmark writes the same sector")
        for name in ("test_h7.c", "bench_port.c"):
            self.assertIn("__spk_flash_end", self.src[name])
        self.assertNotIn("0x08020000", self.src["test_h7.c"])

    def test_power_rule_is_documented(self):
        self.assertIn("6 to 8.4 V, never above 10 V", (HW / "README.md").read_text())
        self.assertIn("Never above 10 V", MANIFEST["power_note"])

    def test_sparkcore_safety_check(self):
        board = spark_board()
        sys.path.insert(0, str(board.sparkcore_dir / "host"))
        from sparkcore import safety
        self.assertEqual(safety.scan(HW), [])


if __name__ == "__main__":
    unittest.main()
