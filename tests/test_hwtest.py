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

build = load_build_module()
QUIET = build.UI("off")
HW = REPO_ROOT / "HwTest"


def parse(*argv):
    return build.make_parser().parse_args(["hwtest", *argv])


class TestList(unittest.TestCase):
    def test_same_names_everywhere(self):
        cmake = re.search(r"set\(H7_HWTEST_NAMES ([^)]*)\)", (HW / "CMakeLists.txt").read_text()).group(1).split()
        main = (HW / "Src" / "main.c").read_text()
        guards = re.findall(r'#if HWTEST_(\w+)\n    \{"(\w+)"', main)
        self.assertEqual(tuple(cmake), hwtest.NAMES)
        self.assertEqual(tuple(name for _, name in guards), hwtest.NAMES)
        self.assertTrue(all(guard == name.upper() for guard, name in guards))

    def test_selection(self):
        self.assertEqual(hwtest.select(["flash", "ram"], False), ["ram", "flash"])  # firmware order
        every = hwtest.select([], True)
        self.assertEqual([n for n in hwtest.NAMES if n not in every], ["usb", "uart", "loop"])
        self.assertIn("usb", hwtest.select(["usb"], True))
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
        self.assertEqual(monitor.call_args.args[1], ["/cli", "-c", "port=SWD", "-rst"])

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
