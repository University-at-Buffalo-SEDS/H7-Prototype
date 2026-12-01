"""Flight-build key handling: refusal of development keys, permissions, plumbing.

Test keys are generated in temporary directories. The in-repo development
keys are read only to plant copies of them; their contents are never printed.
"""
import io
import os
import secrets
import shutil
import stat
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
DEV_SIGNING = REPO_ROOT / "config" / "dev_bootloader_signing.key"
DEV_E2E = REPO_ROOT / "config" / "dev_e2e.key"
CMAKE = shutil.which("cmake")


def dev_hex(path):
    return flight_keys.normalise_key_text(path.read_text(encoding="ascii"), "dev")


def write_key(directory, name, text=None, mode=0o600):
    path = Path(directory, name)
    path.write_text((text if text is not None else secrets.token_hex(32)) + "\n", encoding="ascii")
    path.chmod(mode)
    return path


def parse(*argv):
    return build.make_parser().parse_args(list(argv))


class KeyPolicyTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.dir = Path(self.tmp.name)

    def tearDown(self):
        self.tmp.cleanup()

    def check(self, path, **kw):
        return flight_keys.check_flight_key(path, "test key", "--signing-key", REPO_ROOT, **kw)

    def assertRefused(self, regex, path, secret_hex=None, **kw):
        with self.assertRaisesRegex(flight_keys.KeyPolicyError, regex) as ctx:
            self.check(path, **kw)
        if secret_hex:
            self.assertNotIn(secret_hex, str(ctx.exception).lower())
        return ctx.exception

    def test_dev_fingerprints_match_files(self):
        # The pinned fingerprints are the committed dev keys'.
        for path in (DEV_SIGNING, DEV_E2E):
            self.assertIn(flight_keys.fingerprint_text(dev_hex(path)), flight_keys.DEV_KEY_FINGERPRINTS)

    def test_good_key_accepted(self):
        key = write_key(self.dir, "signing.key")
        checked = self.check(key)
        self.assertEqual(checked.path, key.resolve())
        self.assertEqual(len(checked.short), 16)
        self.assertNotIn(key.read_text().strip(), repr(checked))

    def test_in_repo_dev_keys_refused(self):
        for path in (DEV_SIGNING, DEV_E2E):
            self.assertRefused("inside the repository", path)

    def test_copied_dev_key_refused_anywhere(self):
        for source in (DEV_SIGNING, DEV_E2E):
            copy = write_key(self.dir, f"flight-{source.stem}.key", dev_hex(source).upper())
            self.assertRefused("copy of an in-repo development key", copy, dev_hex(source))
        # Pinned fingerprints alone catch it, even without the files in config/.
        copy = write_key(self.dir, "renamed.key", "0x" + dev_hex(DEV_SIGNING))
        self.assertRefused("development key", copy, dev_hex(DEV_SIGNING), dev=flight_keys.DEV_KEY_FINGERPRINTS)

    def test_dev_key_names_refused(self):
        self.assertRefused("named like a development key", write_key(self.dir, "dev_e2e.key"))

    def test_symlink_into_repo_refused(self):
        link = self.dir / "link.key"
        link.symlink_to(DEV_SIGNING)
        self.assertRefused("inside the repository", link)

    @unittest.skipUnless(os.name == "posix", "POSIX permissions")
    def test_permissions_and_owner(self):
        secret = secrets.token_hex(32)
        for mode in (0o644, 0o640, 0o604, 0o660):
            error = self.assertRefused("chmod 600", write_key(self.dir, f"k{mode:o}.key", secret, mode), secret)
            self.assertIn(f"{mode:03o}", str(error))
        self.check(write_key(self.dir, "ro.key", mode=0o400))
        self.assertRefused("owned by uid", write_key(self.dir, "other.key"), uid=os.getuid() + 1)

    def test_bad_contents_not_echoed(self):
        secret = secrets.token_hex(31)  # 62 digits: wrong length
        self.assertRefused("exactly 64 hex digits", write_key(self.dir, "short.key", secret), secret)
        bad = "zz" + secrets.token_hex(31)
        self.assertRefused("exactly 64 hex digits", write_key(self.dir, "nothex.key", bad), bad)
        self.assertRefused("all-0x00/0xFF", write_key(self.dir, "zero.key", "0" * 64))
        self.assertRefused("all-0x00/0xFF", write_key(self.dir, "ones.key", "F" * 64))
        self.assertRefused("not a regular file", self.dir)
        self.assertRefused("No such file", self.dir / "missing.key")

    def test_key_set(self):
        signing, e2e = write_key(self.dir, "s.key"), write_key(self.dir, "e.key")
        keys = flight_keys.check_flight_keys(signing, e2e, True, REPO_ROOT)
        self.assertEqual([k.label for k in keys], ["bootloader signing key", "SEDSnet E2E key"])
        self.assertEqual(len(flight_keys.check_flight_keys(signing, None, False, REPO_ROOT)), 1)
        with self.assertRaisesRegex(flight_keys.KeyPolicyError, "--signing-key"):
            flight_keys.check_flight_keys(None, e2e, True, REPO_ROOT)
        with self.assertRaisesRegex(flight_keys.KeyPolicyError, "--key-file"):
            flight_keys.check_flight_keys(signing, None, True, REPO_ROOT)
        same = write_key(self.dir, "same.key", signing.read_text().strip())
        with self.assertRaisesRegex(flight_keys.KeyPolicyError, "same key"):
            flight_keys.check_flight_keys(signing, same, True, REPO_ROOT)

    def test_scan_for_keys(self):
        key = bytes(range(32))
        self.assertEqual(flight_keys.scan_for_keys({"a.bin": b"xx" + key + b"yy", "b.bin": b"clean"},
                                                   {"k": key}), ["a.bin: k"])

    def test_keygen(self):
        target = self.dir / "keys" / "new.key"
        made = flight_keys.generate_key_file(target, REPO_ROOT)
        text = target.read_text()
        self.assertRegex(text, r"^[0-9a-f]{64}\n$")
        self.assertEqual(made.fingerprint, flight_keys.fingerprint_text(text.strip()))
        if os.name == "posix":
            self.assertEqual(stat.S_IMODE(target.stat().st_mode), 0o600)
        self.check(target)  # a generated key passes the flight checks
        with self.assertRaisesRegex(flight_keys.KeyPolicyError, "already exists"):
            flight_keys.generate_key_file(target, REPO_ROOT)
        self.assertEqual(target.read_text(), text)
        with self.assertRaisesRegex(flight_keys.KeyPolicyError, "inside the repository"):
            flight_keys.generate_key_file(REPO_ROOT / "config" / "flight.key", REPO_ROOT)
        self.assertFalse((REPO_ROOT / "config" / "flight.key").exists())

    def test_keygen_command_prints_fingerprint_only(self):
        target = self.dir / "cli.key"
        out = io.StringIO()
        with redirect_stdout(out):
            self.assertEqual(build.main(["--emoji", "off", "keygen", "--output", str(target)]), 0)
        self.assertNotIn(target.read_text().strip(), out.getvalue())
        self.assertIn("fingerprint", out.getvalue())


