"""The host side of Bootloader/swd_link.h: text and bytes through the SWD pins,
for a probe without a serial port (ST-Link V2). OpenOCD keeps the probe open and
reads and writes the board's RAM while the CPU runs.

`SwdLink` has the part of pyserial's Serial that the recovery tool, the hardware
test monitor and the live view use. No other program can use the probe while it
is open, so `reset()` also goes through it."""

from __future__ import annotations

import os
import random
import re
import shlex
import shutil
import socket
import struct
import subprocess
import tempfile
import time
from typing import Callable, Optional

BASE = 0x2001E000  # SWD_LINK_BASE
UP_SIZE, DOWN_SIZE = 4096, 1024
UP_WR, UP_RD, DOWN_WR, DOWN_RD, HOST_BEAT, HEADER = 36, 40, 60, 64, 72, 80
ID = b"SEGGER RTT\0\0"
AIRCR, SYSRESETREQ = 0xE000ED0C, 0x05FA0004
BEAT_S = 0.3
LOST_AFTER_S = 20.0  # a stalled bus blocks SWD until the watchdog resets the board
PORT = "swd"  # the --port value that stands for this link
TARGET = "stm32h7x.cpu0"  # OpenOCD 0.12 has no read_memory without a target name


class SwdError(OSError):
    pass


def find_openocd(which: Callable[[str], Optional[str]] = shutil.which) -> Optional[str]:
    return os.environ.get("OPENOCD") or which("openocd")


def openocd_command(executable: str, tcl_port: int, connect: str = "") -> list[str]:
    """connect: the STM32_Programmer_CLI string; only its sn= matters here."""
    serial = next((part[3:] for part in shlex.split(connect) if part.lower().startswith("sn=")), None)
    select = ["-c", f"adapter serial {serial}"] if serial else []
    return [executable, "-f", "interface/stlink.cfg", *select, "-f", "target/stm32h7x.cfg",
            "-c", f"gdb_port disabled; telnet_port disabled; tcl_port {tcl_port}", "-c", "init"]


class Tcl:
    """OpenOCD's Tcl port: one command, one answer, each ended by 0x1A."""

    def __init__(self, port: int, timeout: float = 5.0):
        self.socket = socket.create_connection(("127.0.0.1", port), timeout)
        self.socket.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)

    def run(self, command: str) -> str:
        self.socket.sendall(f"list [catch {{{command}}} answer] $answer\x1a".encode())
        data = b""
        while not data.endswith(b"\x1a"):
            chunk = self.socket.recv(65536)
            if not chunk:
                raise ConnectionError("OpenOCD closed the connection")
            data += chunk
        code, _, answer = data[:-1].decode("ascii", "replace").strip().partition(" ")
        if code != "0":
            raise SwdError(answer.strip("{}") or "SWD access failed")
        return answer.strip("{}")

    def close(self) -> None:
        self.socket.close()


class OpenOcd:
    """Memory access through an OpenOCD process."""

    def __init__(self, executable: str, connect: str = ""):
        with socket.socket() as free:
            free.bind(("127.0.0.1", 0))
            port = free.getsockname()[1]
        self.log = tempfile.TemporaryFile()
        self.process = subprocess.Popen(openocd_command(executable, port, connect), stdin=subprocess.DEVNULL,
                                        stdout=self.log, stderr=self.log, start_new_session=True)
        self.tcl: Optional[Tcl] = None
        try:
            deadline = time.monotonic() + 15.0
            while self.tcl is None:
                if self.process.poll() is not None or time.monotonic() > deadline:
                    problem = self.errors()
                    raise SwdError("no ST-Link found; connect its USB" if "open failed" in problem else
                                   "OpenOCD found no board on SWD: " + problem)
                try:
                    self.tcl = Tcl(port)
                except OSError:
                    time.sleep(0.05)
        except BaseException:
            self.close()
            raise

    def errors(self) -> str:
        self.log.seek(0)
        lines = self.log.read().decode("utf-8", "replace").splitlines()
        found = [line for line in lines if re.match(r"Error|.*(not found|failed)", line)]
        return "; ".join(found[-3:]) or (lines[-1] if lines else "no output")

    def read(self, address: int, size: int) -> bytes:
        first = address & ~3
        count = (address + size - first + 3) // 4
        words = [int(word, 0) for word in self.tcl.run(f"{TARGET} read_memory 0x{first:08X} 32 {count}").split()]
        if len(words) != count:
            raise SwdError(f"short read at 0x{address:08X}")
        return struct.pack(f"<{count}I", *words)[address - first:][:size]

    def write(self, address: int, data: bytes) -> None:
        if address % 4 or len(data) % 4:
            width, values = 8, data
        else:
            width, values = 32, struct.unpack(f"<{len(data) // 4}I", data)
        self.tcl.run(f"{TARGET} write_memory 0x{address:08X} {width} {{{' '.join(map(hex, values))}}}")

    def running(self) -> bool:
        return self.process.poll() is None

    def close(self) -> None:
        if self.tcl is not None:
            self.tcl.close()
        if self.process.poll() is None:
            self.process.terminate()
            try:
                self.process.wait(5)
            except subprocess.TimeoutExpired:
                self.process.kill()
                self.process.wait()
        self.log.close()


