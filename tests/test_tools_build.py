import io
import re
import subprocess
import sys
import tempfile
import unittest
from contextlib import redirect_stdout
from pathlib import Path
from types import SimpleNamespace
from unittest import mock

from test_tools_support import LAUNCHCORE, REPO_ROOT, SLOT_A, SLOT_B, load_build_module, make_image

import stlink

build = load_build_module()
QUIET = build.UI("off")
CLI = "/opt/ST/STM32_Programmer_CLI"


def parse(*argv):
    return build.make_parser().parse_args(list(argv))


class ParserTests(unittest.TestCase):
    def test_flash_defaults(self):
        args = parse("flash")
        self.assertEqual(args.stage, "all")
        self.assertEqual(args.stm32prog_connect, "port=SWD")
        self.assertFalse(args.erase_persist or args.keep_persist or args.no_build)
        self.assertEqual(build.build_type_from_args(args), "Debug")

    def test_flash_options(self):
        args = parse("flash", "--release", "--stage", "app", "--port", "/dev/cu.x", "--no-build",
                     "--stm32prog-cli", "/x/cli", "--stm32prog-connect", "port=SWD mode=UR")
        self.assertEqual((args.stage, args.port, args.stm32prog_cli), ("app", "/dev/cu.x", "/x/cli"))
        self.assertEqual(build.build_type_from_args(args), "Release")

    def test_mutually_exclusive(self):
        with redirect_stdout(io.StringIO()), mock.patch("sys.stderr", io.StringIO()):
            for argv in (("flash", "--erase-persist", "--keep-persist"), ("build", "--debug", "--release"),
                         ("flash", "--stage", "nope"), ("build", "--sedsnet-ref", "feature")):
                with self.assertRaises(SystemExit):
                    parse(*argv)

    def test_build_options_and_configure_command(self):
        args = parse("build", "--release", "--encryption", "--key-file", "config/dev_e2e.key",
                     "--app-version", "1.4.2", "--bootloader-version", "3",
                     "--signing-key", "config/dev_bootloader_signing.key", "--sedsnet-ref", "dev",
                     "--no-watchdog")
        with mock.patch("os.getcwd", return_value=str(REPO_ROOT)):
            opts = build.options_from_args(args)
        cmd = build.configure_command(opts)
        self.assertEqual(cmd[:7], ["cmake", "-S", str(REPO_ROOT), "-B", str(REPO_ROOT / "build" / "Release"),
                                   "-G", "Ninja"])
        for flag in ("-DCMAKE_BUILD_TYPE=Release", "-DH7_ENABLE_ENCRYPTION=ON", "-DENABLE_BOARD_WATCHDOG=OFF",
                     "-DSEDSNET_GIT_REF=dev", "-DLAUNCHCORE_APP_VERSION=1.4.2", "-DH7_BOOTLOADER_VERSION=3",
                     f"-DCMAKE_TOOLCHAIN_FILE={REPO_ROOT / 'cmake' / 'gcc-arm-none-eabi.cmake'}"):
            self.assertIn(flag, cmd)
        self.assertTrue(any(c.startswith("-DH7_ENCRYPTION_KEY_FILE=/") for c in cmd))
        self.assertTrue(any(c.startswith("-DH7_BOOTLOADER_SIGNING_KEY_FILE=/") for c in cmd))
        self.assertEqual(build.build_command(opts), ["cmake", "--build", str(opts.build_dir), "--parallel"])

    def test_default_configure_leaves_cmake_defaults(self):
        cmd = build.configure_command(build.options_from_args(parse("build")))
        self.assertIn("-DCMAKE_BUILD_TYPE=Debug", cmd)
        self.assertIn("-DH7_ENABLE_ENCRYPTION=OFF", cmd)
        self.assertIn("-DENABLE_BOARD_WATCHDOG=ON", cmd)
        self.assertIn("-DSEDSNET_GIT_REF=main", cmd)
        self.assertFalse(any("APP_VERSION" in c or "BOOTLOADER_VERSION" in c or "KEY_FILE" in c for c in cmd))

    def test_option_validation(self):
        for argv in (("build", "--app-version", "1.2"), ("build", "--bootloader-version", "1"),
                     ("build", "--key-file", "config/dev_e2e.key"),
                     ("build", "--signing-key", "/nonexistent/key")):
            with self.assertRaises(build.FriendlyError):
                build.options_from_args(parse(*argv))