class FlightBuildPlumbing(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.dir = Path(self.tmp.name)
        self.signing = write_key(self.dir, "signing.key")
        self.e2e = write_key(self.dir, "e2e.key")

    def tearDown(self):
        self.tmp.cleanup()

    def flight_args(self, *extra):
        return parse("build", "--flight", "--encryption", "--signing-key", str(self.signing),
                     "--key-file", str(self.e2e), *extra)

    def test_parser_modes(self):
        args = parse("build", "--flight")
        self.assertEqual((build.build_type_from_args(args), build.build_dir_name(args)), ("Release", "Flight"))
        for cmd in ("flash", "ota", "package", "clean"):
            extra = ("--port", "/dev/x") if cmd == "ota" else ()
            self.assertEqual(build.build_dir_name(parse(cmd, "--flight", *extra)), "Flight")
        with redirect_stdout(io.StringIO()), mock.patch("sys.stderr", io.StringIO()):
            for argv in (("build", "--flight", "--release"), ("build", "--flight", "--debug")):
                with self.assertRaises(SystemExit):
                    parse(*argv)
        self.assertEqual(build.mode_flag(Path("/r/build/Flight")), " --flight")
        self.assertEqual(build.mode_flag(Path("/r/build/Release")), " --release")
        self.assertEqual(build.mode_flag(Path("/r/build/Debug")), "")

    def test_configure_command(self):
        opts = build.options_from_args(self.flight_args())
        self.assertEqual(opts.build_dir, REPO_ROOT / "build" / "Flight")
        cmd = build.configure_command(opts)
        for flag in ("-DCMAKE_BUILD_TYPE=Release", "-DH7_FLIGHT_BUILD=ON", "-DH7_ENABLE_ENCRYPTION=ON",
                     f"-DH7_BOOTLOADER_SIGNING_KEY_FILE={self.signing.resolve()}",
                     f"-DH7_ENCRYPTION_KEY_FILE={self.e2e.resolve()}"):
            self.assertIn(flag, cmd)
        self.assertIn("-DH7_FLIGHT_BUILD=OFF", build.configure_command(build.options_from_args(parse("build"))))

    def test_check_flight_options_output_has_no_key_material(self):
        out = io.StringIO()
        with redirect_stdout(out):
            keys = build.check_flight_options(QUIET, build.options_from_args(self.flight_args()))
        self.assertEqual(len(keys), 2)
        for path in (self.signing, self.e2e):
            self.assertNotIn(path.read_text().strip(), out.getvalue())
        self.assertIn(keys[0].short, out.getvalue())
        with self.assertRaisesRegex(build.FriendlyError, "watchdog"):
            build.check_flight_options(QUIET, build.options_from_args(self.flight_args("--no-watchdog")))

    def test_do_build_refuses_dev_keys_before_running_anything(self):
        ran = []
        flight_dir_existed = (REPO_ROOT / "build" / "Flight").exists()
        cases = [
            parse("build", "--flight"),
            parse("build", "--flight", "--signing-key", str(DEV_SIGNING)),
            parse("build", "--flight", "--encryption", "--signing-key", str(self.signing),
                  "--key-file", str(DEV_E2E)),
        ]
        with mock.patch.object(build, "run", lambda ui, cmd, **kw: ran.append(cmd)), \
                mock.patch.object(build, "which", return_value="/usr/bin/tool"), \
                redirect_stdout(io.StringIO()):
            for args in cases:
                with self.assertRaises(build.FriendlyError):
                    build.do_build(QUIET, build.options_from_args(args))
        self.assertEqual(ran, [])
        self.assertEqual((REPO_ROOT / "build" / "Flight").exists(), flight_dir_existed)

    def fake_build_dir(self, opts, keys, blobs=None, cache=None):
        root = self.dir / "repo"
        (root / "config").mkdir(parents=True, exist_ok=True)
        for src in (DEV_SIGNING, DEV_E2E):
            shutil.copyfile(src, root / "config" / src.name)
        opts.repo_root = root
        bdir = opts.build_dir
        bdir.mkdir(parents=True, exist_ok=True)
        values = {"H7_FLIGHT_BUILD:BOOL": "ON", "CMAKE_BUILD_TYPE:STRING": "Release",
                  "H7_BOOTLOADER_SIGNING_KEY_FILE:FILEPATH": str(keys[0].path),
                  "H7_ENCRYPTION_KEY_FILE:FILEPATH": str(keys[1].path)}
        values.update(cache or {})
        (bdir / "CMakeCache.txt").write_text("".join(f"{k}={v}\n" for k, v in values.items()))
        for name in (build.BOOTLOADER_BIN, build.SLOT_A_IMAGE, build.SLOT_B_IMAGE, build.BOOTLOADER_BUNDLE):
            (bdir / name).write_bytes((blobs or {}).get(name, os.urandom(512)))
        return bdir

    def post_check(self, returncode=0, **kw):
        opts = build.options_from_args(self.flight_args())
        with redirect_stdout(io.StringIO()):
            keys = build.check_flight_options(QUIET, opts)
        bdir = self.fake_build_dir(opts, keys, **kw)
        calls = []

        def runner(cmd, **kwargs):
            calls.append(cmd)
            return subprocess.CompletedProcess(cmd, returncode, "sign_bootloader: x: signature valid\n", "")
        with redirect_stdout(io.StringIO()):
            build.flight_post_checks(QUIET, opts, keys, runner=runner)
        return bdir, calls

    def test_post_checks_pass_and_verify_bundle(self):
        bdir, calls = self.post_check()
        self.assertEqual(calls[0][2:], ["verify", "--key-file", str(self.signing.resolve()),
                                        "--bundle", str(bdir / build.BOOTLOADER_BUNDLE)])
        self.assertTrue(calls[0][1].endswith("sign_bootloader.py"))
        if os.name == "posix":
            self.assertEqual(stat.S_IMODE(bdir.stat().st_mode), 0o700)

    def test_post_checks_refuse(self):
        dev = bytes.fromhex(dev_hex(DEV_SIGNING))
        with self.assertRaises(build.FriendlyError) as ctx:
            self.post_check(blobs={build.BOOTLOADER_BIN: b"\0" * 64 + dev + b"\0" * 64})
        self.assertIn(f"{build.BOOTLOADER_BIN}: dev_bootloader_signing.key", str(ctx.exception))
        self.assertNotIn(dev.hex(), str(ctx.exception))
        with self.assertRaisesRegex(build.FriendlyError, "does not verify"):
            self.post_check(returncode=1)
        with self.assertRaisesRegex(build.FriendlyError, "H7_BOOTLOADER_SIGNING_KEY_FILE"):
            self.post_check(cache={"H7_BOOTLOADER_SIGNING_KEY_FILE:FILEPATH": str(DEV_SIGNING)})
        with self.assertRaisesRegex(build.FriendlyError, "H7_FLIGHT_BUILD"):
            self.post_check(cache={"H7_FLIGHT_BUILD:BOOL": "OFF"})


@unittest.skipIf(CMAKE is None, "cmake not found")
class CMakeGuardTests(unittest.TestCase):
    def run_guard(self, key):
        result = subprocess.run([CMAKE, f"-DH7_SOURCE_ROOT={REPO_ROOT}", f"-DH7_CHECK_KEY_FILE={key}",
                                 "-DH7_CHECK_KEY_LABEL=TEST_KEY", "-P",
                                 str(REPO_ROOT / "cmake" / "flight_keys.cmake")],
                                capture_output=True, text=True)
        # CMake wraps messages; compare with whitespace collapsed.
        result.stderr = " ".join(result.stderr.split())
        return result

    def test_guard(self):
        with tempfile.TemporaryDirectory() as tmp:
            good = self.run_guard(write_key(tmp, "good.key"))
            self.assertEqual(good.returncode, 0, good.stderr)
            copy = write_key(tmp, "copy.key", dev_hex(DEV_E2E).upper())
            refused = self.run_guard(copy)
            self.assertNotEqual(refused.returncode, 0)
            self.assertIn("development key", refused.stderr)
            self.assertNotIn(dev_hex(DEV_E2E), (refused.stdout + refused.stderr).lower())
            inside = self.run_guard(DEV_SIGNING)
            self.assertNotEqual(inside.returncode, 0)
            self.assertIn("inside the source tree", inside.stderr)
            short = self.run_guard(write_key(tmp, "short.key", "abcd"))
            self.assertIn("64 hex digits", short.stderr)


if __name__ == "__main__":
    unittest.main()
