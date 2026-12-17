"""SWD link (Bootloader/swd_link.c, tools/swd_link.py): the real firmware code
and the real host code with a stand-in for OpenOCD between them. No hardware."""
import ctypes
import io
import os
import re
import socketserver
import struct
import subprocess
import sys
import tempfile
import threading
import time
import unittest
from contextlib import redirect_stdout
from pathlib import Path
from types import SimpleNamespace
from unittest import mock

from test_core_pure import CC
from test_tools_support import REPO_ROOT, load_build_module

import flash_swd
import hwtest
import swd_link

build = load_build_module()
LAUNCHCORE = next((d for d in (REPO_ROOT / "build").glob("*/_deps/sedslaunchcore-src")
                   if (d / "bootloader" / "src" / "recovery_lcrp.c").is_file()), None)


def compile_board(directory, lcrp):
    library = Path(directory, "board_lcrp.so" if lcrp else "board.so")
    cmd = [CC, "-std=gnu11", "-Wall", "-Wextra", "-Werror", "-O1", "-shared", "-fPIC", "-DSWD_LINK_HOST_TEST",
           "-I", str(REPO_ROOT / "Bootloader"), str(REPO_ROOT / "Bootloader" / "swd_link.c"),
           str(REPO_ROOT / "tests" / "swd_link_board.c"), "-o", str(library)]
    if lcrp:
        cmd += ["-DWITH_LCRP", "-Wno-unused-variable", "-DLAUNCHCORE_LCRP_PROVISION=0", "-DLAUNCHCORE_LCRP_WRITE_ALIGN=16",
                "-I", str(LAUNCHCORE / "bootloader" / "include"),
                str(LAUNCHCORE / "bootloader" / "src" / "recovery_lcrp.c")]
    result = subprocess.run(cmd, capture_output=True, text=True)
    if result.returncode:
        raise AssertionError(result.stderr)
    return ctypes.CDLL(str(library))


class FakeOpenOcd(socketserver.ThreadingTCPServer):
    """OpenOCD's Tcl port in front of the board library's memory."""
    daemon_threads = allow_reuse_address = True

    def __init__(self, board):
        self.board, self.fail, self.outside = board, 0, []
        board.board_memory.restype = ctypes.c_void_p
        self.memory, self.size = board.board_memory(), board.board_memory_size()
        super().__init__(("127.0.0.1", 0), self.Handler)
        threading.Thread(target=self.serve_forever, daemon=True).start()

    class Handler(socketserver.BaseRequestHandler):
        def handle(self):
            data = b""
            while chunk := self.request.recv(65536):
                data += chunk
                while b"\x1a" in data:
                    command, data = data.split(b"\x1a", 1)
                    self.request.sendall(self.server.answer(command.decode()).encode() + b"\x1a")

    def answer(self, command):
        command = re.fullmatch(r"list \[catch \{(.*)\} answer\] \$answer", command).group(1)
        if self.fail:
            self.fail -= 1
            return "1 {}"
        if m := re.fullmatch(r"stm32h7x\.cpu0 read_memory (\S+) 32 (\d+)", command):
            at, count = int(m[1], 0) - swd_link.BASE, int(m[2])
            assert 0 <= at and at + 4 * count <= self.size
            words = struct.unpack(f"<{count}I", ctypes.string_at(self.memory + at, 4 * count))
            return "0 {" + " ".join(map(hex, words)) + "}" if count > 1 else f"0 {words[0]:#x}"
        m = re.fullmatch(r"stm32h7x\.cpu0 write_memory (\S+) (8|32) \{(.*)\}", command)
        address, values = int(m[1], 0), [int(v, 0) for v in m[3].split()]
        if address == swd_link.AIRCR:
            assert values == [swd_link.SYSRESETREQ]
            ctypes.c_int.in_dll(self.board, "g_reset").value = 1
            return "1 {}"  # the reset cuts its own answer off
        data = bytes(values) if m[2] == "8" else struct.pack(f"<{len(values)}I", *values)
        at = address - swd_link.BASE
        assert 0 <= at and at + len(data) <= self.size
        ctypes.memmove(self.memory + at, data, len(data))
        return "0 {}"


class Memory(swd_link.OpenOcd):
    """OpenOcd without the process."""

    def __init__(self, server):
        self.tcl, self.alive = swd_link.Tcl(server.server_address[1]), True

    def running(self):
        return self.alive

    def errors(self):
        return "gone"

    def close(self):
        self.tcl.close()


