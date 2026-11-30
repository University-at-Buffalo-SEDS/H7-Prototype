import hashlib
import io
import json
import tempfile
import unittest
import zipfile
from contextlib import redirect_stderr, redirect_stdout
from pathlib import Path

from test_tools_support import LAUNCHCORE, SLOT_A, SLOT_B, make_image

import mkpackage
import sign_bootloader


@unittest.skipIf(LAUNCHCORE is None, "LaunchCore tools not found")
class PackageTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.dir = Path(self.tmp.name)
        self.a = make_image(self.dir, SLOT_A, "1.2.3", 4000, "a")
        self.b = make_image(self.dir, SLOT_B, "1.2.3", 4100, "b")
        key = self.dir / "k.key"
        key.write_text("ab" * 32)
        boot = self.dir / "boot.bin"
        boot.write_bytes(bytes(range(256)) * 8)
        self.bundle = self.dir / "bootloader.lcbundle"
        sign_bootloader.sign(LAUNCHCORE, boot, 2, key, self.bundle)
        self.out = self.dir / "H7-Prototype.h7fw"

    def tearDown(self):
        self.tmp.cleanup()

    def run_main(self, *extra):
        argv = ["--slot-a", str(self.a), "--slot-b", str(self.b), "--app-version", "1.2.3",
                "--bootloader-version", "2", "--output", str(self.out), *extra]
        err = io.StringIO()
        with redirect_stdout(io.StringIO()), redirect_stderr(err):
            code = mkpackage.main(argv)
        return code, err.getvalue()

    def test_manifest_exact(self):
        code, err = self.run_main("--bootloader-bundle", str(self.bundle))
        self.assertEqual(code, 0, err)
        with zipfile.ZipFile(self.out) as archive:
            names = archive.namelist()
            manifest = json.loads(archive.read("manifest.json"))
            members = {name: archive.read(name) for name in names if name != "manifest.json"}
        self.assertEqual(names[0], "manifest.json")
        expected = {
            "format": 1, "board": "H7-Prototype", "app_version": "1.2.3", "bootloader_version": 2,
            "images": {"A": "slotA.launchcore.img", "B": "slotB.launchcore.img"},
            "slot_base": {"A": "0x90040000", "B": "0x91040000"},
            "bootloader_bundle": "bootloader.lcbundle",
            "sha256": {
                "slotA.launchcore.img": hashlib.sha256(self.a.read_bytes()).hexdigest(),
                "slotB.launchcore.img": hashlib.sha256(self.b.read_bytes()).hexdigest(),
                "bootloader.lcbundle": hashlib.sha256(self.bundle.read_bytes()).hexdigest(),
            },
        }
        self.assertEqual(manifest, expected)
        self.assertEqual(list(manifest), list(expected))  # key order
        self.assertEqual(members["slotA.launchcore.img"], self.a.read_bytes())
        self.assertEqual(members["slotB.launchcore.img"], self.b.read_bytes())
        self.assertEqual(members["bootloader.lcbundle"], self.bundle.read_bytes())

    def test_reproducible_and_bundle_optional(self):
        self.assertEqual(self.run_main()[0], 0)
        first = self.out.read_bytes()
        self.assertEqual(self.run_main()[0], 0)
        self.assertEqual(first, self.out.read_bytes())
        with zipfile.ZipFile(self.out) as archive:
            manifest = json.loads(archive.read("manifest.json"))
            self.assertNotIn("bootloader.lcbundle", archive.namelist())
        self.assertNotIn("bootloader_bundle", manifest)
        self.assertEqual(set(manifest["sha256"]), {"slotA.launchcore.img", "slotB.launchcore.img"})

    def test_swapped_slots_rejected(self):
        self.a, self.b = self.b, self.a
        code, err = self.run_main()
        self.assertEqual(code, 1)
        self.assertIn("slot A image is linked for 0x91040000", err)
        self.assertFalse(self.out.exists())

    def test_version_mismatch_rejected(self):
        code, err = self.run_main()
        self.assertEqual(code, 0)
        argv_err = mkpackage.make_package
        with self.assertRaisesRegex(mkpackage.PackageError, "header version"):
            argv_err(self.a, self.b, self.out, "1.2.4", 2)
        with self.assertRaisesRegex(mkpackage.PackageError, "MAJOR.MINOR.PATCH"):
            argv_err(self.a, self.b, self.out, "1.2", 2)

    def test_bundle_version_mismatch_rejected(self):
        with self.assertRaisesRegex(mkpackage.PackageError, "bundle version"):
            mkpackage.make_package(self.a, self.b, self.out, "1.2.3", 3, self.bundle)

    def test_slot_bases_from_board_config(self):
        self.assertEqual(mkpackage.slot_bases(), {"A": 0x90040000, "B": 0x91040000})
        self.assertEqual(mkpackage.slot_bases(self.dir / "missing.h"), mkpackage.DEFAULT_SLOT_BASE)


if __name__ == "__main__":
    unittest.main()
