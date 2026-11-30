#!/usr/bin/env python3
"""LaunchCore recovery ("LCRP") client for the H7 Prototype bootloader.

The bootloader listens on USART2 (115200 8N1), which is wired to the ST-Link
V3 virtual COM port. See docs/protocol.md section 5.

Frame (little endian):
    u32 magic 0x5052434C, u8 version 1, u8 opcode, u16 length, u32 offset,
    u32 crc32, then `length` payload bytes.
The CRC32 covers the first 12 header bytes, then the payload. Responses use
`opcode | 0x80`, carry the status in `offset` and an 8-byte payload
{u32 expected_offset, u32 slot_a_size}.

H7 rules: recovery always installs a slot-A-linked image (header
slot_base_addr 0x90040000); DATA offsets and lengths are multiples of 16
except the final chunk; at most 256 payload bytes per frame.

Usage:
    launchcore_recover.py /dev/cu.usbmodemXXXX build/Debug/H7-Prototype.slotA.launchcore.img \
        --wait-for-bootloader 30
    launchcore_recover.py /dev/cu.usbmodemXXXX --info
"""

from __future__ import annotations

import argparse
import binascii
import hashlib
import shlex
import struct
import subprocess
import sys
import time
import zlib
from dataclasses import dataclass
from pathlib import Path
from typing import Callable, Optional

MAGIC = 0x5052434C
MAGIC_BYTES = struct.pack("<I", MAGIC)
VERSION = 1
RESPONSE = 0x80
OP_INFO, OP_BEGIN, OP_DATA, OP_FINISH, OP_ABORT, OP_RESET = range(1, 7)
OP_NAMES = {OP_INFO: "INFO", OP_BEGIN: "BEGIN", OP_DATA: "DATA", OP_FINISH: "FINISH",
            OP_ABORT: "ABORT", OP_RESET: "RESET"}
HEADER = struct.Struct("<IBBHII")
RESPONSE_PAYLOAD = struct.Struct("<II")
MAX_CHUNK = 256
CHUNK_ALIGNMENT = 16
DEFAULT_CHUNK = 256
SLOT_A_BASE = 0x90040000

STATUS_NAMES = {
    0: "ok",
    1: "unknown command",
    2: "bad argument",
    3: "storage error",
    4: "bad state / offset",
    5: "bad image",
    6: "no space",
}

# Per-operation response timeouts (seconds). BEGIN may erase HyperFlash
# sectors and FINISH validates CRC32 + SHA-256 over the whole image.
TIMEOUTS = {OP_INFO: 1.0, OP_BEGIN: 120.0, OP_DATA: 15.0, OP_FINISH: 60.0,
            OP_ABORT: 30.0, OP_RESET: 2.0}

# launchcore_image_header_t (bootloader/include/launchcore/image.h)
IMAGE_MAGIC = 0x4C43494D
IMAGE_HEADER = struct.Struct("<IHHII32sIIIIIIIIIIII64sI")
IMAGE_FIELDS = (
    "magic", "header_version", "header_size", "image_size", "image_crc32", "image_sha256",
    "version_major", "version_minor", "version_patch", "version_build", "image_flags",
    "slot_base_addr", "vector_table_addr", "load_addr", "entry_addr", "min_bootloader_version",
    "reserved0", "reserved1", "signature", "header_crc32",
)


class RecoveryError(RuntimeError):
    """A protocol, transport or image error the user should see verbatim."""


class StatusError(RecoveryError):
    def __init__(self, operation: str, status: int, expected_offset: int):
        self.operation = operation
        self.status = status
        self.expected_offset = expected_offset
        name = STATUS_NAMES.get(status, "unknown status")
        super().__init__(f"{operation} failed: status {status} ({name}), "
                         f"board expects offset {expected_offset}")


# ---------------------------------------------------------------------------
# Image header
# ---------------------------------------------------------------------------

@dataclass(frozen=True)
class ImageHeader:
    fields: dict

    def __getattr__(self, name):
        try:
            return self.fields[name]
        except KeyError as error:
            raise AttributeError(name) from error

    @property
    def version(self) -> str:
        return f"{self.version_major}.{self.version_minor}.{self.version_patch}"


