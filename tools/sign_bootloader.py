#!/usr/bin/env python3
"""Sign the H7 bootloader and wrap it in a bootloader-only LaunchCore bundle.

signature = HMAC-SHA256(key = 32 bytes from the hex key file,
                        msg = SHA-256(bootloader.bin))

The running bootloader verifies exactly this (platform_verify_bootloader_signature
receives the bundle's bootloader SHA-256) before applying a staged update.

    sign_bootloader.py --launchcore-dir build/Debug/_deps/sedslaunchcore-src \
        --bootloader build/Debug/H7-PrototypeBootloader.bin --version 2 \
        --key-file config/dev_bootloader_signing.key \
        --output build/Debug/H7-Prototype.bootloader.lcbundle
"""

from __future__ import annotations

import argparse
import hashlib
import hmac
import os
import struct
import subprocess
import sys
import tempfile
import zlib
from pathlib import Path

BUNDLE_MAGIC = 0x4C43424E
BUNDLE_VERSION = 1
# launchcore_bundle_header_t (bootloader/include/launchcore/bundle.h)
BUNDLE_HEADER = struct.Struct("<IHHIIIII32s64sIII32sI")
BUNDLE_FIELDS = (
    "magic", "version", "header_size", "total_size", "bootloader_offset", "bootloader_size",
    "bootloader_version", "bootloader_crc32", "bootloader_sha256", "bootloader_signature",
    "bootloader_signature_size", "app_offset", "app_size", "app_sha256", "header_crc32",
)
KEY_BYTES = 32
DEFAULT_BOOTLOADER_MAX = 0x20000  # LAUNCHCORE_BOOTLOADER_SIZE (sector 0)


class SignError(RuntimeError):
    pass


def load_key(path: Path) -> bytes:
    text = path.read_text(encoding="ascii").strip()
    if text.lower().startswith("0x"):
        text = text[2:]
    try:
        key = bytes.fromhex(text)
    except ValueError as error:
        raise SignError(f"{path}: key file must contain {KEY_BYTES * 2} hex digits") from error
    if len(key) != KEY_BYTES:
        raise SignError(f"{path}: key is {len(key)} bytes; expected {KEY_BYTES}")
    return key


def compute_signature(key: bytes, bootloader: bytes) -> bytes:
    return hmac.new(key, hashlib.sha256(bootloader).digest(), hashlib.sha256).digest()


def parse_bundle_header(data: bytes) -> dict:
    if len(data) < BUNDLE_HEADER.size:
        raise SignError("bundle is shorter than its header")
    header = dict(zip(BUNDLE_FIELDS, BUNDLE_HEADER.unpack_from(data)))
    if header["magic"] != BUNDLE_MAGIC:
        raise SignError(f"bad bundle magic 0x{header['magic']:08X}")
    if header["version"] != BUNDLE_VERSION:
        raise SignError(f"unsupported bundle version {header['version']}")
    if zlib.crc32(data[:BUNDLE_HEADER.size - 4]) & 0xFFFFFFFF != header["header_crc32"]:
        raise SignError("bundle header CRC mismatch")
    if header["header_size"] != BUNDLE_HEADER.size or header["total_size"] != len(data):
        raise SignError("bundle header_size/total_size do not match the file")
    return header


def validate_bundle(data: bytes, bootloader: bytes, version: int, signature: bytes) -> dict:
    header = parse_bundle_header(data)
    start, size = header["bootloader_offset"], header["bootloader_size"]
    checks = [
        (size == len(bootloader), "bootloader size"),
        (data[start:start + size] == bootloader, "bootloader payload"),
        (header["bootloader_version"] == version, "bootloader version"),
        (header["bootloader_crc32"] == zlib.crc32(bootloader) & 0xFFFFFFFF, "bootloader CRC32"),
        (header["bootloader_sha256"] == hashlib.sha256(bootloader).digest(), "bootloader SHA-256"),
        (header["bootloader_signature_size"] == len(signature), "signature size"),
        (header["bootloader_signature"][:len(signature)] == signature, "signature"),
        (header["app_size"] == 0 and header["app_offset"] == 0, "bootloader-only bundle"),
    ]
    for ok, what in checks:
        if not ok:
            raise SignError(f"bundle validation failed: {what}")
    return header


def find_mkbundle(launchcore_dir: Path) -> Path:
    script = launchcore_dir / "tools" / "mkbundle.py"
    if not script.is_file():
        raise SignError(f"LaunchCore mkbundle.py not found at {script}")
    return script


def sign(launchcore_dir: Path, bootloader_path: Path, version: int, key_file: Path,
         output: Path, max_size: int = DEFAULT_BOOTLOADER_MAX) -> dict:
    if version < 1 or version > 0xFFFFFFFF:
        raise SignError(f"bootloader version {version} is out of range")
    bootloader = bootloader_path.read_bytes()
    if not bootloader:
        raise SignError(f"{bootloader_path} is empty")
    if len(bootloader) > max_size:
        raise SignError(f"bootloader is {len(bootloader)} bytes; the bootloader region holds {max_size}")
    signature = compute_signature(load_key(key_file), bootloader)
    mkbundle = find_mkbundle(launchcore_dir)
    output.parent.mkdir(parents=True, exist_ok=True)
    fd, sig_name = tempfile.mkstemp(prefix="h7-bootloader-", suffix=".sig")
    try:
        with os.fdopen(fd, "wb") as handle:
            handle.write(signature)
        result = subprocess.run(
            [sys.executable, str(mkbundle), "--bootloader", str(bootloader_path),
             "--bootloader-version", str(version), "--bootloader-signature", sig_name,
             "--output", str(output)],
            capture_output=True, text=True)
    finally:
        os.unlink(sig_name)
    if result.returncode:
        raise SignError(f"mkbundle.py failed (exit {result.returncode}): "
                        f"{(result.stderr or result.stdout).strip()}")
    return validate_bundle(output.read_bytes(), bootloader, version, signature)


def main(argv=None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("--launchcore-dir", required=True, type=Path)
    parser.add_argument("--bootloader", required=True, type=Path)
    parser.add_argument("--version", required=True, type=lambda text: int(text, 0))
    parser.add_argument("--key-file", required=True, type=Path)
    parser.add_argument("--output", required=True, type=Path)
    parser.add_argument("--max-size", type=lambda text: int(text, 0), default=DEFAULT_BOOTLOADER_MAX)
    args = parser.parse_args(argv)
    try:
        header = sign(args.launchcore_dir, args.bootloader, args.version, args.key_file,
                      args.output, args.max_size)
    except (OSError, SignError) as error:
        print(f"sign_bootloader: {error}", file=sys.stderr)
        return 1
    print(f"sign_bootloader: {args.output.name}: bootloader v{header['bootloader_version']}, "
          f"{header['bootloader_size']} bytes, signature "
          f"{header['bootloader_signature'][:header['bootloader_signature_size']].hex()[:16]}...")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
