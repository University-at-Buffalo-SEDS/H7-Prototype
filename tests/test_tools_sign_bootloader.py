import hashlib
import hmac
import io
import struct
import tempfile
import unittest
import zlib
from contextlib import redirect_stdout
from pathlib import Path

from test_tools_support import LAUNCHCORE, REPO_ROOT

import sign_bootloader


class KeyTests(unittest.TestCase):
    def test_load_key_and_signature(self):
        with tempfile.TemporaryDirectory() as tmp:
            key_file = Path(tmp) / "k.key"
            key = bytes(range(32))
            key_file.write_text(key.hex() + "\n")
            self.assertEqual(sign_bootloader.load_key(key_file), key)
            data = b"bootloader" * 100
            expected = hmac.new(key, hashlib.sha256(data).digest(), hashlib.sha256).digest()
            self.assertEqual(sign_bootloader.compute_signature(key, data), expected)
            self.assertEqual(len(expected), 32)

    def test_bad_keys(self):
        with tempfile.TemporaryDirectory() as tmp:
            key_file = Path(tmp) / "k.key"
            for text in ("abcd", "zz" * 32, "00" * 31):
                key_file.write_text(text)
                with self.assertRaises(sign_bootloader.SignError):
                    sign_bootloader.load_key(key_file)

    def test_repo_dev_key_parses(self):
        key_file = REPO_ROOT / "config" / "dev_bootloader_signing.key"
        if key_file.is_file():
            self.assertEqual(len(sign_bootloader.load_key(key_file)), 32)


@unittest.skipIf(LAUNCHCORE is None, "LaunchCore tools not found")
class BundleTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.dir = Path(self.tmp.name)
        self.key = bytes.fromhex("11" * 16 + "22" * 16)
        self.key_file = self.dir / "sign.key"
        self.key_file.write_text(self.key.hex())
        self.bin = self.dir / "H7-PrototypeBootloader.bin"
        self.bin.write_bytes(struct.pack("<II", 0x24050000, 0x08000199) + bytes(range(256)) * 40)
        self.out = self.dir / "H7-Prototype.bootloader.lcbundle"

    def tearDown(self):
        self.tmp.cleanup()

    def test_bundle_carries_hmac_signature(self):
        with redirect_stdout(io.StringIO()):
            code = sign_bootloader.main(["--launchcore-dir", str(LAUNCHCORE), "--bootloader", str(self.bin),
                                         "--version", "3", "--key-file", str(self.key_file),
                                         "--output", str(self.out)])
        self.assertEqual(code, 0)
        data = self.out.read_bytes()
        header = sign_bootloader.parse_bundle_header(data)
        boot = self.bin.read_bytes()
        expected_sig = hmac.new(self.key, hashlib.sha256(boot).digest(), hashlib.sha256).digest()
        self.assertEqual(header["magic"], 0x4C43424E)
        self.assertEqual(header["bootloader_version"], 3)
        self.assertEqual(header["bootloader_signature_size"], 32)
        self.assertEqual(header["bootloader_signature"][:32], expected_sig)
        self.assertEqual(header["bootloader_signature"][32:], bytes(32))
        self.assertEqual(header["bootloader_sha256"], hashlib.sha256(boot).digest())
        self.assertEqual(header["bootloader_crc32"], zlib.crc32(boot))
        self.assertEqual(header["app_size"], 0)
        start = header["bootloader_offset"]
        self.assertEqual(start % 256, 0)
        self.assertEqual(data[start:start + header["bootloader_size"]], boot)
        self.assertNotIn(".sig", "".join(p.name for p in self.dir.iterdir()))

    def test_validation_catches_tampering(self):
        sign_bootloader.sign(LAUNCHCORE, self.bin, 2, self.key_file, self.out)
        data = bytearray(self.out.read_bytes())
        boot = self.bin.read_bytes()
        sig = sign_bootloader.compute_signature(self.key, boot)
        with self.assertRaisesRegex(sign_bootloader.SignError, "version"):
            sign_bootloader.validate_bundle(bytes(data), boot, 5, sig)
        data[-1] ^= 1
        with self.assertRaisesRegex(sign_bootloader.SignError, "payload"):
            sign_bootloader.validate_bundle(bytes(data), boot, 2, sig)
        data[8] ^= 1
        with self.assertRaisesRegex(sign_bootloader.SignError, "CRC"):
            sign_bootloader.parse_bundle_header(bytes(data))

    def test_oversize_bootloader_rejected(self):
        self.bin.write_bytes(bytes(0x20001))
        with self.assertRaisesRegex(sign_bootloader.SignError, "holds"):
            sign_bootloader.sign(LAUNCHCORE, self.bin, 2, self.key_file, self.out)

    def test_missing_mkbundle(self):
        with self.assertRaisesRegex(sign_bootloader.SignError, "mkbundle"):
            sign_bootloader.sign(self.dir, self.bin, 2, self.key_file, self.out)


if __name__ == "__main__":
    unittest.main()