def parse_image_header(image: bytes, verify_payload: bool = True) -> ImageHeader:
    """Parse and validate a packaged LaunchCore image (header + payload)."""
    if len(image) < IMAGE_HEADER.size:
        raise RecoveryError(f"image is {len(image)} bytes; too short for a LaunchCore header")
    header = ImageHeader(dict(zip(IMAGE_FIELDS, IMAGE_HEADER.unpack_from(image))))
    if header.magic != IMAGE_MAGIC:
        raise RecoveryError(f"not a LaunchCore image (magic 0x{header.magic:08X})")
    if zlib.crc32(image[:IMAGE_HEADER.size - 4]) & 0xFFFFFFFF != header.header_crc32:
        raise RecoveryError("LaunchCore image header CRC mismatch")
    if header.header_size < IMAGE_HEADER.size or header.header_size + header.image_size != len(image):
        raise RecoveryError(
            f"image length {len(image)} != header_size {header.header_size} + "
            f"image_size {header.image_size}")
    if verify_payload:
        payload = image[header.header_size:]
        if zlib.crc32(payload) & 0xFFFFFFFF != header.image_crc32:
            raise RecoveryError("LaunchCore image payload CRC32 mismatch")
        if hashlib.sha256(payload).digest() != header.image_sha256:
            raise RecoveryError("LaunchCore image payload SHA-256 mismatch")
    return header


def require_slot_a(image: bytes, slot_base: int = SLOT_A_BASE) -> ImageHeader:
    header = parse_image_header(image)
    if header.slot_base_addr != slot_base:
        raise RecoveryError(
            f"image is linked for slot base 0x{header.slot_base_addr:08X}; recovery only installs "
            f"slot-A images (0x{slot_base:08X}). Use H7-Prototype.slotA.launchcore.img.")
    return header


# ---------------------------------------------------------------------------
# Framing
# ---------------------------------------------------------------------------

def frame_crc(prefix12: bytes, payload: bytes) -> int:
    return binascii.crc32(payload, binascii.crc32(prefix12)) & 0xFFFFFFFF


def encode_frame(opcode: int, offset: int = 0, payload: bytes = b"") -> bytes:
    if len(payload) > 0xFFFF:
        raise ValueError("payload too large")
    prefix = struct.pack("<IBBHI", MAGIC, VERSION, opcode, len(payload), offset & 0xFFFFFFFF)
    return prefix + struct.pack("<I", frame_crc(prefix, payload)) + payload


def decode_frame(data: bytes) -> tuple[int, int, bytes]:
    """Decode one complete frame. Returns (opcode, offset, payload)."""
    if len(data) < HEADER.size:
        raise RecoveryError("frame shorter than its header")
    magic, version, opcode, length, offset, checksum = HEADER.unpack_from(data)
    if magic != MAGIC:
        raise RecoveryError(f"bad frame magic 0x{magic:08X}")
    if version != VERSION:
        raise RecoveryError(f"unsupported LCRP version {version}")
    if len(data) != HEADER.size + length:
        raise RecoveryError(f"frame length mismatch ({len(data)} bytes, header says {length})")
    payload = bytes(data[HEADER.size:])
    if frame_crc(bytes(data[:12]), payload) != checksum:
        raise RecoveryError("frame CRC mismatch")
    return opcode, offset, payload


def _read_exact(port, length: int, deadline: float) -> bytes:
    data = bytearray()
    while len(data) < length:
        if time.monotonic() > deadline:
            raise TimeoutError("timed out waiting for the LaunchCore recovery response")
        chunk = port.read(length - len(data))
        if chunk:
            data.extend(chunk)
    return bytes(data)


def read_frame(port, timeout: float) -> tuple[int, int, bytes]:
    """Read one frame, skipping any noise before the magic (e.g. app log output)."""
    deadline = time.monotonic() + timeout
    window = b""
    while window != MAGIC_BYTES:
        window = (window + _read_exact(port, 1, deadline))[-4:]
    rest = _read_exact(port, HEADER.size - 4, deadline)
    length = struct.unpack_from("<H", rest, 2)[0]
    if length > MAX_CHUNK:
        raise RecoveryError(f"response claims an implausible {length}-byte payload")
    payload = _read_exact(port, length, deadline)
    return decode_frame(MAGIC_BYTES + rest + payload)


@dataclass(frozen=True)
class Response:
    status: int
    expected_offset: int
    slot_size: int