class BoardConfigTests(unittest.TestCase):
    def test_real_board_config(self):
        layout = build.load_board_layout()
        self.assertEqual(layout.flash_base, 0x08000000)
        self.assertEqual(layout.sector_bytes, 0x20000)
        self.assertEqual(layout.bootloader_sectors, [0])
        self.assertEqual(layout.metadata_sectors, [1, 2])
        self.assertEqual(layout.persist_sectors, [3, 4])
        self.assertEqual(layout.slot_a_base, SLOT_A)
        self.assertEqual(layout.slot_b_base, SLOT_B)
        self.assertEqual(build.bootloader_erase_sectors(layout, False), [1, 2])
        self.assertEqual(build.bootloader_erase_sectors(layout, True), [1, 2, 3, 4])

    def test_macro_parsing_is_literal_and_strict(self):
        text = ("#define BOARD_PERSIST_BASE 0x08060000u /* comment */\n"
                "#define XBOARD_PERSIST_BASE 0x1\n"
                "#define BOARD_PERSIST_SIZE (BOARD_X * 2)\n"
                "#define DUP 1\n#define DUP 2\n")
        self.assertEqual(build.board_macro(text, "BOARD_PERSIST_BASE"), 0x08060000)
        for name in ("BOARD_PERSIST_SIZE", "MISSING", "DUP"):
            with self.assertRaises(build.FriendlyError):
                build.board_macro(text, name)

    def test_missing_macro_fails_loudly(self):
        text = build.board_config_path().read_text().replace("#define BOARD_METADATA1_BASE", "// gone")
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "board_config.h"
            path.write_text(text)
            with self.assertRaisesRegex(build.FriendlyError, "BOARD_METADATA1_BASE"):
                build.load_board_layout(path)

    def test_unaligned_region_rejected(self):
        text = build.board_config_path().read_text().replace(
            "#define BOARD_PERSIST_BASE 0x08060000u", "#define BOARD_PERSIST_BASE 0x08061000u")
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "board_config.h"
            path.write_text(text)
            with self.assertRaisesRegex(build.FriendlyError, "whole internal flash sectors"):
                build.load_board_layout(path)


