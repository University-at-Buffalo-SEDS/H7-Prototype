"""Host tests for the bring-up tooling (docs/bringup.md). The device is mocked
everywhere: nothing here opens a serial port, runs STM32_Programmer_CLI or
touches an ST-Link.

- build.py flash (LaunchCore's launchcore_flash.py), ota and package orchestration
- bootloader bundle creation and signing exactly as cmake/launchcore_h7.cmake does it
- slot bases agree across board_config.h, mkpackage, recovery and the images
- the inspection helpers (symbols, decode) and the checklist itself
"""
import io
import json
import os
import re
import secrets
import shlex
import struct
import subprocess
import sys
import tempfile
import unittest
import zipfile
import zlib
from contextlib import redirect_stdout
from pathlib import Path
from types import SimpleNamespace
from unittest import mock

from test_tools_support import LAUNCHCORE, REPO_ROOT, SLOT_A, SLOT_B, load_build_module, make_bundle, make_image

import bringup
import mkpackage

build = load_build_module()
QUIET = build.UI("off")
CLI = "/opt/ST/STM32_Programmer_CLI"
DOC = REPO_ROOT / "docs" / "bringup.md"


def parse(*argv):
    return build.make_parser().parse_args(list(argv))


def no_processes():
    """Patch every way of starting a process to fail the test."""
    refuse = mock.Mock(side_effect=AssertionError("a process was started"))
    return mock.patch.multiple(subprocess, run=refuse, Popen=refuse, call=refuse, check_call=refuse)


