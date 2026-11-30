import binascii
import io
import struct
import tempfile
import unittest
from contextlib import redirect_stdout, redirect_stderr
from pathlib import Path

from test_tools_support import LAUNCHCORE, SLOT_A, SLOT_B, FakeBootloader, make_image

import launchcore_recover as lcrp


class FrameTests(unittest.TestCase):
    def test_encode_layout_and_crc(self):
        frame = lcrp.encode_frame(lcrp.OP_DATA, 0x100, b"\x01\x02\x03")
        magic, version, opcode, length, offset, crc = struct.unpack_from("<IBBHII", frame)
        self.assertEqual((magic, version, opcode, length, offset), (0x5052434C, 1, 3, 3, 0x100))
        self.assertEqual(frame[:4], b"LCRP")
        self.assertEqual(crc, binascii.crc32(frame[:12] + b"\x01\x02\x03") & 0xFFFFFFFF)
        self.assertEqual(frame[16:], b"\x01\x02\x03")

    def test_known_vector(self):
        # INFO with no payload: CRC over the 12 header bytes only.
        frame = lcrp.encode_frame(lcrp.OP_INFO)
        self.assertEqual(frame[:12].hex(), "4c4352500101000000000000")
        self.assertEqual(struct.unpack_from("<I", frame, 12)[0], binascii.crc32(frame[:12]))

    def test_round_trip(self):
        for opcode, offset, payload in ((1, 0, b""), (3, 4096, bytes(range(256))), (0x84, 5, b"x" * 8)):
            self.assertEqual(lcrp.decode_frame(lcrp.encode_frame(opcode, offset, payload)),
                             (opcode, offset, payload))

    def test_decode_rejects_corruption(self):
        frame = bytearray(lcrp.encode_frame(lcrp.OP_DATA, 0, b"abcd"))
        frame[-1] ^= 1
        with self.assertRaisesRegex(lcrp.RecoveryError, "CRC"):
            lcrp.decode_frame(bytes(frame))
        with self.assertRaisesRegex(lcrp.RecoveryError, "magic"):
            lcrp.decode_frame(b"\0" * 16)
        with self.assertRaisesRegex(lcrp.RecoveryError, "length"):
            lcrp.decode_frame(lcrp.encode_frame(1, 0, b"ab")[:-1])

    def test_transact_skips_noise_and_stale_responses(self):
        port = FakeBootloader(noise=b"app log line\r\n\x4c\x52")
        port.tx.extend(b"garbage")
        port._respond(lcrp.OP_INFO, 0)  # stale INFO answer queued before RESET
        response = lcrp.transact(port, lcrp.OP_RESET, timeout=1.0)
        self.assertEqual(response.status, 0)
        self.assertEqual(port.reset_count, 1)


