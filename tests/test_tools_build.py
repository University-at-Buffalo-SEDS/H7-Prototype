import io
import re
import subprocess
import sys
import tempfile
import shutil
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
        self.assertEqual(args.stm32prog_connect, build.SWD_CONNECT)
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
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        lckey, pub = Path(tmp.name, "team.lckey"), Path(tmp.name, "team.pub")
        lckey.write_text("x")
        pub.write_text("x")
        args = parse("build", "--release", "--encryption", "--key-file", "config/dev_e2e.key",
                     "--app-version", "1.4.2", "--bootloader-version", "4",
                     "--signing-key", str(lckey), "--public-key", str(pub), "--sedsnet-ref", "dev",
                     "--no-watchdog")
        with mock.patch("os.getcwd", return_value=str(REPO_ROOT)):
            opts = build.options_from_args(args)
        cmd = build.configure_command(opts)
        self.assertEqual(cmd[:7], ["cmake", "-S", str(REPO_ROOT), "-B", str(REPO_ROOT / "build" / "Release"),
                                   "-G", "Ninja"])
        for flag in ("-DCMAKE_BUILD_TYPE=Release", "-DH7_ENABLE_ENCRYPTION=ON", "-DENABLE_BOARD_WATCHDOG=OFF",
                     "-DSEDSNET_GIT_REF=dev", "-DLAUNCHCORE_APP_VERSION=1.4.2", "-DH7_BOOTLOADER_VERSION=4",
                     "-DH7_SIGNING=ON", f"-DH7_SIGNING_KEY_FILE={lckey.resolve()}",
                     f"-DH7_SIGNING_PUBLIC_KEYS={pub.resolve()}",
                     f"-DCMAKE_TOOLCHAIN_FILE={REPO_ROOT / 'cmake' / 'gcc-arm-none-eabi.cmake'}"):
            self.assertIn(flag, cmd)
        self.assertTrue(any(c.startswith("-DH7_ENCRYPTION_KEY_FILE=/") for c in cmd))
        self.assertEqual(build.build_command(opts), ["cmake", "--build", str(opts.build_dir), "--parallel"])

    def test_default_configure_leaves_cmake_defaults(self):
        cmd = build.configure_command(build.options_from_args(parse("build")))
        self.assertIn("-DCMAKE_BUILD_TYPE=Debug", cmd)
        self.assertIn("-DH7_ENABLE_ENCRYPTION=ON", cmd)
        self.assertIn("-DH7_ENABLE_ENCRYPTION=OFF",
                      build.configure_command(build.options_from_args(parse("build", "--no-encryption"))))
        self.assertIn("-DENABLE_BOARD_WATCHDOG=ON", cmd)
        self.assertIn("-DSEDSNET_GIT_REF=main", cmd)
        # Debug: no-sign bench bootloader; the key settings are always explicit
        # (empty = LaunchCore's team key) so an old value never lingers in the cache.
        for flag in ("-DH7_SIGNING=OFF", "-DH7_SIGNING_KEY_FILE=", "-DH7_SIGNING_PUBLIC_KEYS="):
            self.assertIn(flag, cmd)
        self.assertFalse(any("ENCRYPTION_KEY_FILE" in c for c in cmd))
        # Both versions go back to CMakeLists.txt's value, never a cached one.
        for name in ("H7_BOOTLOADER_VERSION", "LAUNCHCORE_APP_VERSION"):
            self.assertIn(f"-U{name}", cmd)
            self.assertFalse(any(c.startswith(f"-D{name}") for c in cmd))

    def test_reconfigure_over_an_old_cache_gets_the_current_bootloader_version(self):
        """A build/ configured when the version was 7 gets CMakeLists.txt's value on the next
        ./build.py build: real CMake, with the version's own line from CMakeLists.txt."""
        cmake = shutil.which("cmake")
        if cmake is None:
            self.skipTest("cmake not installed")
        line = re.search(r"(?m)^set\(H7_BOOTLOADER_VERSION .*$", (REPO_ROOT / "CMakeLists.txt").read_text()).group(0)
        current = re.search(r'"(\d+)"', line).group(1)
        cached = lambda build_dir: re.search(r"(?m)^H7_BOOTLOADER_VERSION:STRING=(\d+)$",
                                             (build_dir / "CMakeCache.txt").read_text()).group(1)
        version_args = [c for c in build.configure_command(build.options_from_args(parse("build")))
                        if "H7_BOOTLOADER_VERSION" in c]
        with tempfile.TemporaryDirectory() as tmp:
            src, out = Path(tmp, "src"), Path(tmp, "build")
            src.mkdir()
            (src / "CMakeLists.txt").write_text(f"cmake_minimum_required(VERSION 3.20)\nproject(v NONE)\n{line}\n")
            configure = lambda *args: subprocess.run([cmake, "-S", str(src), "-B", str(out), *args],
                                                     check=True, capture_output=True)
            configure("-DH7_BOOTLOADER_VERSION=7")  # an old build directory
            self.assertEqual(cached(out), "7")
            configure()  # what a plain reconfigure did before: the old value stays
            self.assertEqual(cached(out), "7")
            configure(*version_args)
            self.assertEqual(cached(out), current)
        self.assertGreater(int(current), 7)

    def test_reconfigure_after_app_version_gets_the_default_label(self):
        """A build with --app-version 1.0.1 and then a plain ./build.py build labels the
        second image with CMakeLists.txt's version, not 1.0.1: real CMake, real line."""
        cmake = shutil.which("cmake")
        if cmake is None:
            self.skipTest("cmake not installed")
        line = re.search(r"(?m)^set\(LAUNCHCORE_APP_VERSION .*$", (REPO_ROOT / "CMakeLists.txt").read_text()).group(0)
        default = re.search(r'"(\d+\.\d+\.\d+)"', line).group(1)
        cached = lambda build_dir: re.search(r"(?m)^LAUNCHCORE_APP_VERSION:STRING=(\S+)$",
                                             (build_dir / "CMakeCache.txt").read_text()).group(1)
        version_args = lambda *argv: [c for c in build.configure_command(build.options_from_args(parse("build", *argv)))
                                      if "LAUNCHCORE_APP_VERSION" in c]
        with tempfile.TemporaryDirectory() as tmp:
            src, out = Path(tmp, "src"), Path(tmp, "build")
            src.mkdir()
            (src / "CMakeLists.txt").write_text(f"cmake_minimum_required(VERSION 3.20)\nproject(v NONE)\n{line}\n")
            configure = lambda *args: subprocess.run([cmake, "-S", str(src), "-B", str(out), *args],
                                                     check=True, capture_output=True)
            configure(*version_args("--app-version", "1.0.1"))
            self.assertEqual(cached(out), "1.0.1")
            configure(*version_args())
            self.assertEqual(cached(out), default)
        self.assertNotEqual(default, "1.0.1")

    def test_signing_defaults_per_mode(self):
        signing = lambda *argv: build.options_from_args(parse("build", *argv)).signing
        self.assertFalse(signing())
        self.assertTrue(signing("--release"))
        self.assertTrue(signing("--flight"))
        self.assertTrue(signing("--sign"))
        self.assertFalse(signing("--release", "--no-sign"))

    def test_ui_and_firmware_use_the_same_sedsnet(self):
        """The wire format changes between major versions: the two then drop each other's messages."""
        sources = [p for p in (REPO_ROOT / "build").glob("*/_deps/sedsnet-main/last-source.txt")]
        if not sources:
            self.skipTest("SEDSnet not fetched yet (run ./build.py build)")
        newest = max(sources, key=lambda p: p.stat().st_mtime)
        name = Path(newest.read_text().split()[0]).name
        manifest = (newest.parent / name / "Cargo.toml").read_text()
        firmware = re.search(r'^version = "(\d+)', manifest, re.M)[1]
        lock = (REPO_ROOT / "ui" / "Cargo.lock").read_text()
        self.assertEqual(re.search(r'name = "SEDSnet"\nversion = "(\d+)', lock)[1], firmware)

    def test_option_validation(self):
        for argv in (("build", "--app-version", "1.2"), ("build", "--bootloader-version", "2"),
                     ("build", "--no-encryption", "--key-file", "config/dev_e2e.key"),
                     ("build", "--signing-key", "/nonexistent/key"),
                     ("build", "--public-key", "/nonexistent/key.pub"),
                     ("build", "--flight", "--no-sign"),
                     ("build", "--flight", "--encryption", "--key-file", "config/dev_e2e.key")):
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
    def test_flash_stages(self):
        self.assertEqual(build.flash_stages("all", False), "bootloader,app,verify")
        self.assertEqual(build.flash_stages("all", True), "bootloader,app,provision,verify")
        self.assertEqual(build.flash_stages("app", False), "app,verify")
        self.assertEqual(build.flash_stages("bootloader", True), "bootloader")
        self.assertEqual(build.flash_stages("provision", True), "provision,verify")
        with self.assertRaisesRegex(build.FriendlyError, "--provision-e2e"):
            build.flash_stages("provision", False)

    def fake_build_dir(self, tmp, signing):
        build_dir = Path(tmp, "Release")
        tool = build.launchcore_dir(build_dir) / "tools" / "launchcore_flash.py"
        tool.parent.mkdir(parents=True)
        tool.touch()
        (build_dir / "CMakeCache.txt").write_text(f"H7_SIGNING:BOOL={'ON' if signing else 'OFF'}\n"
                                                  "H7_SIGNING_KEY_FILE:FILEPATH=/keys/team.lckey\n"
                                                  "H7_SIGNING_PUBLIC_KEYS:STRING=/keys/a.pub;/keys/b.pub\n")
        return build_dir

    def test_flash_command(self):
        with tempfile.TemporaryDirectory() as tmp:
            build_dir = self.fake_build_dir(tmp, True)
            args = parse("flash", "--release", "--provision-e2e", "e2e-h7", "--provision-entry", "device-name=str:h7",
                         "--manual-reset", "--erase-persist", "--dry-run", "--wait", "12")
            cmd = build.flash_command(build_dir, Path("/p.json"), args, "bootloader,app,provision,verify",
                                      "/dev/cu.st", CLI)
            self.assertEqual(cmd[:6], [sys.executable, str(build.launchcore_dir(build_dir) / "tools" /
                                                           "launchcore_flash.py"), "--profile", "/p.json",
                                       "--stage", "bootloader,app,provision,verify"])
            for flag in ("--manual-reset", "--erase-persist", "--dry-run"):
                self.assertIn(flag, cmd)
            self.assertEqual(cmd[cmd.index("--port") + 1], "/dev/cu.st")
            self.assertEqual(cmd[cmd.index("--programmer-cli") + 1], CLI)
            self.assertEqual(cmd[cmd.index("--key-file") + 1], "/keys/team.lckey")
            entries = [cmd[i + 1] for i, arg in enumerate(cmd) if arg == "--provision-entry"]
            self.assertEqual(entries, ["e2e-key=secret:e2e-h7", "e2e-key-id=u32:0x48370001", "device-name=str:h7"])
            plain = build.flash_command(build_dir, Path("/p.json"), parse("flash"), "app,verify", None, None)
            self.assertNotIn("--key-file", plain)
            self.assertNotIn("--port", plain)

    @unittest.skipIf(LAUNCHCORE is None or not (LAUNCHCORE / "tools" / "launchcore_flash.py").is_file(),
                     "LaunchCore 3.0 tools not found")
    def test_flash_flags_exist_upstream(self):
        upstream = (LAUNCHCORE / "tools" / "launchcore_flash.py").read_text(encoding="utf-8")
        with tempfile.TemporaryDirectory() as tmp:
            build_dir = self.fake_build_dir(tmp, True)
            args = parse("flash", "--provision-e2e", "e", "--manual-reset", "--erase-persist", "--dry-run",
                         "--no-bind-uid")
            cmd = build.flash_command(build_dir, Path("/p"), args, "all", "/dev/x", CLI)
        for flag in (arg for arg in cmd if arg.startswith("--")):
            self.assertIn(f'"{flag}"', upstream)

    @unittest.skipIf(LAUNCHCORE is None or not (LAUNCHCORE / "tools" / "launchcore_flash.py").is_file(),
                     "LaunchCore 3.0 tools not found")
    def test_flash_profile_loads_upstream(self):
        sys.path.insert(0, str(LAUNCHCORE / "tools"))
        import json
        import launchcore_flash
        layout = build.load_board_layout()
        for signing in (False, True):
            with tempfile.TemporaryDirectory() as tmp:
                build_dir = self.fake_build_dir(tmp, signing)
                path = build_dir / build.FLASH_PROFILE
                path.write_text(json.dumps(build.flash_profile(build_dir, layout, "port=SWD mode=UR")))
                profile = launchcore_flash.Profile.load(path)
                self.assertEqual(profile.name, "h7-prototype")
                self.assertEqual(profile.device_id, 0x483)
                self.assertEqual(profile.programmer["connect"], "port=SWD mode=UR")
                self.assertEqual(profile.bootloader_file, build_dir / build.BOOTLOADER_HEX)
                self.assertEqual((profile.bootloader_address, profile.bootloader_max_size), (0x08000000, 0x20000))
                self.assertEqual((profile.erase_sectors, profile.persist_sectors), ([1, 2], [3, 4]))
                self.assertEqual((profile.slot_a_base, profile.app), (SLOT_A, build_dir / build.SLOT_A_IMAGE))
                self.assertEqual(profile.public_keys,
                                 [Path("/keys/a.pub"), Path("/keys/b.pub")] if signing else [])

    def test_launchcore_tool_requires_configured_build(self):
        with tempfile.TemporaryDirectory() as tmp:
            for config, hint in (("Debug", "./build.py build first"),
                                 ("Release", "./build.py build --release first")):
                with self.assertRaisesRegex(build.FriendlyError, re.escape(hint)):
                    build.launchcore_tool(Path(tmp, config), "launchcore_flash.py")

    def test_ota_test_package_commands(self):
        self.assertEqual(build.ota_command(Path("/ui/h7-ui"), "/dev/cu.usb", Path("/b/H7.seds"), True, Path("/k")),
                         ["/ui/h7-ui", "ota", "--port", "/dev/cu.usb", "/b/H7.seds", "--key-file", "/k"])
        self.assertEqual(build.ota_command(Path("/u"), "p", Path("/f"), False, None),
                         ["/u", "ota", "--port", "p", "/f", "--no-encrypt"])
        for flag in ("bootloader", "combined"):
            part = parse("ota", "--port", "p", f"--{flag}").part
            self.assertEqual(build.ota_command(Path("/u"), "p", Path("/f"), True, None, part),
                             ["/u", "ota", "--port", "p", "/f", f"--{flag}"])
        self.assertIsNone(parse("ota", "--port", "p").part)
        self.assertEqual(build.test_command(),
                         [sys.executable, "-m", "unittest", "discover", "-s", "tests", "-p", "test_*.py"])
        cmd = build.package_command(Path("/b"), "1.0.0", 3, Path("/b/o.seds"), True)
        self.assertIn("--bootloader-bundle", cmd)
        self.assertEqual(cmd[cmd.index("--app-version") + 1], "1.0.0")
        self.assertNotIn("--bootloader-bundle", build.package_command(Path("/b"), "1.0.0", 3, Path("/o"), False))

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

    def test_flight_flash_needs_provisioned_e2e_key(self):
        args = parse("flash", "--flight", "--encryption", "--no-build")
        with self.assertRaisesRegex(build.FriendlyError, "--provision-e2e"):
            build.do_flash(QUIET, args)
        with self.assertRaisesRegex(build.FriendlyError, "--provision-e2e"):
            build.do_flash(QUIET, parse("flash", "--stage", "provision", "--no-build"))

    def test_do_flash_runs_launchcore_flash(self):
        with tempfile.TemporaryDirectory() as tmp:
            build_dir = self.fake_build_dir(tmp, False)
            ran = []
            args = parse("flash", "--release", "--no-build", "--port", "/dev/cu.st", "--stm32prog-cli", CLI)
            opts = build.options_from_args(args)
            with mock.patch.object(build, "options_from_args", return_value=mock.Mock(
                    flight=False, encryption=False, build_dir=build_dir)), \
                    mock.patch.object(build, "run", lambda ui, cmd, **kw: ran.append(cmd)), \
                    mock.patch.object(build.stlink, "find_programmer_cli", return_value=CLI), \
                    redirect_stdout(io.StringIO()):
                build.do_flash(QUIET, args)
            self.assertEqual(opts.build_type, "Release")
            self.assertEqual(len(ran), 1)
            self.assertEqual(ran[0][ran[0].index("--stage") + 1], "bootloader,app,verify")
            self.assertTrue((build_dir / build.FLASH_PROFILE).is_file())

if __name__ == "__main__":
    unittest.main()
