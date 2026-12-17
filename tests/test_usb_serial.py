"""The bootloader's USB recovery port: the real Bootloader/usb_serial.c against a
host in software, and how tools/flash_usb.py finds it."""
import re
import shutil
import subprocess
import sys
import tempfile
import types
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
import flash_usb  # noqa: E402

CC = shutil.which("cc") or shutil.which("gcc") or shutil.which("clang")


@unittest.skipUnless(CC, "no host C compiler")
class Device(unittest.TestCase):
    def test_enumerates_and_moves_data(self):
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / "host"
            subprocess.run([CC, "-std=gnu11", "-Wall", "-Wextra", "-Werror", "-g", "-fsanitize=address,undefined",
                            "-I", str(ROOT / "tests" / "usb_stub"), "-I", str(ROOT / "Bootloader"),
                            str(ROOT / "Bootloader" / "usb_serial.c"), str(ROOT / "tests" / "usb_stub" / "host.c"),
                            "-o", str(exe)], check=True)
            ran = subprocess.run([str(exe)], capture_output=True, text=True, timeout=60)
        self.assertEqual((ran.returncode, ran.stdout), (0, "ok\n"), ran.stderr)


class FindPort(unittest.TestCase):
    BOOT = types.SimpleNamespace(device="/dev/boot", vid=flash_usb.VID, pid=flash_usb.PID)
    APP = types.SimpleNamespace(device="/dev/app", vid=flash_usb.APP_VID, pid=flash_usb.APP_PID)
    OTHER = types.SimpleNamespace(device="/dev/other", vid=None, pid=None)

    def find(self, *steps, seconds=5.0):
        now, asked, left = [0.0], [], list(steps)

        def comports():
            return left.pop(0) if len(left) > 1 else left[0]

        def sleep(s):
            now[0] += s
        port = flash_usb.wait_for_port(seconds, asked.append, lambda m: None, comports, lambda: now[0], sleep)
        return port, asked

    def test_ids_match_the_firmware_and_the_ui(self):
        header = (ROOT / "Bootloader" / "usb_serial.h").read_text()
        ids = [int(x, 16) for x in re.findall(r"USB_SERIAL_[VP]ID (0x[0-9A-F]+)u", header)]
        self.assertEqual(ids, [flash_usb.VID, flash_usb.PID])
        schema = (ROOT / "ui" / "src" / "schema.rs").read_text()
        ids = [int(x, 16) for x in re.findall(r"USB_[VP]ID: u16 = (0x[0-9A-Fa-f]+)", schema)]
        self.assertEqual(ids, [flash_usb.APP_VID, flash_usb.APP_PID])

    def test_bootloader_is_used_at_once(self):
        self.assertEqual(self.find([self.OTHER, self.BOOT]), ("/dev/boot", []))

    def test_application_is_asked_once(self):
        steps = [[self.APP]] * 3 + [[]] * 3 + [[self.BOOT]]
        self.assertEqual(self.find(*steps), ("/dev/boot", ["/dev/app"]))

    def test_nothing_there(self):
        with self.assertRaisesRegex(TimeoutError, "no bootloader on USB"):
            self.find([self.OTHER])


if __name__ == "__main__":
    unittest.main()