class SwdLink:
    port = "SWD"
    in_waiting = UP_SIZE  # read() returns what there is, up to the size asked for
    silence_help = "Nothing from the board: check power on J13 and the SWD wires (P6: 2 SWDIO, 3 SWCLK; P5: 3 GND)."

    def __init__(self, memory, timeout: float = 0.01, write_timeout: float = 3.0,
                 clock: Callable[[], float] = time.monotonic, sleep: Callable[[float], None] = time.sleep):
        self.memory, self.timeout, self.write_timeout = memory, timeout, write_timeout
        self.clock, self.sleep = clock, sleep
        self.buffer = b""
        self.beat = random.getrandbits(32)  # not the last host's, so the board notices at once
        self.beat_at = -1e9
        self.answered_at = clock()

    def __enter__(self) -> "SwdLink":
        return self

    def __exit__(self, *_) -> None:
        self.close()

    def close(self) -> None:
        self.memory.close()

    def _try(self, action: Callable, *args):
        """None when the probe got no answer: normal while the board resets."""
        try:
            result = action(*args)
        except (SwdError, ConnectionError, TimeoutError) as error:
            if not self.memory.running():
                raise SwdError(f"OpenOCD stopped: {self.memory.errors()}") from error
            if self.clock() - self.answered_at > LOST_AFTER_S:
                raise SwdError(f"the SWD connection to the board was lost ({error}); check power and wires") from error
            self.sleep(0.02)
            return None
        self.answered_at = self.clock()
        return b"" if result is None else result

    def _rings(self) -> Optional[tuple[int, int, int, int]]:
        """(up wr, up rd, down wr, down rd), or None while the firmware has not
        set the rings up. Nothing is ever written to RAM that is not ours."""
        header = self._try(self.memory.read, BASE, HEADER)
        if not header or header[:len(ID)] != ID:
            return None
        _, _, _, up, up_size, up_wr, up_rd, _, _, down, down_size, down_wr, down_rd, _ = \
            struct.unpack_from("<14I", header, 16)
        if (up, up_size, down, down_size) != (BASE + HEADER, UP_SIZE, BASE + HEADER + UP_SIZE, DOWN_SIZE) or \
                max(up_wr, up_rd) >= UP_SIZE or max(down_wr, down_rd) >= DOWN_SIZE:
            return None
        if self.clock() - self.beat_at > BEAT_S:
            self.beat = (self.beat + 1) & 0xFFFFFFFF
            if self._try(self.memory.write, BASE + HOST_BEAT, struct.pack("<I", self.beat)) is not None:
                self.beat_at = self.clock()
        return up_wr, up_rd, down_wr, down_rd

    def _poll(self) -> None:
        rings = self._rings()
        if rings is None:
            return
        wr, rd, _, _ = rings
        new = b""
        for start, end in ((rd, wr),) if wr >= rd else ((rd, UP_SIZE), (0, wr)):
            if end > start:
                part = self._try(self.memory.read, BASE + HEADER + start, end - start)
                if not part:
                    return
                new += part
        if new and self._try(self.memory.write, BASE + UP_RD, struct.pack("<I", wr)) is not None:
            self.buffer += new

    def read(self, size: int = 1) -> bytes:
        deadline = self.clock() + self.timeout
        while not self.buffer:
            self._poll()
            if self.buffer or self.clock() >= deadline:
                break
            self.sleep(0.002)
        data, self.buffer = self.buffer[:size], self.buffer[size:]
        return data

    def write(self, data: bytes) -> int:
        """Like a serial port, bytes are lost when no firmware listens."""
        left, deadline = bytes(data), self.clock() + self.write_timeout
        while left:
            rings = self._rings()
            if rings is None:
                return len(data)
            _, _, wr, rd = rings
            count = min((rd + DOWN_SIZE - 1 - wr) % DOWN_SIZE, DOWN_SIZE - wr, len(left))
            if count:
                at = BASE + HEADER + UP_SIZE + wr
                if self._try(self.memory.write, at, left[:count]) is None or \
                        self._try(self.memory.write, BASE + DOWN_WR, struct.pack("<I", (wr + count) % DOWN_SIZE)) is None:
                    continue
                left = left[count:]
            elif self.clock() > deadline:
                raise TimeoutError("the board does not read the SWD link")
            else:
                self.sleep(0.002)
        return len(data)

    def reset_input_buffer(self) -> None:
        self._poll()
        self.buffer = b""

    def reset(self) -> None:
        """System reset. The rings are closed first, so nothing of the old run is read as new."""
        if self._rings() is not None:
            self._try(self.memory.write, BASE, bytes(4))
        self.buffer = b""
        try:
            self.memory.write(AIRCR, struct.pack("<I", SYSRESETREQ))
        except (SwdError, ConnectionError, TimeoutError):
            pass  # the reset may cut off its own answer; a dead link shows in the next reads


def open_link(connect: str = "", timeout: float = 0.01) -> SwdLink:
    executable = find_openocd()
    if executable is None:
        raise SwdError("OpenOCD not found: brew install open-ocd (or apt install openocd), or set $OPENOCD")
    return SwdLink(OpenOcd(executable, connect), timeout)
