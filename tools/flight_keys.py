"""Development-key checks for flight builds (build.py build --flight).

LaunchCore 3.0 removed the HMAC bootloader key: images and bundles are signed
with Ed25519 by the encrypted team key file (keys/seds-signing.lckey in
LaunchCore), and per-vehicle SEDSnet E2E keys are named secrets in that file,
installed by provisioning. A flight image therefore carries no key at all.

What is left to check is that nothing in a flight artifact contains the
in-repo development E2E key (config/dev_e2e.key), which non-flight builds
compile in as a fallback. Nothing here prints key material.
"""

from __future__ import annotations

from pathlib import Path

DEV_KEY_NAMES = ("dev_e2e.key",)
KEY_HEX_DIGITS = 64


class KeyPolicyError(RuntimeError):
    """A key file is unusable; the message never contains key material."""


def key_bytes(path: Path) -> bytes:
    """The 32 key bytes of a hex key file (64 hex digits, optional 0x, whitespace ignored)."""
    text = "".join(path.read_text(encoding="ascii", errors="replace").split()).lower()
    if text.startswith("0x"):
        text = text[2:]
    if len(text) != KEY_HEX_DIGITS or any(c not in "0123456789abcdef" for c in text):
        raise KeyPolicyError(f"{path} must contain exactly {KEY_HEX_DIGITS} hex digits")
    return bytes.fromhex(text)


def scan_for_keys(blobs: dict[str, bytes], keys: dict[str, bytes]) -> list[str]:
    """Names of blobs containing any key's bytes, as 'artifact (key name)'."""
    hits = []
    for blob_name, data in blobs.items():
        for key_name, key in keys.items():
            if key and key in data:
                hits.append(f"{blob_name}: {key_name}")
    return hits