class ProgrammerTests(unittest.TestCase):
    def test_find_cli_order(self):
        which = lambda name: "/path/STM32_Programmer_CLI" if name == "STM32_Programmer_CLI" else None
        self.assertEqual(stlink.find_programmer_cli("/explicit", {"STM32_PROGRAMMER_CLI": "/env"}, which), "/explicit")
        self.assertEqual(stlink.find_programmer_cli(None, {"STM32_PROGRAMMER_CLI": "/env"}, which), "/env")
        self.assertEqual(stlink.find_programmer_cli(None, {}, which), "/path/STM32_Programmer_CLI")
        self.assertEqual(stlink.find_programmer_cli(None, {}, lambda n: None, locations=["/a", "/b"],
                                                    exists=lambda p: p == "/b"), "/b")
        self.assertIsNone(stlink.find_programmer_cli(None, {}, lambda n: None, locations=[],
                                                     exists=lambda p: False))

    def test_commands(self):
        self.assertEqual(stlink.program_command(CLI, "port=SWD", Path("/b/boot.bin"), 0x08000000, [2, 1]),
                         [CLI, "-c", "port=SWD", "-e", "1", "2", "-w", "/b/boot.bin", "0x08000000", "-v", "-rst"])
        self.assertEqual(stlink.reset_command(CLI, "port=SWD mode=UR"), [CLI, "-c", "port=SWD", "mode=UR", "-rst"])
        self.assertEqual(stlink.probe_command(CLI, "port=SWD freq=4000"), [CLI, "-c", "port=SWD", "freq=4000"])

    def test_parse_device_id(self):
        self.assertEqual(stlink.parse_device_id("\x1b[32mDevice ID   : 0x483\x1b[0m\n"), 0x483)
        self.assertIsNone(stlink.parse_device_id("Error: No STM32 target found!"))

    def fake_run(self, device_id="0x483", fail_program=False):
        calls = []

        def runner(cmd, **kwargs):
            calls.append(list(cmd))
            if kwargs.get("capture_output"):
                out = f"ST-LINK SN  : 003\nDevice ID   : {device_id}\nDevice name : STM32H72x/H73x\n"
                return subprocess.CompletedProcess(cmd, 0, out, "")
            if fail_program:
                raise subprocess.CalledProcessError(1, cmd)
            return subprocess.CompletedProcess(cmd, 0)
        return calls, runner

    def test_verify_target(self):
        calls, runner = self.fake_run()
        with redirect_stdout(io.StringIO()):
            build.verify_stm32_target(QUIET, CLI, "port=SWD", runner=runner)
        self.assertEqual(calls, [[CLI, "-c", "port=SWD"]])
        _, wrong = self.fake_run("0x450")
        with redirect_stdout(io.StringIO()), self.assertRaisesRegex(build.FriendlyError, "found 0x450"):
            build.verify_stm32_target(QUIET, CLI, "port=SWD", runner=wrong)

    def flash_bootloader(self, erase_persist, size=4096, **fake):
        layout = build.load_board_layout()
        with tempfile.TemporaryDirectory() as tmp:
            Path(tmp, build.BOOTLOADER_BIN).write_bytes(bytes(size))
            calls, runner = self.fake_run(**fake)
            with mock.patch.object(build.subprocess, "run", runner), redirect_stdout(io.StringIO()):
                build.flash_bootloader(QUIET, Path(tmp), layout, CLI, "port=SWD", erase_persist)
            return calls, str(Path(tmp, build.BOOTLOADER_BIN))

    def test_flash_bootloader_commands(self):
        calls, binary = self.flash_bootloader(False)
        self.assertEqual(calls, [[CLI, "-c", "port=SWD"],
                                 [CLI, "-c", "port=SWD", "-e", "1", "2", "-w", binary, "0x08000000", "-v", "-rst"]])
        calls, binary = self.flash_bootloader(True)
        self.assertEqual(calls[1][3:8], ["-e", "1", "2", "3", "4"])

    def test_flash_bootloader_refusals(self):
        with self.assertRaisesRegex(build.FriendlyError, "0x480"):
            self.flash_bootloader(False, device_id="0x480")
        with self.assertRaisesRegex(build.FriendlyError, "bootloader region"):
            self.flash_bootloader(False, size=0x20001)
        with self.assertRaisesRegex(build.FriendlyError, "failed"):
            self.flash_bootloader(False, fail_program=True)

    def test_detect_vcp(self):
        P = lambda dev, vid, pid: SimpleNamespace(device=dev, vid=vid, pid=pid)
        ports = [P("/dev/tty.usbmodem1", 0x0483, 0x374E), P("/dev/cu.usbmodem2", 0x0483, 0x374B),
                 P("/dev/cu.usbmodem3", 0x1234, 0x374F), P("/dev/cu.usbmodem4", 0x0483, 0x3754)]
        self.assertEqual(stlink.detect_vcp_ports(lambda: ports), ["/dev/cu.usbmodem1", "/dev/cu.usbmodem4"])
        self.assertEqual(build.resolve_vcp_port(None, lambda: ports[:1]), "/dev/cu.usbmodem1")
        self.assertEqual(build.resolve_vcp_port("/dev/x", lambda: []), "/dev/x")
        with self.assertRaisesRegex(build.FriendlyError, "Several"):
            build.resolve_vcp_port(None, lambda: ports)
        with self.assertRaisesRegex(build.FriendlyError, "--port"):
            build.resolve_vcp_port(None, lambda: [])