@unittest.skipIf(CC is None, "no host C compiler")
class BoardCase(unittest.TestCase):
    lcrp = False

    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.board = compile_board(tmp.name, self.lcrp)
        self.server = FakeOpenOcd(self.board)
        self.addCleanup(self.server.server_close)
        self.addCleanup(self.server.shutdown)
        self.link = swd_link.SwdLink(Memory(self.server))
        self.addCleanup(self.link.close)

    def raw(self):
        return ctypes.string_at(self.server.memory, self.server.size)


@unittest.skipIf(CC is None, "no host C compiler")
class Rings(BoardCase):
    def print(self, data):
        return self.board.board_print(data, len(data))

    def key(self):
        byte = ctypes.c_uint8()
        self.board.swd_link_read.restype = ctypes.c_bool
        return byte.value if self.board.swd_link_read(ctypes.byref(byte)) else None

    def test_addresses_match_the_firmware(self):
        header = (REPO_ROOT / "Bootloader" / "swd_link.h").read_text()
        value = lambda name: int(re.search(rf"#define {name} (\w+?)u\b", header)[1], 0)
        self.assertEqual(swd_link.BASE, value("SWD_LINK_BASE"))
        self.assertEqual((swd_link.UP_SIZE, swd_link.DOWN_SIZE), (value("SWD_LINK_UP_SIZE"), value("SWD_LINK_DOWN_SIZE")))
        self.assertEqual(value("SWD_LINK_BASE") + value("SWD_LINK_RESERVED"), 0x20020000)  # the end of DTCM

    def test_foreign_ram_is_never_written(self):
        ctypes.memset(self.server.memory, 0xA5, self.server.size)
        before = self.raw()
        self.assertEqual(self.link.read(10), b"")
        self.link.write(b"hello")
        self.link.reset()
        self.assertEqual(self.raw(), before)

    def test_a_long_report_arrives_whole(self):
        self.board.swd_link_init(False)
        self.link.read(1)  # attaches
        sent = bytes(i * 7 % 251 for i in range(50_000))
        lost = []
        writer = threading.Thread(target=lambda: lost.extend(self.print(sent[i:i + 190]) for i in range(0, len(sent), 190)))
        writer.start()
        got, deadline = b"", time.monotonic() + 20
        while len(got) < len(sent) and time.monotonic() < deadline:
            got += self.link.read(256)
        writer.join()
        self.assertEqual((got, sum(lost)), (sent, 0))

    def test_without_a_host_the_newest_text_stays(self):
        self.board.swd_link_init(False)
        for i in range(1000):
            self.assertEqual(self.print(b"line %04d\n" % i), 0)
        self.link.timeout = 0.1
        text = self.link.read(10_000)
        self.assertEqual(len(text), swd_link.UP_SIZE - 1)
        self.assertTrue(text.endswith(b"line 0998\nline 0999\n"))

    def test_unread_text_survives_a_watchdog_reset_only(self):
        self.board.swd_link_init(True)  # power-on: nothing to keep
        self.print(b"CPU fault in test 'ram'\n")
        self.board.swd_link_init(True)
        self.print(b"HWTEST RESUME\n")
        self.assertEqual(self.link.read(100), b"CPU fault in test 'ram'\nHWTEST RESUME\n")
        self.print(b"old")
        self.board.swd_link_init(False)
        self.assertEqual(self.link.read(100), b"")

    def test_keys_and_a_host_that_dies(self):
        self.board.swd_link_init(False)
        self.assertIsNone(self.key())
        self.link.write(b"r")
        self.assertEqual(self.key(), ord("r"))
        self.link.write_timeout = 0.05
        with self.assertRaises(TimeoutError):  # nobody reads
            self.link.write(bytes(2000))

    def test_short_outages_are_ridden_out_and_long_ones_reported(self):
        self.board.swd_link_init(False)
        self.print(b"after the stall")
        self.server.fail = 5
        self.link.timeout = 1.0
        self.assertEqual(self.link.read(100), b"after the stall")
        self.server.fail = 10**9
        self.link.sleep, self.link.answered_at = lambda s: None, time.monotonic() - 60
        with self.assertRaisesRegex(swd_link.SwdError, "lost"):
            self.link.read(1)
        self.link.memory.alive = False
        with self.assertRaisesRegex(swd_link.SwdError, "OpenOCD stopped: gone"):
            self.link.read(1)

    def test_hwtest_command_reads_the_report_over_swd(self):
        self.board.swd_link_init(False)
        self.print(b"HWTEST RESULT: FAIL (the run before)\r\n")
        reset = self.link.reset

        def restart():
            reset()
            self.assertNotEqual(self.raw()[:10], b"SEGGER RTT")
            self.board.swd_link_init(False)
            self.print(b"HWTEST START: H7 Prototype hardware test, 1 test(s): leds\r\nHWTEST RESULT: PASS (1 passed)\r\n")
        self.link.reset = restart
        out = io.StringIO()
        with mock.patch.object(swd_link, "open_link", return_value=self.link) as opened, redirect_stdout(out):
            self.assertEqual(build.hwtest_monitor("swd", ["never run"], ["leds"], False, connect="port=SWD"), "PASS")
        self.assertEqual(opened.call_args.args[0], "port=SWD")
        self.assertNotIn("the run before", out.getvalue())


