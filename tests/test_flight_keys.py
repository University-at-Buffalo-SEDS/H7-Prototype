"""Flight builds on LaunchCore 3.0: always signed, no compiled-in E2E key, and
post-build checks (signatures verify, no development key in any artifact).

The in-repo development E2E key is read only to plant copies of it; its
contents are never printed.
"""
import io
import os
import subprocess
import tempfile
import unittest
from contextlib import redirect_stdout
from pathlib import Path
from unittest import mock

from test_tools_support import REPO_ROOT, load_build_module

import flight_keys

build = load_build_module()
QUIET = build.UI("off")
DEV_E2E = REPO_ROOT / "config" / "dev_e2e.key"


def parse(*argv):
    return build.make_parser().parse_args(list(argv))


class DevKeyScan(unittest.TestCase):
    def test_key_bytes(self):
        self.assertEqual(len(flight_keys.key_bytes(DEV_E2E)), 32)
        with tempfile.TemporaryDirectory() as tmp:
            bad = Path(tmp, "bad.key")
            bad.write_text("abcd\n")
            with self.assertRaises(flight_keys.KeyPolicyError) as ctx:
                flight_keys.key_bytes(bad)
            self.assertNotIn("abcd", str(ctx.exception))
            spaced = Path(tmp, "spaced.key")
            spaced.write_text("0x" + " ".join(flight_keys.key_bytes(DEV_E2E).hex()[i:i + 8] for i in range(0, 64, 8)))
            self.assertEqual(flight_keys.key_bytes(spaced), flight_keys.key_bytes(DEV_E2E))

    def test_scan_for_keys(self):
        key = flight_keys.key_bytes(DEV_E2E)
        blobs = {"a.bin": b"\0" * 10 + key + b"\0", "b.bin": key[:31]}
        self.assertEqual(flight_keys.scan_for_keys(blobs, {"dev_e2e.key": key}), ["a.bin: dev_e2e.key"])
        self.assertEqual(flight_keys.DEV_KEY_NAMES, ("dev_e2e.key",))

    def test_no_hmac_key_left(self):
        self.assertFalse((REPO_ROOT / "config" / "dev_bootloader_signing.key").exists())


