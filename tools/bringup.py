"""Bring-up helpers (docs/bringup.md): where the checklist's values live in the
ELFs, and decoders for memory read back with STM32_Programmer_CLI.

Pure functions; build.py runs arm-none-eabi-nm and prints. Nothing here talks
to a device. Reads are meant to be done by a person at the bench with
`STM32_Programmer_CLI -c port=SWD mode=HOTPLUG -r32 <addr> <bytes>` (HOTPLUG
attaches without resetting or halting the core).
"""

from __future__ import annotations

import re
import struct
import zlib
from dataclasses import dataclass
from typing import Optional

BOOT_INFO_ADDR = 0x20000000
BOOT_INFO_SIZE = 96
BOOT_INFO_MAGIC = 0x4942434C
H7_HYPERBUS_TAG = 0x42483748

# (image, symbol, what to expect) -- the checklist's debugger reads.
BRINGUP_SYMBOLS = (
    ("bootloader", "g_h7_clock_status", "u32: 0 = OK, 1 = PLL/HSE failed (still on HSI), 2 = bus clock switch failed"),
    ("bootloader", "g_h7_mx_init_errors", "u32: 0 = MX_OCTOSPI1/2_Init both succeeded"),
    ("bootloader", "SystemCoreClock", "u32: 520000000 (0x1EFE9200)"),
    ("bootloader", "g_hb_flash", "hb_flash_info_t: probed=1, id={0x0034,0x006A,0x001A} (decode hbflash)"),
    ("bootloader", "g_hb_ram", "hb_ram_info_t: ok=1, cr0=0x8F1F (decode hbram)"),
    ("app", "SystemCoreClock", "u32: 520000000 (0x1EFE9200)"),
    ("app", "s_hyperflash_ok", "u8: 1 = boot-info said HyperFlash OK and the XIP writer armed"),
    ("app", "s_boot_confirmed", "u8: 1 once the image confirmed itself (boot_confirm.h)"),
    ("app", "s_stats", "launchcore_xip_writer_stats_t (decode xipstats)"),
    ("app", "g_telemetry_heartbeat", "u32: keeps increasing while the telemetry thread runs"),
)


class DecodeError(ValueError):
    pass


@dataclass(frozen=True)
class Symbol:
    name: str
    address: int
    size: int
    kind: str


def parse_nm(text: str) -> dict[str, list[Symbol]]:
    """`arm-none-eabi-nm -S` output -> name -> symbols (statics may repeat)."""
    found: dict[str, list[Symbol]] = {}
    for line in text.splitlines():
        parts = line.split()
        if len(parts) == 4 and re.fullmatch(r"[0-9A-Fa-f]{8}", parts[0]) and re.fullmatch(r"[0-9A-Fa-f]+", parts[1]):
            sym = Symbol(parts[3], int(parts[0], 16), int(parts[1], 16), parts[2])
            found.setdefault(sym.name, []).append(sym)
    return found


def aligned_span(address: int, size: int) -> tuple[int, int, int]:
    """-r32 reads whole words: (start, length, byte offset of the variable in the first word)."""
    start = address & ~3
    end = (address + max(size, 1) + 3) & ~3
    return start, end - start, address - start


def hotplug_read(cli: str, address: int, size: int) -> list[str]:
    start, length, _ = aligned_span(address, size)
    return [cli, "-c", "port=SWD", "mode=HOTPLUG", "-r32", f"0x{start:08X}", f"0x{length:X}"]


def parse_r32_bytes(text: str) -> bytes:
    """Little-endian bytes from `-r32` output (`0xADDR : WORD WORD ...` lines, in order)."""
    clean = re.sub(r"\x1b\[[0-9;]*m", "", text)
    words = []
    for match in re.finditer(r"(?m)^\s*0x[0-9A-Fa-f]{8}\s*:\s*((?:[0-9A-Fa-f]{8}\s*)+)$", clean):
        words += [int(w, 16) for w in match.group(1).split()]
    if not words:
        raise DecodeError("no `0xADDRESS : WORD ...` lines found")
    return struct.pack(f"<{len(words)}I", *words)