@unittest.skipIf(LAUNCHCORE is None, "LaunchCore not fetched yet")
class Recovery(BoardCase):
    """launchcore_flash.py's recovery session, through SWD, with LaunchCore's LCRP code."""
    lcrp = True

    def setUp(self):
        super().setUp()
        sys.path.insert(0, str(LAUNCHCORE / "tools"))
        self.addCleanup(sys.path.remove, str(LAUNCHCORE / "tools"))
        import launchcore_flash
        original = launchcore_flash.Flasher
        self.addCleanup(setattr, launchcore_flash, "Flasher", original)
        flash_swd.install(launchcore_flash, "port=SWD")
        self.lf = launchcore_flash

    def start(self):
        thread = threading.Thread(target=self.board.board_run, daemon=True)
        thread.start()

        def stop():
            ctypes.c_int.in_dll(self.board, "g_stop").value = 1
            thread.join(5)
        self.addCleanup(stop)

    def value(self, name):
        return ctypes.c_int.in_dll(self.board, name).value

    def wait_for(self, condition):
        deadline = time.monotonic() + 5
        while not condition() and time.monotonic() < deadline:
            time.sleep(0.01)
        self.assertTrue(condition())

    def test_reset_catch_the_bootloader_and_install(self):
        self.start()
        self.wait_for(lambda: self.value("g_app_runs"))  # 300 ms without a host: the application runs
        log = []
        flasher = SimpleNamespace(o=SimpleNamespace(wait=10.0, manual_reset=False), caps=None,
                                  log=lambda kind, text: log.append(text))
        lcrp = self.lf.lcrp
        self.lf.Flasher._session(flasher, self.link)
        self.assertEqual(flasher.caps.slot_a_base, 0x90040000)
        self.assertEqual(self.value("g_boots"), 2)
        image = struct.pack("<I", 0x90040000) * 256 + os.urandom(200_000)  # the header names slot A
        lcrp.require_ok(lcrp.transact(self.link, lcrp.OP_BEGIN, len(image)), "BEGIN")
        started = time.monotonic()
        for at in range(0, len(image), 256):
            lcrp.require_ok(lcrp.transact(self.link, lcrp.OP_DATA, at, image[at:at + 256]), "DATA")
        self.assertLess(time.monotonic() - started, 60)
        lcrp.require_ok(lcrp.transact(self.link, lcrp.OP_FINISH), "FINISH")
        self.assertEqual(self.value("g_image_size"), len(image))
        self.assertEqual(bytes((ctypes.c_uint8 * len(image)).in_dll(self.board, "g_image")), image)
        self.wait_for(lambda: self.value("g_app_runs"))
        self.assertEqual(self.raw(), b"\xa5" * self.server.size)  # nothing written into the application's stack


class Commands(unittest.TestCase):
    def test_openocd_command(self):
        cmd = swd_link.openocd_command("/ocd", 5, "port=SWD mode=UR sn=0669FF")
        self.assertIn("adapter serial 0669FF", cmd)
        self.assertNotIn("adapter", " ".join(swd_link.openocd_command("/ocd", 5, "port=SWD")))

    def test_link_choice(self):
        args = lambda *a: build.make_parser().parse_args(["hwtest", "--leds", *a])
        with mock.patch.object(swd_link, "find_openocd", return_value="/ocd"):
            self.assertEqual(build.recovery_port(args()), "swd")
            self.assertEqual(build.recovery_port(args("--port", "/dev/x")), "/dev/x")
        with mock.patch.object(swd_link, "find_openocd", return_value=None), \
                self.assertRaisesRegex(build.FriendlyError, "OpenOCD not found"):
            build.recovery_port(args())

    def test_firmware_is_wired_up(self):
        port = (REPO_ROOT / "Bootloader" / "board_port.c").read_text()
        deinit = port[port.index("void launchcore_board_recovery_deinit"):]
        self.assertIn("swd_link_close();", deinit)  # before the application gets DTCM
        ram_test = (REPO_ROOT / "HwTest" / "Src" / "test_h7.c").read_text()
        self.assertIn("SWD_LINK_BASE - 0x20000000u", ram_test)  # the RAM test leaves the rings alone


if __name__ == "__main__":
    unittest.main()