class CommandTests(unittest.TestCase):
    def test_recover_command(self):
        script = Path("/b/_deps/sedslaunchcore-src/tools/launchcore_recover.py")
        cmd = build.recover_command(script, "/dev/cu.x", Path("/b/a.img"), SLOT_A, 30,
                                    [CLI, "-c", "port=SWD", "-rst"])
        self.assertEqual(cmd, [sys.executable, str(script), "/dev/cu.x", "/b/a.img",
                               "--slot-base", "0x90040000", "--baud", "115200",
                               "--wait-for-bootloader", "30",
                               "--reset-command", f"{CLI} -c port=SWD -rst"])
        self.assertNotIn("--reset-command", build.recover_command(script, "/dev/cu.x", Path("/a"), SLOT_A, 5))

    @unittest.skipIf(LAUNCHCORE is None, "LaunchCore tools not found")
    def test_recover_flags_exist_upstream(self):
        upstream = (LAUNCHCORE / "tools" / "launchcore_recover.py").read_text(encoding="utf-8")
        cmd = build.recover_command(Path("/s"), "/dev/x", Path("/i"), SLOT_A, 5, [CLI, "-rst"])
        for flag in (arg for arg in cmd if arg.startswith("--")):
            self.assertIn(f'"{flag}"', upstream)

    def test_recover_script_requires_configured_build(self):
        with tempfile.TemporaryDirectory() as tmp:
            for config, hint in (("Debug", "./build.py build first"),
                                 ("Release", "./build.py build --release first")):
                with self.assertRaisesRegex(build.FriendlyError, re.escape(hint)):
                    build.launchcore_recover_script(Path(tmp, config))
            script = Path(tmp, "Release", "_deps", "sedslaunchcore-src", "tools", "launchcore_recover.py")
            script.parent.mkdir(parents=True)
            script.touch()
            self.assertEqual(build.launchcore_recover_script(Path(tmp, "Release")), script)

    def test_ota_test_package_commands(self):
        self.assertEqual(build.ota_command(Path("/ui/h7-ui"), "/dev/cu.usb", Path("/b/H7.h7fw"), True, Path("/k")),
                         ["/ui/h7-ui", "ota", "--port", "/dev/cu.usb", "/b/H7.h7fw", "--encrypt", "--key-file", "/k"])
        self.assertEqual(build.ota_command(Path("/u"), "p", Path("/f"), False, None), ["/u", "ota", "--port", "p", "/f"])
        self.assertEqual(build.test_command(),
                         [sys.executable, "-m", "unittest", "discover", "-s", "tests", "-p", "test_*.py"])
        cmd = build.package_command(Path("/b"), "1.0.0", 2, Path("/b/o.h7fw"), True)
        self.assertIn("--bootloader-bundle", cmd)
        self.assertEqual(cmd[cmd.index("--app-version") + 1], "1.0.0")
        self.assertNotIn("--bootloader-bundle", build.package_command(Path("/b"), "1.0.0", 2, Path("/o"), False))

    def test_clean_refuses_symlink(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "elsewhere").mkdir()
            (root / "build").symlink_to(root / "elsewhere")
            with self.assertRaises(build.FriendlyError):
                build.clean_target(root, "Debug")
        self.assertEqual(build.clean_target(Path("/r"), None), Path("/r/build"))

    def test_app_stage_erase_persist_rejected(self):
        with self.assertRaisesRegex(build.FriendlyError, "SWD"):
            build.do_flash(QUIET, parse("flash", "--stage", "app", "--erase-persist", "--no-build"))

    @unittest.skipIf(LAUNCHCORE is None, "LaunchCore tools not found")
    def test_flash_app_runs_recovery_client(self):
        layout = build.load_board_layout()
        with tempfile.TemporaryDirectory() as tmp:
            image = make_image(Path(tmp), SLOT_A)
            image.rename(Path(tmp, build.SLOT_A_IMAGE))
            script = Path(tmp, "_deps", "sedslaunchcore-src", "tools", "launchcore_recover.py")
            script.parent.mkdir(parents=True)
            script.touch()
            ran = []
            with mock.patch.object(build, "pyserial_available", return_value=True), \
                    mock.patch.object(build, "run", lambda ui, cmd, **kw: ran.append(cmd)), \
                    redirect_stdout(io.StringIO()):
                build.flash_app(QUIET, Path(tmp), layout, "/dev/cu.st", CLI, "port=SWD", 30, False)
                build.flash_app(QUIET, Path(tmp), layout, "/dev/cu.st", None, "port=SWD", 12, False)
            self.assertEqual(ran[0][1:6], [str(script), "/dev/cu.st", str(Path(tmp, build.SLOT_A_IMAGE)),
                                           "--slot-base", f"0x{layout.slot_a_base:08X}"])
            self.assertIn(f"{CLI} -c port=SWD -rst", ran[0])
            self.assertNotIn("--reset-command", ran[1])
            make_image(Path(tmp), SLOT_B).rename(Path(tmp, build.SLOT_A_IMAGE))
            with mock.patch.object(build, "pyserial_available", return_value=True), \
                    self.assertRaisesRegex(build.FriendlyError, "slot A"):
                build.flash_app(QUIET, Path(tmp), layout, "/dev/cu.st", CLI, "port=SWD", 30, False)


if __name__ == "__main__":
    unittest.main()