def load_dump(data: bytes) -> bytes:
    """A dump is either raw bytes (-u/--upload output) or -r32 text."""
    try:
        text = data.decode("ascii")
    except UnicodeDecodeError:
        return data
    if re.search(r"(?m)^\s*(?:\x1b\[[0-9;]*m)?0x[0-9A-Fa-f]{8}\s*:", text):
        return parse_r32_bytes(text)
    return data


def decode_boot_info(data: bytes) -> dict:
    if len(data) < BOOT_INFO_SIZE:
        raise DecodeError(f"boot-info needs {BOOT_INFO_SIZE} bytes, got {len(data)}")
    (magic, vmaj, vmin, size, crc, bl_version, reset_reason, slot, flags, attempts, max_attempts,
     image_version, slot_base, vector, ext_flags, tag) = struct.unpack_from("<IBBHIIIBBBBIIIII", data)
    out = {"magic_ok": magic == BOOT_INFO_MAGIC, "version": f"{vmaj}.{vmin}", "size": size,
           "bootloader_version": bl_version, "reset_reason": reset_reason,
           "booted_slot": {0: "A", 1: "B"}.get(slot, f"? ({slot})"),
           "trial": bool(flags & 1), "confirmed": bool(flags & 2), "xip": bool(flags & 4),
           "boot_attempts": attempts, "max_boot_attempts": max_attempts,
           "image_version": f"{image_version >> 24}.{(image_version >> 16) & 0xFF}.{(image_version >> 8) & 0xFF}",
           "slot_base": f"0x{slot_base:08X}", "vector_table": f"0x{vector:08X}",
           "hyperram_ok": bool(ext_flags & 1), "hyperflash_ok": bool(ext_flags & 2),
           "board_tag_ok": tag == H7_HYPERBUS_TAG}
    if 12 <= size <= len(data):
        body = bytearray(data[:size])
        body[8:12] = b"\0\0\0\0"
        out["crc_ok"] = zlib.crc32(bytes(body)) & 0xFFFFFFFF == crc
    else:
        out["crc_ok"] = False
    return out


def decode_xip_stats(data: bytes) -> dict:
    if len(data) < 20:
        raise DecodeError(f"launchcore_xip_writer_stats_t needs 20 bytes, got {len(data)}")
    names = ("sectors_erased", "erase_slices_max", "erase_timeouts", "pages_programmed", "program_errors")
    return dict(zip(names, struct.unpack_from("<5I", data)))


def decode_hb_flash(data: bytes) -> dict:
    if len(data) < 16:
        raise DecodeError(f"hb_flash_info_t needs at least 16 bytes, got {len(data)}")
    probed, cmd_lo, read_lo, variable, i0, i1, i2, hlcr = struct.unpack_from("<BBBBHHHxxI", data)
    return {"probed": probed, "cmd_lo_index": cmd_lo, "read_lo_index": read_lo, "variable_latency": variable,
            "id": f"{{0x{i0:04X}, 0x{i1:04X}, 0x{i2:04X}}}", "id_ok": (i0, i1, i2) == (0x0034, 0x006A, 0x001A),
            "hlcr": f"0x{hlcr:08X}"}


def decode_hb_ram(data: bytes) -> dict:
    if len(data) < 8:
        raise DecodeError(f"hb_ram_info_t needs 8 bytes, got {len(data)}")
    ok, cmd_lo, cr0, hlcr = struct.unpack_from("<BBHI", data)
    return {"ok": ok, "cmd_lo_index": cmd_lo, "cr0": f"0x{cr0:04X}", "hlcr": f"0x{hlcr:08X}"}


DECODERS = {"bootinfo": decode_boot_info, "xipstats": decode_xip_stats, "hbflash": decode_hb_flash,
            "hbram": decode_hb_ram}


def symbol_rows(images: dict[str, Optional[str]]) -> list[tuple[str, str, Optional[Symbol], str, int]]:
    """images: 'bootloader'/'app' -> nm text (None if that ELF is missing).
    Rows: (image, name, symbol or None, expectation, number of matches)."""
    tables = {image: parse_nm(text) if text is not None else {} for image, text in images.items()}
    rows = []
    for image, name, expect in BRINGUP_SYMBOLS:
        matches = tables.get(image, {}).get(name, [])
        rows.append((image, name, matches[0] if len(matches) == 1 else None, expect, len(matches)))
    return rows