class FlashOrchestration(unittest.TestCase):
    """build.py flash -> LaunchCore's launchcore_flash.py (one process, mocked)."""

    def run_flash(self, *argv, cli_found=CLI):
        ran = []
        args = parse("flash", "--no-build", *argv)
        with tempfile.TemporaryDirectory() as tmp, no_processes(), \
                mock.patch.object(build, "REPO_ROOT", Path(tmp)), \
                mock.patch.object(build, "require_cli", lambda explicit: CLI), \
                mock.patch.object(build.stlink, "find_programmer_cli", return_value=cli_found), \
                mock.patch.object(build, "resolve_vcp_port", lambda port: port or "/dev/ttyACM9"), \
                mock.patch.object(build, "launchcore_tool", lambda d, name: Path("/lc/tools", name)), \
                mock.patch.object(build, "run", lambda ui, cmd, **kw: ran.append(cmd)), \
                mock.patch.object(build, "BuildOptions", self.options_in(Path(tmp))):
            out = io.StringIO()
            with redirect_stdout(out):
                build.do_flash(QUIET, args)
            profile = json.loads(next(Path(tmp).rglob(build.FLASH_PROFILE)).read_text())
        self.assertEqual(len(ran), 1)
        return ran[0], profile, out.getvalue()

    @staticmethod
    def options_in(root):
        original = build.BuildOptions

        def factory(**kw):
            kw["repo_root"] = root
            opts = original(**kw)
            opts.build_dir.mkdir(parents=True, exist_ok=True)
            return opts
        return factory

    @staticmethod
    def arg(cmd, flag):
        return cmd[cmd.index(flag) + 1] if flag in cmd else None

    def test_all_stages_in_order(self):
        cmd, profile, _ = self.run_flash("--port", "/dev/ttyACM0", "--erase-persist")
        self.assertEqual(cmd[1], "/lc/tools/launchcore_flash.py")
        self.assertEqual(self.arg(cmd, "--stage"), "bootloader,app,verify")
        self.assertEqual(self.arg(cmd, "--port"), "/dev/ttyACM0")
        self.assertEqual(self.arg(cmd, "--programmer-cli"), CLI)
        self.assertIn("--erase-persist", cmd)
        self.assertEqual(profile["erase_sectors"], [1, 2])
        self.assertEqual(profile["persist_sectors"], [3, 4])
        self.assertEqual(profile["programmer"]["connect"], build.SWD_CONNECT)
        self.assertTrue(profile["bootloader"]["file"].endswith("/build/Debug/" + build.BOOTLOADER_HEX))

    def test_bootloader_stage_stops_with_hint(self):
        for mode, flag in (((), ""), (("--release",), " --release"), (("--flight",), " --flight")):
            cmd, _, out = self.run_flash("--stage", "bootloader", *mode)
            self.assertEqual(self.arg(cmd, "--stage"), "bootloader")
            self.assertIsNone(self.arg(cmd, "--port"))
            self.assertIn("./build.py flash --stage app --no-build" + flag + "\n", out)

    def test_app_stage(self):
        cmd, _, _ = self.run_flash("--stage", "app", "--release", "--wait", "12", "--link", "uart")
        self.assertEqual((self.arg(cmd, "--stage"), self.arg(cmd, "--wait")), ("app,verify", "12"))
        self.assertEqual(self.arg(cmd, "--port"), "/dev/ttyACM9")
        with mock.patch.object(build.swd_link, "find_openocd", return_value="/bin/openocd"):
            cmd, _, _ = self.run_flash("--stage", "app", "--stm32prog-connect", "port=SWD sn=12")
            self.assertEqual(cmd[2:4], ["/lc/tools", "port=SWD sn=12"])
            self.assertTrue(cmd[1].endswith("flash_swd.py"))
            self.assertIsNone(self.arg(cmd, "--port"))
        with mock.patch.object(build.swd_link, "find_openocd", return_value=None), \
                self.assertRaisesRegex(build.FriendlyError, "--link uart"):
            self.run_flash("--stage", "app")
        cmd, _, out = self.run_flash("--stage", "app", "--link", "uart", cli_found=None)
        self.assertIsNone(self.arg(cmd, "--programmer-cli"))
        self.assertIn("reset the board by hand", out)
        cmd, _, _ = self.run_flash("--stage", "app", "--manual-reset")
        self.assertIn("--manual-reset", cmd)

    def test_app_over_the_bootloaders_usb_port(self):
        cmd, _, _ = self.run_flash("--stage", "app", "--link", "usb")
        self.assertTrue(cmd[1].endswith("flash_usb.py"))
        self.assertEqual(cmd[2], "/lc/tools")
        self.assertIsNone(self.arg(cmd, "--port"))
        with self.assertRaisesRegex(build.FriendlyError, "leave --port out"):
            self.run_flash("--stage", "app", "--link", "usb", "--port", "/dev/ttyACM0")

    def test_provisioning(self):
        cmd, _, _ = self.run_flash("--flight", "--encryption", "--provision-e2e", "e2e-h7-001")
        self.assertEqual(self.arg(cmd, "--stage"), "bootloader,app,provision,verify")
        entries = [cmd[i + 1] for i, a in enumerate(cmd) if a == "--provision-entry"]
        self.assertEqual(entries, ["e2e-key=secret:e2e-h7-001", "e2e-key-id=u32:0x48370001"])
        self.assertTrue(self.arg(cmd, "--key-file").endswith("keys/seds-signing.lckey"))
        cmd, _, _ = self.run_flash("--stage", "provision", "--provision-entry", "device-name=str:h7")
        self.assertEqual(self.arg(cmd, "--stage"), "provision,verify")

    def test_dry_run_needs_no_hardware(self):
        cmd, _, _ = self.run_flash("--dry-run", cli_found=None)
        self.assertIn("--dry-run", cmd)
        self.assertIsNone(self.arg(cmd, "--port"))