class FlightBuildPlumbing(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.dir = Path(self.tmp.name)

    def tearDown(self):
        self.tmp.cleanup()

    def test_parser_modes(self):
        args = parse("build", "--flight")
        self.assertEqual((build.build_type_from_args(args), build.build_dir_name(args)), ("Release", "Flight"))
        for cmd in ("flash", "ota", "package", "clean"):
            extra = ("--port", "/dev/x") if cmd == "ota" else ()
            self.assertEqual(build.build_dir_name(parse(cmd, "--flight", *extra)), "Flight")
        with redirect_stdout(io.StringIO()), mock.patch("sys.stderr", io.StringIO()):
            for argv in (("build", "--flight", "--release"), ("build", "--flight", "--debug"),
                         ("build", "--sign", "--no-sign")):
                with self.assertRaises(SystemExit):
                    parse(*argv)
        self.assertEqual(build.mode_flag(Path("/r/build/Flight")), " --flight")
        self.assertEqual(build.mode_flag(Path("/r/build/Release")), " --release")
        self.assertEqual(build.mode_flag(Path("/r/build/Debug")), "")

    def test_configure_command(self):
        opts = build.options_from_args(parse("build", "--flight", "--encryption"))
        self.assertEqual(opts.build_dir, REPO_ROOT / "build" / "Flight")
        cmd = build.configure_command(opts)
        for flag in ("-DCMAKE_BUILD_TYPE=Release", "-DH7_FLIGHT_BUILD=ON", "-DH7_ENABLE_ENCRYPTION=ON",
                     "-DH7_SIGNING=ON"):
            self.assertIn(flag, cmd)
        # Flight images carry no E2E key: none is ever passed.
        self.assertFalse(any(c.startswith("-DH7_ENCRYPTION_KEY_FILE") for c in cmd))
        self.assertIn("-DH7_FLIGHT_BUILD=OFF", build.configure_command(build.options_from_args(parse("build"))))

    def test_refusals_before_running_anything(self):
        for argv, message in ((("build", "--flight", "--no-sign"), "no-sign"),
                              (("build", "--flight", "--encryption", "--key-file", str(DEV_E2E)), "--provision-e2e")):
            with self.assertRaisesRegex(build.FriendlyError, message):
                build.options_from_args(parse(*argv))
        ran = []
        with mock.patch.object(build, "run", lambda ui, cmd, **kw: ran.append(cmd)), \
                mock.patch.object(build, "which", return_value="/usr/bin/tool"), \
                redirect_stdout(io.StringIO()):
            with self.assertRaisesRegex(build.FriendlyError, "watchdog"):
                build.do_build(QUIET, build.options_from_args(parse("build", "--flight", "--no-watchdog")))
        self.assertEqual(ran, [])

    def fake_build_dir(self, opts, blobs=None, cache=None):
        root = self.dir / "repo"
        (root / "config").mkdir(parents=True, exist_ok=True)
        (root / "config" / DEV_E2E.name).write_bytes(DEV_E2E.read_bytes())
        opts.repo_root = root
        bdir = opts.build_dir
        tool = build.launchcore_dir(bdir) / "tools" / "launchcore_sign.py"
        tool.parent.mkdir(parents=True, exist_ok=True)
        tool.touch()
        values = {"H7_FLIGHT_BUILD:BOOL": "ON", "CMAKE_BUILD_TYPE:STRING": "Release", "H7_SIGNING:BOOL": "ON",
                  "H7_SIGNING_PUBLIC_KEYS:STRING": "/keys/team.pub"}
        values.update(cache or {})
        (bdir / "CMakeCache.txt").write_text("".join(f"{k}={v}\n" for k, v in values.items()))
        for name in (build.BOOTLOADER_BIN, build.SLOT_A_IMAGE, build.SLOT_B_IMAGE, build.BOOTLOADER_BUNDLE):
            (bdir / name).write_bytes((blobs or {}).get(name, os.urandom(512)))
        return bdir

    def post_check(self, returncode=0, **kw):
        opts = build.options_from_args(parse("build", "--flight", "--encryption"))
        bdir = self.fake_build_dir(opts, **kw)
        calls = []

        def runner(cmd, **kwargs):
            calls.append(cmd)
            return subprocess.CompletedProcess(cmd, returncode, "x: image signature valid\n", "")
        with redirect_stdout(io.StringIO()):
            build.flight_post_checks(QUIET, opts, runner=runner)
        return bdir, calls

    def test_post_checks_verify_every_signature(self):
        bdir, calls = self.post_check()
        self.assertTrue(calls[0][1].endswith("launchcore_sign.py"))
        self.assertEqual(calls[0][2:], ["verify", "--pub", "/keys/team.pub",
                                        *(str(bdir / name) for name in (build.SLOT_A_IMAGE, build.SLOT_B_IMAGE,
                                                                        build.BOOTLOADER_BUNDLE))])

    def test_post_checks_refuse(self):
        dev = flight_keys.key_bytes(DEV_E2E)
        with self.assertRaises(build.FriendlyError) as ctx:
            self.post_check(blobs={build.SLOT_A_IMAGE: b"\0" * 64 + dev + b"\0" * 64})
        self.assertIn(f"{build.SLOT_A_IMAGE}: dev_e2e.key", str(ctx.exception))
        self.assertNotIn(dev.hex(), str(ctx.exception))
        with self.assertRaisesRegex(build.FriendlyError, "does not verify"):
            self.post_check(returncode=1)
        with self.assertRaisesRegex(build.FriendlyError, "H7_SIGNING"):
            self.post_check(cache={"H7_SIGNING:BOOL": "OFF"})
        with self.assertRaisesRegex(build.FriendlyError, "H7_FLIGHT_BUILD"):
            self.post_check(cache={"H7_FLIGHT_BUILD:BOOL": "OFF"})


class CMakeFlightRules(unittest.TestCase):
    """The CMake side of the same rules (a direct cmake -DH7_FLIGHT_BUILD=ON)."""

    def test_cmake_rules(self):
        text = (REPO_ROOT / "CMakeLists.txt").read_text()
        self.assertIn('message(FATAL_ERROR "H7_FLIGHT_BUILD requires H7_SIGNING=ON', text)
        self.assertIn("if(H7_ENABLE_ENCRYPTION AND NOT H7_FLIGHT_BUILD)\n    set(H7_E2E_DEV_FALLBACK ON)", text)
        keys = (REPO_ROOT / "cmake" / "board_keys.cmake").read_text()
        self.assertIn("if(H7_E2E_DEV_FALLBACK)", keys)


if __name__ == "__main__":
    unittest.main()