def transact(port, opcode: int, offset: int = 0, payload: bytes = b"",
             timeout: Optional[float] = None) -> Response:
    """Send one request and wait for its matching response.

    Stale responses to other opcodes (e.g. queued INFO answers from the
    wait-for-bootloader loop) are skipped.
    """
    timeout = TIMEOUTS.get(opcode, 5.0) if timeout is None else timeout
    port.write(encode_frame(opcode, offset, payload))
    deadline = time.monotonic() + timeout
    while True:
        remaining = deadline - time.monotonic()
        if remaining <= 0:
            raise TimeoutError(f"timed out waiting for the {OP_NAMES.get(opcode, opcode)} response")
        try:
            response_opcode, status, body = read_frame(port, remaining)
        except RecoveryError:
            continue  # corrupted / partial frame or line noise: keep scanning
        if response_opcode != (opcode | RESPONSE):
            continue
        if len(body) != RESPONSE_PAYLOAD.size:
            raise RecoveryError(f"{OP_NAMES.get(opcode)} response payload is {len(body)} bytes")
        expected_offset, slot_size = RESPONSE_PAYLOAD.unpack(body)
        return Response(status, expected_offset, slot_size)


def require_ok(response: Response, operation: str) -> Response:
    if response.status != 0:
        raise StatusError(operation, response.status, response.expected_offset)
    return response


# ---------------------------------------------------------------------------
# High level operations
# ---------------------------------------------------------------------------

def _drain(port) -> None:
    reset = getattr(port, "reset_input_buffer", None)
    if reset is not None:
        reset()


def wait_for_bootloader(port, seconds: float, interval: float = 0.02,
                        ready: Optional[Callable[[], bool]] = None,
                        log: Callable[[str], None] = lambda message: None) -> Response:
    """Send INFO repeatedly for up to `seconds` until the bootloader answers.

    The bootloader only listens for ~300 ms after reset unless it is already in
    recovery; a valid INFO in that window keeps it in recovery. When `ready`
    is given (e.g. "the reset command has finished"), keep polling and only
    return an answer received after ready() first returned True, so an answer
    from before a pending reset is not trusted.
    """
    deadline = time.monotonic() + seconds
    attempts = 0
    while time.monotonic() < deadline:
        is_ready = ready() if ready is not None else True
        attempts += 1
        try:
            response = transact(port, OP_INFO, timeout=max(interval, 0.005))
        except (TimeoutError, RecoveryError):
            if attempts % 50 == 0:
                log(f"waiting for the bootloader ({deadline - time.monotonic():.0f} s left)...")
            continue
        if response.status == 0 and is_ready:
            time.sleep(0.05)
            _drain(port)  # discard answers to queued INFO frames
            return response
    raise TimeoutError(
        f"bootloader did not answer INFO within {seconds:g} s. Reset the board (or erase the "
        "LaunchCore metadata so it stays in recovery) and check the VCP port/wiring.")


def upload(port, image: bytes, chunk_size: int = DEFAULT_CHUNK,
           progress: Optional[Callable[[int, int], None]] = None,
           info: Optional[Response] = None, slot_base: int = SLOT_A_BASE) -> None:
    """Stream a slot-A image: INFO, BEGIN, DATA..., FINISH. Aborts on failure."""
    if chunk_size <= 0 or chunk_size > MAX_CHUNK or chunk_size % CHUNK_ALIGNMENT:
        raise ValueError(f"chunk size must be a multiple of {CHUNK_ALIGNMENT} up to {MAX_CHUNK}")
    require_slot_a(image, slot_base)
    if info is None:
        info = require_ok(transact(port, OP_INFO), "INFO")
    if len(image) > info.slot_size:
        raise RecoveryError(f"image is {len(image)} bytes; recovery slot holds {info.slot_size}")
    require_ok(transact(port, OP_BEGIN, len(image)), "BEGIN")
    try:
        for offset in range(0, len(image), chunk_size):
            chunk = image[offset:offset + chunk_size]
            response = require_ok(transact(port, OP_DATA, offset, chunk), "DATA")
            if response.expected_offset != offset + len(chunk):
                raise RecoveryError(
                    f"board acknowledged offset {response.expected_offset}, "
                    f"expected {offset + len(chunk)}")
            if progress is not None:
                progress(response.expected_offset, len(image))
        require_ok(transact(port, OP_FINISH), "FINISH")
    except BaseException:
        try:
            transact(port, OP_ABORT, timeout=2.0)
        except Exception:
            pass
        raise


def make_progress_printer() -> Callable[[int, int], None]:
    started = time.monotonic()

    def show(done: int, total: int) -> None:
        print_progress(done, total, started)
    return show


