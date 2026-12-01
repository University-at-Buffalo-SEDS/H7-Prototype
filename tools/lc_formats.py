"""LaunchCore image and bundle header parsing (stdlib only).

The signing, bundling and recovery tools themselves come from LaunchCore
(build/<Config>/_deps/sedslaunchcore-src/tools); this module only reads the
two on-disk formats so build.py and mkpackage.py can sanity-check artifacts.
"""

from __future__ import annotations

import hashlib
import struct
import zlib
from dataclasses import dataclass


class FormatError(RuntimeError):
    """A malformed LaunchCore image or bundle; the message is user-facing."""


# launchcore_image_header_t (bootloader/include/launchcore/image.h)
IMAGE_MAGIC = 0x4C43494D
IMAGE_HEADER = struct.Struct("<IHHII32sIIIIIIIIIIII64sI")
IMAGE_FIELDS = (
    "magic", "header_version", "header_size", "image_size", "image_crc32", "image_sha256",
    "version_major", "version_minor", "version_patch", "version_build", "image_flags",
    "slot_base_addr", "vector_table_addr", "load_addr", "entry_addr", "min_bootloader_version",
    "signature_key_id", "reserved1", "signature", "header_crc32",
)
# image_flags (launchcore_image_flags_t)
IMAGE_FLAG_SIGNED = 1 << 2
IMAGE_FLAG_NOSIGN = 1 << 5
# Ed25519 signature size of a signed bundle; 0 means unsigned (no-sign bench).
BUNDLE_SIGNATURE_SIZE = 64

# launchcore_bundle_header_t (bootloader/include/launchcore/bundle.h)
BUNDLE_MAGIC = 0x4C43424E
BUNDLE_VERSION = 1
BUNDLE_HEADER = struct.Struct("<IHHIIIII32s64sIII32sI")
BUNDLE_FIELDS = (
    "magic", "version", "header_size", "total_size", "bootloader_offset", "bootloader_size",
    "bootloader_version", "bootloader_crc32", "bootloader_sha256", "bootloader_signature",
    "bootloader_signature_size", "app_offset", "app_size", "app_sha256", "header_crc32",
)


@dataclass(frozen=True)
class ImageHeader:
    fields: dict

    def __getattr__(self, name):
        try:
            return self.fields[name]
        except KeyError as error:
            raise AttributeError(name) from error

    @property
    def signed(self) -> bool:
        return bool(self.image_flags & IMAGE_FLAG_SIGNED)

    @property
    def version(self) -> str:
        return f"{self.version_major}.{self.version_minor}.{self.version_patch}"


def parse_image_header(image: bytes, verify_payload: bool = True) -> ImageHeader:
    """Parse and validate a packaged LaunchCore image (header + payload)."""
    if len(image) < IMAGE_HEADER.size:
        raise FormatError(f"image is {len(image)} bytes; too short for a LaunchCore header")
    header = ImageHeader(dict(zip(IMAGE_FIELDS, IMAGE_HEADER.unpack_from(image))))
    if header.magic != IMAGE_MAGIC:
        raise FormatError(f"not a LaunchCore image (magic 0x{header.magic:08X})")
    if zlib.crc32(image[:IMAGE_HEADER.size - 4]) & 0xFFFFFFFF != header.header_crc32:
        raise FormatError("LaunchCore image header CRC mismatch")
    if header.header_size < IMAGE_HEADER.size or header.header_size + header.image_size != len(image):
        raise FormatError(
            f"image length {len(image)} != header_size {header.header_size} + "
            f"image_size {header.image_size}")
    if verify_payload:
        payload = image[header.header_size:]
        if zlib.crc32(payload) & 0xFFFFFFFF != header.image_crc32:
            raise FormatError("LaunchCore image payload CRC32 mismatch")
        if hashlib.sha256(payload).digest() != header.image_sha256:
            raise FormatError("LaunchCore image payload SHA-256 mismatch")
    return header


def parse_bundle_header(data: bytes) -> dict:
    """Parse and validate a LaunchCore update bundle header."""
    if len(data) < BUNDLE_HEADER.size:
        raise FormatError("bundle is shorter than its header")
    header = dict(zip(BUNDLE_FIELDS, BUNDLE_HEADER.unpack_from(data)))
    if header["magic"] != BUNDLE_MAGIC:
        raise FormatError(f"bad bundle magic 0x{header['magic']:08X}")
    if header["version"] != BUNDLE_VERSION:
        raise FormatError(f"unsupported bundle version {header['version']}")
    if zlib.crc32(data[:BUNDLE_HEADER.size - 4]) & 0xFFFFFFFF != header["header_crc32"]:
        raise FormatError("bundle header CRC mismatch")
    if header["header_size"] != BUNDLE_HEADER.size or header["total_size"] != len(data):
        raise FormatError("bundle header_size/total_size do not match the file")
    if header["bootloader_signature_size"] not in (0, BUNDLE_SIGNATURE_SIZE):
        raise FormatError(f"bundle signature size {header['bootloader_signature_size']} is neither "
                          f"{BUNDLE_SIGNATURE_SIZE} (Ed25519) nor 0 (unsigned); a LaunchCore 2.x bundle?")
    return header