@unittest.skipIf(LAUNCHCORE is None, "LaunchCore tools not found")
class UploadTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.dir = Path(self.tmp.name)

    def tearDown(self):
        self.tmp.cleanup()

    def image(self, slot=SLOT_A, size=3001):
        return make_image(self.dir, slot, payload_size=size).read_bytes()

    def test_upload_installs_image_with_alignment_rule(self):
        image = self.image(size=5003)  # final chunk not a multiple of 16
        port = FakeBootloader()
        seen = []
        lcrp.upload(port, image, progress=lambda done, total: seen.append((done, total)))
        self.assertEqual(port.installed, image)
        self.assertEqual(port.reset_count, 1)
        self.assertTrue(all(n <= 256 for n in port.data_lengths))
        self.assertTrue(all(n % 16 == 0 for n in port.data_lengths[:-1]))
        self.assertNotEqual(port.data_lengths[-1] % 16, 0)
        offsets = [off for op, off, _ in port.frames if op == lcrp.OP_DATA]
        self.assertTrue(all(off % 16 == 0 for off in offsets))
        self.assertEqual(seen[-1], (len(image), len(image)))
        ops = [op for op, _, _ in port.frames]
        self.assertEqual(ops[:2], [lcrp.OP_INFO, lcrp.OP_BEGIN])
        self.assertEqual(ops[-1], lcrp.OP_FINISH)
        self.assertEqual(port.frames[1][1], len(image))  # BEGIN offset = image size

    def test_small_chunks(self):
        image = self.image(size=777)
        port = FakeBootloader()
        lcrp.upload(port, image, chunk_size=48)
        self.assertEqual(port.installed, image)
        self.assertEqual(max(port.data_lengths), 48)

    def test_chunk_size_validation(self):
        image = self.image()
        for bad in (0, 100, 272, 512):
            with self.assertRaises(ValueError):
                lcrp.upload(FakeBootloader(), image, chunk_size=bad)

    def test_refuses_slot_b_image_without_sending(self):
        image = self.image(slot=SLOT_B)
        port = FakeBootloader()
        with self.assertRaisesRegex(lcrp.RecoveryError, "slot-A"):
            lcrp.upload(port, image)
        self.assertEqual(port.frames, [])

    def test_refuses_corrupt_image(self):
        image = bytearray(self.image())
        image[-1] ^= 0xFF
        with self.assertRaisesRegex(lcrp.RecoveryError, "CRC32"):
            lcrp.require_slot_a(bytes(image))
        with self.assertRaisesRegex(lcrp.RecoveryError, "not a LaunchCore image"):
            lcrp.require_slot_a(b"\0" * 1024)

    def test_image_too_large_for_slot(self):
        image = self.image()
        port = FakeBootloader(slot_size=1024)
        with self.assertRaisesRegex(lcrp.RecoveryError, "slot holds"):
            lcrp.upload(port, image)

    def test_status_error_aborts(self):
        image = self.image()
        port = FakeBootloader()
        original = port._handle

        def failing(opcode, offset, payload):
            if opcode == lcrp.OP_DATA and offset == 512:
                port._respond(opcode, 3)  # storage error
                return
            original(opcode, offset, payload)
        port._handle = failing
        with self.assertRaises(lcrp.StatusError) as ctx:
            lcrp.upload(port, image)
        self.assertEqual(ctx.exception.status, 3)
        self.assertIn("storage", str(ctx.exception))
        self.assertEqual(port.frames[-1][0], lcrp.OP_ABORT)
        self.assertIsNone(port.installed)

    def test_wait_for_bootloader_catches_window(self):
        port = FakeBootloader(ignore_infos=7)
        info = lcrp.wait_for_bootloader(port, seconds=5, interval=0.005)
        self.assertEqual(info.status, 0)
        self.assertEqual(info.slot_size, 0x01000000)
        self.assertEqual(port.tx, bytearray())  # queued answers drained
        image = self.image()
        lcrp.upload(port, image, info=info)
        self.assertEqual(port.installed, image)

    def test_wait_for_bootloader_honours_ready(self):
        port = FakeBootloader()
        calls = {"n": 0}

        def ready():
            calls["n"] += 1
            return calls["n"] > 5
        lcrp.wait_for_bootloader(port, seconds=5, interval=0.005, ready=ready)
        infos = [f for f in port.frames if f[0] == lcrp.OP_INFO]
        self.assertGreaterEqual(len(infos), 6)

    def test_wait_for_bootloader_times_out(self):
        port = FakeBootloader(silent=True)
        with self.assertRaisesRegex(TimeoutError, "did not answer"):
            lcrp.wait_for_bootloader(port, seconds=0.2, interval=0.01)

    def test_cli_refuses_slot_b_before_opening_port(self):
        path = make_image(self.dir, SLOT_B)
        err = io.StringIO()
        with redirect_stdout(io.StringIO()), redirect_stderr(err):
            code = lcrp.main(["/dev/null-port", str(path)])
        self.assertEqual(code, 2)
        self.assertIn("slot-A", err.getvalue())


if __name__ == "__main__":
    unittest.main()