class OtaAndPackage(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.root = Path(self.tmp.name).resolve()  # macOS: /var -> /private/var

    def tearDown(self):
        self.tmp.cleanup()

    def do_ota(self, *argv):
        ran = []
        with no_processes(), mock.patch.object(build, "REPO_ROOT", self.root), \
                mock.patch.object(build, "ensure_ui_binary", return_value=Path("/ui/h7-ui")), \
                mock.patch.object(build, "run", lambda ui, cmd, **kw: ran.append(cmd)), \
                redirect_stdout(io.StringIO()):
            build.do_ota(QUIET, parse("ota", "--port", "/dev/ttyACM1", *argv))
        return ran

    def test_ota_default_package_per_mode(self):
        for mode, name in (((), "Debug"), (("--release",), "Release"), (("--flight",), "Flight")):
            package = self.root / "build" / name / build.PACKAGE
            with self.assertRaisesRegex(build.FriendlyError, re.escape(str(package))):
                self.do_ota(*mode)
            package.parent.mkdir(parents=True, exist_ok=True)
            package.write_bytes(b"PK")
            self.assertEqual(self.do_ota(*mode), [["/ui/h7-ui", "ota", "--port", "/dev/ttyACM1", str(package)]])

    def test_ota_encrypt_and_key_file(self):
        package = self.root / "pkg.seds"
        package.write_bytes(b"PK")
        key = self.root / "e2e.key"
        key.write_text("x")
        self.assertEqual(self.do_ota(str(package), "--key-file", str(key)),
                         [["/ui/h7-ui", "ota", "--port", "/dev/ttyACM1", str(package), "--key-file", str(key)]])
        self.assertEqual(self.do_ota(str(package), "--no-encrypt")[0][-1], "--no-encrypt")
        with self.assertRaisesRegex(build.FriendlyError, "does not exist"):
            self.do_ota(str(package), "--key-file", str(self.root / "missing.key"))

    def test_ota_bootloader_bundle(self):
        package = self.root / "pkg.seds"
        package.write_bytes(b"PK")
        self.assertEqual(self.do_ota(str(package), "--bootloader"),
                         [["/ui/h7-ui", "ota", "--port", "/dev/ttyACM1", str(package), "--bootloader"]])

    @unittest.skipIf(LAUNCHCORE is None, "LaunchCore tools not found")
    def test_package_reads_versions_from_artifacts(self):
        bdir = self.root / "build" / "Release"
        bdir.mkdir(parents=True)
        make_image(bdir, SLOT_A, "2.3.4", 2000, "a").rename(bdir / build.SLOT_A_IMAGE)
        make_image(bdir, SLOT_B, "2.3.4", 2100, "b").rename(bdir / build.SLOT_B_IMAGE)
        boot = bdir / "boot.bin"
        boot.write_bytes(bytes(range(256)) * 4)
        make_bundle(bdir, boot, 5).rename(bdir / build.BOOTLOADER_BUNDLE)
        with mock.patch.object(build, "REPO_ROOT", self.root), redirect_stdout(io.StringIO()):
            build.do_package(QUIET, parse("package", "--release"))
        with zipfile.ZipFile(bdir / build.PACKAGE) as archive:
            manifest = json.loads(archive.read("manifest.json"))
        self.assertEqual((manifest["app_version"], manifest["bootloader_version"]), ("2.3.4", 5))
        self.assertEqual(manifest["slot_base"], {"A": "0x90040000", "B": "0x91040000"})
        # Without a bundle: warn, package the images only, version from the CMake cache.
        (bdir / build.BOOTLOADER_BUNDLE).unlink()
        (bdir / "CMakeCache.txt").write_text("H7_BOOTLOADER_VERSION:STRING=7\n")
        out = io.StringIO()
        with mock.patch.object(build, "REPO_ROOT", self.root), redirect_stdout(out):
            build.do_package(QUIET, parse("package", "--release"))
        self.assertIn("without a bootloader update", out.getvalue())
        with zipfile.ZipFile(bdir / build.PACKAGE) as archive:
            manifest = json.loads(archive.read("manifest.json"))
        self.assertEqual(manifest["bootloader_version"], 7)
        self.assertNotIn("bootloader_bundle", manifest)


@unittest.skipIf(LAUNCHCORE is None or not (LAUNCHCORE / "tools" / "launchcore_signing.py").is_file(),
                 "LaunchCore 3.0 tools not found")
class BundleCreation(unittest.TestCase):
    """The bundle as cmake/launchcore_h7.cmake makes it: mkbundle.py --no-sign, then
    (signing builds) tools/sign_release.py signs it in place with the key file."""

    def tool(self, name, *args, check=True, env=None):
        return subprocess.run([sys.executable, str(name), *map(str, args)],
                              capture_output=True, text=True, check=check, env=env)

    def test_cmake_rule_shape(self):
        text = (REPO_ROOT / "cmake" / "launchcore_h7.cmake").read_text()
        self.assertIn('--bootloader-version "${H7_BOOTLOADER_VERSION}"', text)
        self.assertIn("${_h7_bundle_sign_args}", text)
        self.assertIn('tools/sign_release.py"', text)
        self.assertIn("--key-file \"${H7_SIGNING_KEY_FILE_EFFECTIVE}\"", text)
        self.assertIn("launchcore_enable_signing(TARGET ${H7_BOOTLOADER} KEYS ${H7_SIGNING_PUBLIC_KEYS_EFFECTIVE})", text)
        self.assertIn("USES_TERMINAL", text)

    def test_sign_release_signs_and_verifies(self):
        layout = build.load_board_layout()
        tools = LAUNCHCORE / "tools"
        with tempfile.TemporaryDirectory() as tmp:
            tmp = Path(tmp)
            passphrase = tmp / "pass"
            passphrase.write_text("correct horse battery staple orbit rocket valve\n")
            passphrase.chmod(0o600)
            env = dict(os.environ, LAUNCHCORE_NO_KEYRING="1")
            keys = {}
            for name in ("team", "other"):
                self.tool(tools / "launchcore_keys.py", "new", "--key-file", tmp / f"{name}.lckey",
                          "--passphrase-file", passphrase, "--no-keyring", "--kdf-memory-mib", 64,
                          "--kdf-iterations", 2, env=env)
                keys[name] = (tmp / f"{name}.lckey", tmp / f"{name}.pub")
            boot = tmp / "boot.bin"
            boot.write_bytes(struct.pack("<II", 0x24050000, 0x08000199) + os.urandom(4000))
            bundle = tmp / "boot.lcbundle"
            self.tool(tools / "mkbundle.py", "--bootloader", boot, "--bootloader-version", 4, "--no-sign",
                      "--output", bundle)
            image = make_image(tmp, SLOT_A, "1.0.0", 3000, "a")
            sign = REPO_ROOT / "tools" / "sign_release.py"
            ok = self.tool(sign, "--launchcore", LAUNCHCORE, "--key-file", keys["team"][0], "--pub", keys["team"][1],
                           "--image", image, "--bundle", bundle, "--stamp", tmp / "stamp",
                           "--passphrase-file", passphrase, "--no-keyring", env=env)
            self.assertIn("signed the bootloader", ok.stdout)
            self.assertTrue((tmp / "stamp").is_file())
            verify = self.tool(tools / "launchcore_sign.py", "verify", "--pub", keys["team"][1], image, bundle)
            self.assertIn("bundle signature valid", verify.stdout)
            other = self.tool(tools / "launchcore_sign.py", "verify", "--pub", keys["other"][1], bundle, check=False)
            self.assertNotEqual(other.returncode, 0)
            # Signing with a key the public-key list does not hold fails the build.
            bad = self.tool(sign, "--launchcore", LAUNCHCORE, "--key-file", keys["other"][0], "--pub", keys["team"][1],
                            "--bundle", bundle, "--passphrase-file", passphrase, "--no-keyring", env=env, check=False)
            self.assertEqual(bad.returncode, 1)
            self.assertIn("does not verify", bad.stderr)
            self.assertLessEqual(boot.stat().st_size, layout.bootloader_size)


class RollbackTestImage(unittest.TestCase):
    def test_option_plumbing(self):
        cmd = build.configure_command(build.options_from_args(parse("build", "--test-crash-after-ms", "3000")))
        self.assertIn("-DH7_TEST_CRASH_AFTER_MS=3000", cmd)
        # Always explicit, so a test image never lingers in a CMake cache.
        self.assertIn("-DH7_TEST_CRASH_AFTER_MS=0", build.configure_command(build.options_from_args(parse("build"))))
        for bad in ("999", "5000", "-1"):
            with self.assertRaises(build.FriendlyError):
                build.options_from_args(parse("build", "--test-crash-after-ms", bad))
        with self.assertRaisesRegex(build.FriendlyError, "flight"):
            build.options_from_args(parse("build", "--flight", "--test-crash-after-ms", "3000"))

    def test_limit_matches_confirm_policy(self):
        header = (REPO_ROOT / "App" / "Inc" / "boot_confirm.h").read_text()
        link_min = int(re.search(r"#define BOOT_CONFIRM_LINK_MIN_MS (\d+)u", header).group(1))
        self.assertEqual(build.TEST_CRASH_MAX_MS, link_min)
        app = (REPO_ROOT / "App" / "Src" / "h7_app.c").read_text()
        self.assertIn("_Static_assert(H7_TEST_CRASH_AFTER_MS < BOOT_CONFIRM_LINK_MIN_MS", app)
        cmake = (REPO_ROOT / "CMakeLists.txt").read_text()
        self.assertRegex(cmake, r"if\(H7_FLIGHT_BUILD\)\s+message\(FATAL_ERROR \"H7_TEST_CRASH_AFTER_MS")


class SlotBases(unittest.TestCase):
    def test_bases_agree(self):
        layout = build.load_board_layout()
        self.assertEqual((layout.slot_a_base, layout.slot_b_base), (SLOT_A, SLOT_B))
        self.assertEqual(mkpackage.slot_bases(), {"A": SLOT_A, "B": SLOT_B})
        self.assertEqual(mkpackage.DEFAULT_SLOT_BASE, {"A": SLOT_A, "B": SLOT_B})
        profile = build.flash_profile(Path("/b"), layout, "port=SWD", base={"name": "h7-prototype"})
        self.assertEqual(profile["slot_a_base"], "0x90040000")

    def test_built_artifacts_if_present(self):
        """When a build exists, its images, package and bundle match the layout."""
        dirs = [d for d in (REPO_ROOT / "build" / n for n in ("Debug", "Release", "Flight"))
                if (d / build.PACKAGE).is_file()]
        if not dirs:
            self.skipTest("no build")
        for bdir in dirs:
            for name, base in ((build.SLOT_A_IMAGE, SLOT_A), (build.SLOT_B_IMAGE, SLOT_B)):
                header = build.parse_image_header((bdir / name).read_bytes())
                self.assertEqual(header.slot_base_addr, base, f"{bdir.name}/{name}")
                self.assertEqual(header.vector_table_addr, base + 0x400)
            with zipfile.ZipFile(bdir / build.PACKAGE) as archive:
                manifest = json.loads(archive.read("manifest.json"))
            self.assertEqual(manifest["slot_base"], {"A": "0x90040000", "B": "0x91040000"})
            self.assertLessEqual((bdir / build.BOOTLOADER_BIN).stat().st_size, 0x20000 - 320)
            # Signing builds: every artifact verifies with the build's trusted keys.
            tool = build.launchcore_dir(bdir) / "tools" / "launchcore_sign.py"
            if build.cache_value(bdir, "H7_SIGNING") == "ON" and tool.is_file():
                pubs = [arg for pub in build.public_key_files(bdir) for arg in ("--pub", str(pub))]
                ok = subprocess.run([sys.executable, str(tool), "verify", *pubs,
                                     *(str(bdir / n) for n in (build.SLOT_A_IMAGE, build.SLOT_B_IMAGE,
                                                               build.BOOTLOADER_BUNDLE))],
                                    capture_output=True, text=True)
                self.assertEqual(ok.returncode, 0, ok.stdout + ok.stderr)
            self.assertEqual(manifest["signed"], build.cache_value(bdir, "H7_SIGNING") == "ON")


def boot_info_blob(flags=0x06, ext=0x3, slot=0, size=96, corrupt=False):
    body = bytearray(struct.pack("<IBBHIIIBBBBIIIII", bringup.BOOT_INFO_MAGIC, 1, 0, size, 0, 2, 0x1,
                                 slot, flags, 1, 3, 0x01020300, SLOT_A, SLOT_A + 0x400, ext,
                                 bringup.H7_HYPERBUS_TAG))
    body += bytes(96 - len(body))
    struct.pack_into("<I", body, 8, zlib.crc32(bytes(body[:size])))
    if corrupt:
        body[40] ^= 1
    return bytes(body)


class Inspection(unittest.TestCase):
    NM = ("24020714 00000004 B g_h7_clock_status\n24020718 00000004 B g_h7_mx_init_errors\n"
          "24000008 00000004 T SystemCoreClock\n24020468 00000038 B g_hb_flash\n240204a0 00000008 B g_hb_ram\n"
          "         U undefined_thing\n2403032c 00000001 b s_hyperram_ok\n2402f4e6 00000001 b s_hyperram_ok\n")

    def test_parse_nm_and_rows(self):
        table = bringup.parse_nm(self.NM)
        self.assertEqual(table["g_hb_flash"][0].address, 0x24020468)
        self.assertEqual(len(table["s_hyperram_ok"]), 2)
        rows = bringup.symbol_rows({"bootloader": self.NM, "app": None})
        found = {(r[0], r[1]): r for r in rows}
        self.assertEqual(found[("bootloader", "g_hb_ram")][2].size, 8)
        self.assertIsNone(found[("app", "s_stats")][2])

    def test_hotplug_reads_are_word_aligned(self):
        self.assertEqual(bringup.aligned_span(0x2403032D, 1), (0x2403032C, 4, 1))
        self.assertEqual(bringup.aligned_span(0x24033288, 20), (0x24033288, 20, 0))
        self.assertEqual(bringup.hotplug_read(CLI, 0x2403032F, 2),
                         [CLI, "-c", "port=SWD", "mode=HOTPLUG", "-r32", "0x2403032C", "0x8"])

    def test_boot_info(self):
        d = bringup.decode_boot_info(boot_info_blob())
        self.assertTrue(d["magic_ok"] and d["crc_ok"] and d["hyperram_ok"] and d["hyperflash_ok"])
        self.assertEqual((d["booted_slot"], d["image_version"], d["slot_base"]), ("A", "1.2.3", "0x90040000"))
        self.assertTrue(d["confirmed"] and d["xip"] and not d["trial"])
        self.assertFalse(bringup.decode_boot_info(boot_info_blob(corrupt=True))["crc_ok"])
        self.assertFalse(bringup.decode_boot_info(boot_info_blob(ext=0x1))["hyperflash_ok"])
        with self.assertRaises(bringup.DecodeError):
            bringup.decode_boot_info(bytes(10))

    def test_r32_text_round_trip(self):
        blob = boot_info_blob()
        words = struct.unpack("<24I", blob)
        lines = [f"0x{0x20000000 + 16 * i:08X} : " + " ".join(f"{w:08X}" for w in words[4 * i:4 * i + 4])
                 for i in range(6)]
        text = "Reading 32-bit memory content\n  Size          : 96 Bytes\n\n" + "\n".join(lines) + "\n"
        self.assertEqual(bringup.load_dump(text.encode()), blob)
        self.assertEqual(bringup.load_dump(blob), blob)

    def test_small_decoders(self):
        self.assertEqual(bringup.decode_xip_stats(struct.pack("<5I", 64, 410, 0, 1793, 0)),
                         {"sectors_erased": 64, "erase_slices_max": 410, "erase_timeouts": 0,
                          "pages_programmed": 1793, "program_errors": 0})
        f = bringup.decode_hb_flash(struct.pack("<BBBBHHHxxI", 1, 1, 0, 1, 0x34, 0x6A, 0x1A, 0x0F0F0303))
        self.assertTrue(f["id_ok"])
        self.assertEqual(f["hlcr"], "0x0F0F0303")
        self.assertEqual(bringup.decode_hb_ram(struct.pack("<BBHI", 1, 0, 0x8F1F, 0x00060603))["cr0"], "0x8F1F")

    def test_decode_command(self):
        with tempfile.TemporaryDirectory() as tmp:
            dump = Path(tmp, "bi.bin")
            dump.write_bytes(boot_info_blob())
            out = io.StringIO()
            with redirect_stdout(out), no_processes():
                self.assertEqual(build.main(["--emoji", "off", "decode", "bootinfo", str(dump)]), 0)
            self.assertRegex(out.getvalue(), r"crc_ok\s+True")
            dump.write_bytes(b"\x01\x02")
            with redirect_stdout(io.StringIO()), self.assertRaises(SystemExit):
                build.main(["--emoji", "off", "decode", "xipstats", str(dump)])

    def test_symbols_command_with_fake_nm(self):
        with tempfile.TemporaryDirectory() as tmp:
            bdir = Path(tmp, "build", "Debug")
            bdir.mkdir(parents=True)
            (bdir / build.BOOTLOADER_ELF).write_bytes(b"\x7fELF")
            runner = lambda cmd, **kw: SimpleNamespace(stdout=self.NM)  # noqa: E731
            out = io.StringIO()
            with mock.patch.object(build, "REPO_ROOT", Path(tmp)), no_processes(), \
                    mock.patch.object(build.stlink, "find_programmer_cli", return_value=CLI), redirect_stdout(out):
                build.do_symbols(QUIET, parse("symbols"), runner=runner)
            text = out.getvalue()
            self.assertIn(f"{CLI} -c port=SWD mode=HOTPLUG -r32 0x24020714 0x4", text)
            self.assertIn("app ELF missing", text)
            with mock.patch.object(build, "REPO_ROOT", Path(tmp)), self.assertRaisesRegex(build.FriendlyError, "--release"):
                build.do_symbols(QUIET, parse("symbols", "--release"), runner=runner)

    def test_symbols_resolve_in_real_elfs(self):
        bdir = REPO_ROOT / "build" / "Debug"
        if not (bdir / build.APP_ELF).is_file() or not (bdir / build.BOOTLOADER_ELF).is_file():
            self.skipTest("no Debug build")
        nm = build.shutil.which("arm-none-eabi-nm")
        if nm is None:
            self.skipTest("arm-none-eabi-nm not on PATH")
        rows = bringup.symbol_rows({"bootloader": build.nm_text(bdir / build.BOOTLOADER_ELF),
                                    "app": build.nm_text(bdir / build.APP_ELF)})
        for image, name, symbol, _, count in rows:
            self.assertEqual(count, 1, f"{image}:{name}")


def sparkcore_here() -> bool:
    """SparkCore from $SPARKCORE_DIR or .deps/, without fetching it."""
    try:
        build.hwtest.find_sparkcore(fetch=False)
        return True
    except LookupError:
        return False


class ChecklistDoc(unittest.TestCase):
    """docs/bringup.md must name things that exist."""

    @classmethod
    def setUpClass(cls):
        cls.text = DOC.read_text(encoding="utf-8")

    def test_named_symbols_exist_in_sources(self):
        sources = "\n".join(p.read_text(encoding="utf-8", errors="replace")
                            for d in ("App", "Bootloader", "Core/Src", "tools") for p in (REPO_ROOT / d).rglob("*")
                            if p.suffix in (".c", ".h", ".py"))
        if LAUNCHCORE is not None:
            sources += "\n".join(p.read_text(encoding="utf-8", errors="replace")
                                 for p in (LAUNCHCORE / "bootloader").rglob("*") if p.suffix in (".c", ".h"))
            sources += (LAUNCHCORE / "update_lib" / "include" / "launchcore" / "xip_flash_writer.h").read_text()
            sources += (LAUNCHCORE / "update_lib" / "src" / "xip_flash_writer.c").read_text()
        for name in ("g_h7_clock_status", "g_h7_mx_init_errors", "h7_boot_info_valid", "h7_boot_hyperram_ok",
                     "h7_boot_hyperflash_ok", "launchcore_xip_writer_stats", "LAUNCHCORE_XIP_ERASE_SLICE_US",
                     "g_hb_flash", "g_hb_ram", "s_boot_confirmed", "BOOT_CONFIRM_LINK_MIN_MS"):
            self.assertIn(name, self.text, f"bringup.md should mention {name}")
            if LAUNCHCORE is not None or not name.startswith(("launchcore_", "LAUNCHCORE_", "g_hb_")):
                self.assertIn(name, sources, f"{name} is named in bringup.md but not defined anywhere")

    def test_build_py_commands_parse(self):
        # `{a|b}` alternatives: check the first one.
        text = re.sub(r"\{([^|}]+)\|[^}]*\}", r"\1", self.text)
        commands = re.findall(r"\./build\.py ([^\n`|#]+)", text)
        self.assertGreater(len(commands), 5)
        for command in commands:
            argv = shlex.split(re.sub(r"<[^>]*>", "0", command.split(" && ")[0]))
            argv = [a for a in argv if a not in ("...", "…")]
            if argv and argv[0] in ("ota",) and "--port" not in argv:
                argv += ["--port", "/dev/x"]
            with redirect_stdout(io.StringIO()), mock.patch("sys.stderr", io.StringIO()):
                try:
                    args = build.parse_args(argv)
                    if args.cmd == "hwtest" and sparkcore_here():  # its options come from SparkCore
                        build.hwtest_args(args)
                except SystemExit as error:
                    self.fail(f"bringup.md command does not parse: ./build.py {command!r} ({error})")

    def test_layout_values(self):
        layout = build.load_board_layout()
        for value in (layout.slot_a_base, layout.slot_b_base, 0x08000000):
            self.assertIn(f"0x{value:08X}", self.text)
        self.assertIn("0x483", self.text)
        self.assertIn("4 s", self.text)


if __name__ == "__main__":
    unittest.main()
