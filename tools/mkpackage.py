#!/usr/bin/env python3
"""Build the H7 Prototype firmware package (.seds).

A .seds (the same format for every SEDS board: LaunchCore docs/seds_package.md) is a ZIP archive holding both slot-linked application images, the
optional bootloader bundle (all signed, or all unsigned for no-sign bench boards) and manifest.json:

    {"format": 1, "board": "H7-Prototype", "app_version": "1.2.3",
     "bootloader_version": 3, "signed": true,
     "images": {"A": "slotA.launchcore.img", "B": "slotB.launchcore.img"},
     "slot_base": {"A": "0x90040000", "B": "0x91040000"},
     "bootloader_bundle": "bootloader.lcbundle",          (only when given)
     "sha256": {"<member>": "<hex>", ...}}

Each image's launchcore_image_header_t.slot_base_addr is checked against its
slot before packaging, so a swapped or mislinked image never ships.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import re
import sys
import zipfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from lc_formats import FormatError, parse_bundle_header, parse_image_header  # noqa: E402

FORMAT = 1
BOARD = "H7-Prototype"
MEMBER_A = "slotA.launchcore.img"
MEMBER_B = "slotB.launchcore.img"
MEMBER_BUNDLE = "bootloader.lcbundle"
MANIFEST = "manifest.json"
DEFAULT_SLOT_BASE = {"A": 0x90040000, "B": 0x91040000}
BOARD_CONFIG = Path(__file__).resolve().parent.parent / "Bootloader" / "board_config.h"
ZIP_DATE = (1980, 1, 1, 0, 0, 0)  # reproducible archives


class PackageError(RuntimeError):
    pass


def slot_bases(board_config: Path = BOARD_CONFIG) -> dict[str, int]:
    """Slot bases from board_config.h when present, else the documented defaults."""
    if not board_config.is_file():
        return dict(DEFAULT_SLOT_BASE)
    text = board_config.read_text(encoding="utf-8")
    bases = {}
    for slot in ("A", "B"):
        found = re.findall(rf"(?m)^#define\s+BOARD_SLOT_{slot}_BASE\s+(0x[0-9A-Fa-f]+|[0-9]+)u?\s*$",
                           text)
        if len(found) != 1:
            raise PackageError(f"{board_config}: expected one literal BOARD_SLOT_{slot}_BASE")
        bases[slot] = int(found[0], 0)
    return bases


def parse_version(text: str) -> tuple[int, int, int]:
    match = re.fullmatch(r"(\d+)\.(\d+)\.(\d+)", text)
    if not match:
        raise PackageError(f"app version {text!r} must be MAJOR.MINOR.PATCH")
    return tuple(int(part) for part in match.groups())


def check_image(data: bytes, slot: str, base: int, version: tuple[int, int, int]) -> bool:
    """Validates a slot image; returns whether it is signed."""
    try:
        header = parse_image_header(data)
    except FormatError as error:
        raise PackageError(f"slot {slot} image: {error}") from error
    if header.slot_base_addr != base:
        raise PackageError(
            f"slot {slot} image is linked for 0x{header.slot_base_addr:08X}, expected 0x{base:08X}")
    actual = (header.version_major, header.version_minor, header.version_patch)
    if actual != version:
        raise PackageError(f"slot {slot} image header version {'.'.join(map(str, actual))} != "
                           f"--app-version {'.'.join(map(str, version))}")
    return header.signed


def check_bundle(data: bytes, bootloader_version: int) -> bool:
    """Validates a bootloader-only bundle; returns whether it is signed."""
    try:
        header = parse_bundle_header(data)
    except FormatError as error:
        raise PackageError(f"bootloader bundle: {error}") from error
    if header["bootloader_size"] == 0:
        raise PackageError("bootloader bundle carries no bootloader")
    if header["app_size"]:
        raise PackageError("bootloader bundle must not carry an application")
    if header["bootloader_version"] != bootloader_version:
        raise PackageError(f"bootloader bundle version {header['bootloader_version']} != "
                           f"--bootloader-version {bootloader_version}")
    return header["bootloader_signature_size"] != 0


def build_manifest(app_version: str, bootloader_version: int, bases: dict[str, int],
                   members: dict[str, bytes], with_bundle: bool, signed: bool = False) -> dict:
    manifest = {
        "format": FORMAT,
        "board": BOARD,
        "app_version": app_version,
        "bootloader_version": bootloader_version,
        "images": {"A": MEMBER_A, "B": MEMBER_B},
        "slot_base": {"A": f"0x{bases['A']:08X}", "B": f"0x{bases['B']:08X}"},
        # Ed25519-signed (signing bootloaders) or unsigned (no-sign bench only).
        "signed": signed,
    }
    if with_bundle:
        manifest["bootloader_bundle"] = MEMBER_BUNDLE
    manifest["sha256"] = {name: hashlib.sha256(data).hexdigest() for name, data in members.items()}
    return manifest


def make_package(slot_a: Path, slot_b: Path, output: Path, app_version: str,
                 bootloader_version: int, bundle: Path | None = None,
                 bases: dict[str, int] | None = None) -> dict:
    bases = bases or slot_bases()
    version = parse_version(app_version)
    if bootloader_version < 0:
        raise PackageError("bootloader version must be non-negative")
    members = {MEMBER_A: slot_a.read_bytes(), MEMBER_B: slot_b.read_bytes()}
    states = {"slot A image": check_image(members[MEMBER_A], "A", bases["A"], version),
              "slot B image": check_image(members[MEMBER_B], "B", bases["B"], version)}
    if bundle is not None:
        members[MEMBER_BUNDLE] = bundle.read_bytes()
        states["bootloader bundle"] = check_bundle(members[MEMBER_BUNDLE], bootloader_version)
    if len(set(states.values())) != 1:
        raise PackageError("mixed signing state: " + ", ".join(
            f"{name} {'signed' if value else 'unsigned'}" for name, value in states.items()))
    signed = next(iter(states.values()))
    manifest = build_manifest(app_version, bootloader_version, bases, members, bundle is not None, signed)
    output.parent.mkdir(parents=True, exist_ok=True)
    tmp = output.with_name(output.name + ".tmp")
    with zipfile.ZipFile(tmp, "w", zipfile.ZIP_DEFLATED) as archive:
        entries = [(MANIFEST, (json.dumps(manifest, indent=2) + "\n").encode())]
        entries += list(members.items())
        for name, data in entries:
            info = zipfile.ZipInfo(name, ZIP_DATE)
            info.compress_type = zipfile.ZIP_DEFLATED
            info.external_attr = 0o644 << 16
            archive.writestr(info, data)
    tmp.replace(output)
    return manifest


def main(argv=None) -> int:
    parser = argparse.ArgumentParser(description="Create an H7 Prototype .seds firmware package.")
    parser.add_argument("--slot-a", required=True, type=Path)
    parser.add_argument("--slot-b", required=True, type=Path)
    parser.add_argument("--bootloader-bundle", type=Path)
    parser.add_argument("--app-version", required=True)
    parser.add_argument("--bootloader-version", required=True, type=lambda text: int(text, 0))
    parser.add_argument("--output", required=True, type=Path)
    parser.add_argument("--board-config", type=Path, default=BOARD_CONFIG,
                        help="board_config.h providing BOARD_SLOT_A/B_BASE")
    args = parser.parse_args(argv)
    try:
        manifest = make_package(args.slot_a, args.slot_b, args.output, args.app_version,
                                args.bootloader_version, args.bootloader_bundle,
                                slot_bases(args.board_config))
    except (OSError, PackageError) as error:
        print(f"mkpackage: {error}", file=sys.stderr)
        return 1
    print(f"mkpackage: {args.output.name}: app {manifest['app_version']}, bootloader "
          f"v{manifest['bootloader_version']}, {'signed' if manifest['signed'] else 'UNSIGNED (no-sign bench)'}, "
          f"members {', '.join(manifest['sha256'])}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
