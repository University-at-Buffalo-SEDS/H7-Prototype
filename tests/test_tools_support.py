"""Shared helpers for the tools tests (no test cases here).

- locate the LaunchCore tools (build/*/_deps/sedslaunchcore-src, else the
  sibling SEDSLauchCore checkout),
- build synthetic slot images with LaunchCore's mkimage.py,
- FakeBootloader: an in-memory serial device implementing the bootloader side
  of the LCRP recovery protocol with the H7 rules.
"""

from __future__ import annotations

import binascii
import importlib.util
import struct
import subprocess
import sys
import zlib
from pathlib import Path
from typing import Optional

REPO_ROOT = Path(__file__).resolve().parent.parent
TOOLS_DIR = REPO_ROOT / "tools"
if str(TOOLS_DIR) not in sys.path:
    sys.path.insert(0, str(TOOLS_DIR))

SLOT_A = 0x90040000
SLOT_B = 0x91040000
HEADER_BYTES = 0x400


def find_launchcore() -> Optional[Path]:
    candidates = sorted(REPO_ROOT.glob("build/*/_deps/sedslaunchcore-src"))
    candidates.append(REPO_ROOT.parent / "SEDSLauchCore")
    for candidate in candidates:
        if (candidate / "tools" / "mkimage.py").is_file() and (candidate / "tools" / "mkbundle.py").is_file():
            return candidate
    return None


LAUNCHCORE = find_launchcore()


def payload_bytes(size: int, seed: int = 1) -> bytes:
    # Plausible vector table start (SP in AXI SRAM, thumb reset handler) + filler.
    head = struct.pack("<II", 0x24050000, SLOT_A + HEADER_BYTES + 0x199)
    body = bytes((i * 31 + seed) & 0xFF for i in range(max(size - 8, 0)))
    return (head + body)[:size]


def make_image(tmp: Path, slot_base: int, version: str = "1.2.3", payload_size: int = 3000,
               name: Optional[str] = None) -> Path:
    if LAUNCHCORE is None:
        raise RuntimeError("LaunchCore tools not found")
    raw = tmp / f"{name or hex(slot_base)}.bin"
    raw.write_bytes(payload_bytes(payload_size, seed=slot_base >> 24))
    out = tmp / f"{name or hex(slot_base)}.launchcore.img"
    subprocess.run([sys.executable, str(LAUNCHCORE / "tools" / "mkimage.py"),
                    "--input", str(raw), "--output", str(out),
                    "--slot-base", hex(slot_base), "--vector-table", hex(slot_base + HEADER_BYTES),
                    "--header-size", hex(HEADER_BYTES), "--version", version, "--xip",
                    "--min-bootloader-version", "2"], check=True)
    return out


def load_build_module():
    spec = importlib.util.spec_from_file_location("h7_build_py", REPO_ROOT / "build.py")
    module = importlib.util.module_from_spec(spec)
    sys.modules[spec.name] = module
    spec.loader.exec_module(module)
    return module


# ---------------------------------------------------------------------------
# Fake bootloader
# ---------------------------------------------------------------------------

MAGIC = 0x5052434C
OK, ERR_COMMAND, ERR_ARG, ERR_STORAGE, ERR_BAD_STATE, ERR_BAD_IMAGE, ERR_NO_SPACE = range(7)


class FakeBootloader:
    """Serial-like object (write/read/reset_input_buffer) speaking LCRP."""

    def __init__(self, slot_size: int = 0x01000000, ignore_infos: int = 0,
                 noise: bytes = b"", silent: bool = False):
        self.slot_size = slot_size
        self.ignore_infos = ignore_infos  # INFO frames dropped before "reset"
        self.noise = noise                # junk emitted before each response
        self.silent = silent
        self.timeout = 0.01
        self.rx = bytearray()
        self.tx = bytearray()
        self.install_active = False
        self.declared = 0
        self.expected = 0
        self.flash = bytearray()
        self.installed: Optional[bytes] = None
        self.reset_count = 0
        self.frames: list[tuple[int, int, int]] = []  # (opcode, offset, length)
        self.data_lengths: list[int] = []

    # serial API
    def write(self, data: bytes) -> int:
        self.rx.extend(data)
        self._process()
        return len(data)

    def read(self, n: int = 1) -> bytes:
        out = bytes(self.tx[:n])
        del self.tx[:n]
        return out

    def reset_input_buffer(self) -> None:
        self.tx.clear()

    # bootloader side
    def _respond(self, opcode: int, status: int) -> None:
        payload = struct.pack("<II", self.expected, self.slot_size)
        prefix = struct.pack("<IBBHI", MAGIC, 1, opcode | 0x80, len(payload), status)
        crc = binascii.crc32(payload, binascii.crc32(prefix)) & 0xFFFFFFFF
        self.tx.extend(self.noise + prefix + struct.pack("<I", crc) + payload)

    def _process(self) -> None:
        while True:
            start = self.rx.find(struct.pack("<I", MAGIC))
            if start < 0:
                del self.rx[:-3]
                return
            del self.rx[:start]
            if len(self.rx) < 16:
                return
            _, version, opcode, length, offset, crc = struct.unpack_from("<IBBHII", self.rx)
            if length > 256:
                del self.rx[:4]
                continue
            if len(self.rx) < 16 + length:
                return
            payload = bytes(self.rx[16:16 + length])
            prefix = bytes(self.rx[:12])
            del self.rx[:16 + length]
            if version != 1 or binascii.crc32(payload, binascii.crc32(prefix)) & 0xFFFFFFFF != crc:
                continue
            self.frames.append((opcode, offset, length))
            self._handle(opcode, offset, payload)

    def _handle(self, opcode: int, offset: int, payload: bytes) -> None:
        if self.silent:
            return
        if opcode == 1 and self.ignore_infos > 0:
            self.ignore_infos -= 1
            return
        status = ERR_COMMAND
        if opcode == 1:
            status = OK if not payload else ERR_ARG
        elif opcode == 2:
            if payload:
                status = ERR_ARG
            elif offset == 0 or offset > self.slot_size:
                status = ERR_NO_SPACE
            else:
                status, self.install_active, self.declared, self.expected = OK, True, offset, 0
                self.flash = bytearray()
        elif opcode == 3:
            n = len(payload)
            final = offset + n == self.declared
            if (not self.install_active or offset != self.expected or n == 0 or n > 256 or
                    offset % 16 or offset + n > self.declared or (not final and n % 16)):
                status = ERR_BAD_STATE
            else:
                self.data_lengths.append(n)
                self.flash.extend(payload)
                self.expected += n
                status = OK
        elif opcode == 4:
            if not self.install_active or self.expected != self.declared:
                status = ERR_BAD_STATE
            else:
                status = OK if self._valid_slot_a(bytes(self.flash)) else ERR_BAD_IMAGE
                if status == OK:
                    self.installed = bytes(self.flash)
                    self.install_active = False
                    self.reset_count += 1
        elif opcode == 5:
            status = OK if self.install_active and not payload else ERR_BAD_STATE
            self.install_active = False
        elif opcode == 6:
            status = OK
            self.reset_count += 1
        self._respond(opcode, status)

    @staticmethod
    def _valid_slot_a(image: bytes) -> bool:
        fields = struct.unpack_from("<IHHII32sIIIIIIIIIIII64sI", image)
        header_size, size, crc, slot = fields[2], fields[3], fields[4], fields[11]
        return slot == SLOT_A and zlib.crc32(image[header_size:header_size + size]) & 0xFFFFFFFF == crc