def print_progress(done: int, total: int, started: float) -> None:
    elapsed = max(time.monotonic() - started, 1e-6)
    pct = 100.0 * done / total if total else 100.0
    rate = done / elapsed / 1024
    bar = "#" * int(pct / 4)
    print(f"\r  [{bar:<25}] {pct:5.1f}%  {done}/{total} bytes  {rate:5.1f} KiB/s",
          end="" if done < total else "\n", flush=True)


# ---------------------------------------------------------------------------
# CLI
# ---------------------------------------------------------------------------

def make_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        description="Install a slot-A LaunchCore image through the H7 bootloader recovery "
                    "protocol (USART2 / ST-Link VCP).")
    parser.add_argument("device", help="serial device of the ST-Link VCP (e.g. /dev/cu.usbmodem1103)")
    parser.add_argument("image", nargs="?", type=Path,
                        help="H7-Prototype.slotA.launchcore.img to install")
    parser.add_argument("--baud", type=int, default=115200)
    parser.add_argument("--chunk-size", type=int, default=DEFAULT_CHUNK,
                        help=f"DATA payload size (multiple of {CHUNK_ALIGNMENT}, max {MAX_CHUNK})")
    parser.add_argument("--wait-for-bootloader", type=float, default=0.0, metavar="SECONDS",
                        help="poll INFO for up to SECONDS (catches the ~300 ms post-reset window)")
    parser.add_argument("--reset-command", default=None,
                        help="command run after the port is open and polling has started "
                             "(e.g. an STM32_Programmer_CLI reset); with --wait-for-bootloader")
    parser.add_argument("--info", action="store_true", help="only query INFO and print it")
    parser.add_argument("--abort", action="store_true", help="send ABORT and exit")
    parser.add_argument("--reset", action="store_true",
                        help="send RESET after the operation (no-op after a successful install, "
                             "which resets by itself)")
    return parser


def main(argv: Optional[list[str]] = None) -> int:
    args = make_parser().parse_args(argv)
    if not (args.info or args.abort or args.reset) and args.image is None:
        print("error: an image is required unless --info/--abort/--reset is given", file=sys.stderr)
        return 2
    image = b""
    if args.image is not None:
        try:
            image = args.image.read_bytes()
            header = require_slot_a(image)
        except (OSError, RecoveryError) as error:
            print(f"refusing image: {error}", file=sys.stderr)
            return 2
        print(f"image {args.image.name}: {len(image)} bytes, version {header.version}, "
              f"slot base 0x{header.slot_base_addr:08X}")
    try:
        import serial  # type: ignore
    except ImportError:
        print("pyserial is required: python3 -m pip install pyserial", file=sys.stderr)
        return 2

    reset_proc: Optional[subprocess.Popen] = None
    try:
        with serial.Serial(args.device, args.baud, timeout=0.01, write_timeout=3) as port:
            _drain(port)
            info = None
            if args.wait_for_bootloader > 0:
                ready = None
                if args.reset_command:
                    print(f"resetting target: {args.reset_command}")
                    reset_proc = subprocess.Popen(shlex.split(args.reset_command),
                                                  stdout=subprocess.DEVNULL,
                                                  stderr=subprocess.DEVNULL)
                    ready = lambda: reset_proc.poll() is not None  # noqa: E731
                else:
                    print(f"waiting up to {args.wait_for_bootloader:g} s for the bootloader "
                          "(press the board's reset button if it is running the app)...")
                info = require_ok(wait_for_bootloader(port, args.wait_for_bootloader,
                                                      ready=ready, log=print), "INFO")
                if reset_proc is not None and reset_proc.returncode:
                    print(f"warning: reset command exited {reset_proc.returncode}", file=sys.stderr)
            if args.abort:
                response = transact(port, OP_ABORT)
                print(f"ABORT status {response.status} ({STATUS_NAMES.get(response.status, '?')})")
            if args.info:
                info = info or require_ok(transact(port, OP_INFO), "INFO")
                print(f"bootloader recovery ready: expected_offset={info.expected_offset} "
                      f"slot_a_size=0x{info.slot_size:X}")
            if image:
                print(f"uploading {len(image)} bytes...")
                upload(port, image, args.chunk_size, make_progress_printer(), info)
                print("image validated (CRC32 + SHA-256); board is rebooting into slot A")
            if args.reset and not image:
                require_ok(transact(port, OP_RESET), "RESET")
                print("board reset")
    except (OSError, RecoveryError, TimeoutError, ValueError) as error:
        print(f"\nrecovery failed: {error}", file=sys.stderr)
        return 1
    finally:
        if reset_proc is not None and reset_proc.poll() is None:
            reset_proc.wait(timeout=30)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
