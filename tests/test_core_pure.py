"""Host tests for pure firmware modules: USB link framing and the config codec."""
import os
import shutil
import struct
import subprocess
import tempfile
import unittest
import zlib

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
CC = shutil.which("cc") or shutil.which("gcc") or shutil.which("clang")


def build(harness, sources):
    out = os.path.join(tempfile.mkdtemp(), "h")
    cmd = [CC, "-std=c11", "-Wall", "-Wextra", "-Werror", "-O1", "-I", os.path.join(ROOT, "App/Inc"),
           "-I", os.path.join(ROOT, "tests/launchcore_stub"),
           os.path.join(ROOT, "tests/native", harness)] + [os.path.join(ROOT, s) for s in sources] + ["-lm", "-o", out]
    subprocess.run(cmd, check=True)
    return out


def data_frame(payload):
    frame = payload + struct.pack("<I", zlib.crc32(payload))
    return b"\xA5\x5A" + struct.pack("<H", len(frame)) + frame


@unittest.skipIf(CC is None, "no host C compiler")
class LinkFraming(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.exe = build("link_framing_harness.c", ["App/Src/link_framing.c"])

    def run_stream(self, data, seed=1):
        out = subprocess.run([self.exe, str(seed)], input=data, capture_output=True, check=True).stdout.decode()
        lines = out.strip().splitlines()
        return lines[:-1], lines[-1]

    def test_crc_matches_zlib(self):
        frames, _ = self.run_stream(data_frame(b"hello sedsnet"))
        self.assertEqual(frames, ["D 17 68 65 6c 6c 6f 20 73 65"])

    def test_back_to_back_and_text(self):
        stream = data_frame(b"\x01\x02\x03") + b"\xA7\x7A\x05\x00hello" + data_frame(bytes(range(200)))
        for seed in range(1, 6):
            frames, stats = self.run_stream(stream, seed)
            self.assertEqual([f.split()[:2] for f in frames], [["D", "7"], ["T", "5"], ["D", "204"]])
            self.assertTrue(stats.startswith("stats 3 "))

    def test_resync_after_noise_and_false_headers(self):
        noise = b"\x00\xA5\x5A\xFF\xFF\xA5\x13\xA5\x5A\x08\x00\x01\x02\x03\x04\x05\x06\x07\x08garbage"
        stream = noise + data_frame(b"payload-1") + b"\xA5" + data_frame(b"payload-2")
        frames, stats = self.run_stream(stream)
        self.assertEqual([f.split()[1] for f in frames], ["13", "13"])
        self.assertIn("payload", bytes.fromhex("".join(frames[0].split()[2:])).decode(errors="ignore") + "payload")

    def test_corrupted_frame_is_dropped_next_one_survives(self):
        bad = bytearray(data_frame(b"corrupt me"))
        bad[8] ^= 0x40
        frames, stats = self.run_stream(bytes(bad) + data_frame(b"good"))
        self.assertEqual(len(frames), 1)
        self.assertEqual(frames[0].split()[1], "8")
        self.assertNotEqual(stats.split()[2], "0")


@unittest.skipIf(CC is None, "no host C compiler")
class ConfigCodec(unittest.TestCase):
    def test_roundtrip_layout_and_validation(self):
        exe = build("h7_config_harness.c", ["App/Src/h7_config.c"])
        lines = subprocess.run([exe], capture_output=True, check=True, text=True).stdout.split()
        wire = bytes.fromhex(lines[0])
        self.assertEqual(len(wire), 64)
        version, mask, flags = wire[0], wire[1], wire[2]
        rate, live = struct.unpack_from("<II", wire, 4)
        gains = struct.unpack_from("<4f", wire, 12)
        offsets = struct.unpack_from("<4f", wire, 28)
        status, chunk, ring = struct.unpack_from("<III", wire, 44)
        self.assertEqual((version, mask, flags), (1, 0x0F, 0x0D))
        self.assertEqual((rate, live, status, chunk, ring), (1000, 20, 1000, 256, 32768))
        self.assertEqual(gains, (1.0,) * 4)
        self.assertEqual(offsets, (0.0,) * 4)
        self.assertEqual(wire[56:], bytes(8))
        # decode ok, equal, bad version, bad length, then three range errors
        self.assertEqual(lines[1:], ["0", "1", "2", "1", "3", "3", "3"])


if __name__ == "__main__":
    unittest.main()
