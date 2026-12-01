"""Key checks for flight builds (build.py build --flight).

A flight build must not carry the in-repo development keys
(config/dev_bootloader_signing.key, config/dev_e2e.key): anyone with a copy
of the repository could sign bootloaders for, or talk to, the vehicle.

Rules (docs/flight-keys.md):
- the key file is given explicitly and lives outside the repository;
- it is a regular file owned by the current user and not accessible by
  group/others (mode 600 or stricter) on POSIX;
- it holds exactly 64 hex digits, not all 0x00 / 0xFF;
- its fingerprint is not a development key's (so a copied dev key is caught
  wherever it lives);
- the signing key and the E2E key differ.

Nothing here prints or returns key material. A fingerprint is the SHA-256 of
the normalised key text (lowercase hex, no 0x, no whitespace); the same
definition is used by cmake/flight_keys.cmake. Only its first 16 hex digits
are ever shown.
"""

from __future__ import annotations

import hashlib
import os
import secrets
import stat
from dataclasses import dataclass
from pathlib import Path
from typing import Iterable, Optional

KEY_HEX_DIGITS = 64

# Fingerprints of the development keys committed in config/. Kept here as well
# as recomputed from the files, so a dev key copied elsewhere is refused even
# if the files in config/ are later replaced.
DEV_KEY_FINGERPRINTS = frozenset({
    "45b70d3165e7612e18442a0c7fc296ce0a3a44ec5ebbb156e2af3d15560828aa",  # dev_bootloader_signing.key
    "369bfbe65f991f3c7e70d91dea344fd23795fcdd16dd41be460e20ddd7637927",  # dev_e2e.key
})
DEV_KEY_NAMES = ("dev_bootloader_signing.key", "dev_e2e.key")


class KeyPolicyError(RuntimeError):
    """A key file failed a flight-build check. Messages never contain key material."""


@dataclass(frozen=True)
class CheckedKey:
    label: str
    path: Path
    fingerprint: str  # full SHA-256 hex of the normalised key text

    @property
    def short(self) -> str:
        return self.fingerprint[:16]


def normalise_key_text(text: str, source: str) -> str:
    hex_text = "".join(text.split()).lower()
    if hex_text.startswith("0x"):
        hex_text = hex_text[2:]
    if len(hex_text) != KEY_HEX_DIGITS or any(c not in "0123456789abcdef" for c in hex_text):
        raise KeyPolicyError(f"{source} must contain exactly {KEY_HEX_DIGITS} hex digits (a 32-byte key)")
    if set(hex_text) in ({"0"}, {"f"}):
        raise KeyPolicyError(f"{source} holds an all-0x00/0xFF key; generate a random one")
    return hex_text


def fingerprint_text(hex_text: str) -> str:
    return hashlib.sha256(hex_text.encode("ascii")).hexdigest()


def key_bytes(path: Path) -> bytes:
    """Raw key bytes, for scanning build outputs. Never print the result."""
    return bytes.fromhex(normalise_key_text(path.read_text(encoding="ascii"), str(path)))


def dev_fingerprints(repo_root: Path) -> frozenset[str]:
    found = set(DEV_KEY_FINGERPRINTS)
    for name in DEV_KEY_NAMES:
        path = repo_root / "config" / name
        try:
            found.add(fingerprint_text(normalise_key_text(path.read_text(encoding="ascii"), str(path))))
        except (OSError, UnicodeDecodeError, KeyPolicyError):
            pass
    return frozenset(found)


def is_inside(path: Path, root: Path) -> bool:
    try:
        path.resolve().relative_to(root.resolve())
        return True
    except ValueError:
        return False


def check_flight_key(path: Optional[Path], label: str, option: str, repo_root: Path,
                     dev: Optional[Iterable[str]] = None, uid: Optional[int] = None) -> CheckedKey:
    if path is None:
        raise KeyPolicyError(f"A flight build needs {option} <file outside the repository> ({label}). "
                             "See docs/flight-keys.md.")
    given = Path(path).expanduser()
    resolved = given.resolve()
    if is_inside(resolved, repo_root):
        raise KeyPolicyError(f"{option} {given} is inside the repository ({repo_root}). Flight keys must "
                             "live outside it (see docs/flight-keys.md).")
    if resolved.name in DEV_KEY_NAMES:
        raise KeyPolicyError(f"{option} {given} is named like a development key ({resolved.name}); "
                             "generate a flight key instead.")
    try:
        info = resolved.stat()
    except OSError as error:
        raise KeyPolicyError(f"{option} {given}: {error.strerror or error}")
    if not stat.S_ISREG(info.st_mode):
        raise KeyPolicyError(f"{option} {given} is not a regular file")
    if os.name == "posix":
        mode = stat.S_IMODE(info.st_mode)
        if mode & 0o077:
            raise KeyPolicyError(f"{option} {given} is accessible by group/others (mode {mode:03o}); "
                                 f"run: chmod 600 {given}")
        owner = os.getuid() if uid is None else uid
        if info.st_uid != owner:
            raise KeyPolicyError(f"{option} {given} is owned by uid {info.st_uid}, not you (uid {owner})")
    try:
        text = resolved.read_text(encoding="ascii")
    except (OSError, UnicodeDecodeError):
        raise KeyPolicyError(f"{option} {given} is not a readable ASCII key file") from None
    fingerprint = fingerprint_text(normalise_key_text(text, f"{option} {given}"))
    if fingerprint in (dev_fingerprints(repo_root) if dev is None else frozenset(dev)):
        raise KeyPolicyError(f"{option} {given} is a copy of an in-repo development key "
                             f"(fingerprint {fingerprint[:16]}). Flight builds refuse development keys.")
    return CheckedKey(label, resolved, fingerprint)


def check_flight_keys(signing_key: Optional[Path], e2e_key: Optional[Path], encryption: bool,
                      repo_root: Path, dev: Optional[Iterable[str]] = None,
                      uid: Optional[int] = None) -> list[CheckedKey]:
    keys = [check_flight_key(signing_key, "bootloader signing key", "--signing-key", repo_root, dev, uid)]
    if encryption:
        keys.append(check_flight_key(e2e_key, "SEDSnet E2E key", "--key-file", repo_root, dev, uid))
        if keys[0].fingerprint == keys[1].fingerprint:
            raise KeyPolicyError("--signing-key and --key-file hold the same key; use two different keys")
    elif e2e_key is not None:
        raise KeyPolicyError("--key-file only applies with --encryption")
    return keys


def scan_for_keys(blobs: dict[str, bytes], keys: dict[str, bytes]) -> list[str]:
    """Which (blob, key) pairs contain the key bytes. Returns 'blob: key-name' strings."""
    hits = []
    for blob_name, blob in blobs.items():
        for key_name, key in keys.items():
            if key and key in blob:
                hits.append(f"{blob_name}: {key_name}")
    return hits


def generate_key_file(path: Path, repo_root: Path) -> CheckedKey:
    """Write a fresh random 32-byte key as 64 hex digits, mode 600, outside the
    repository. Never overwrites. Returns the fingerprint, never the key."""
    target = Path(path).expanduser()
    if is_inside(target.parent, repo_root) or is_inside(target, repo_root):
        raise KeyPolicyError(f"{target} is inside the repository ({repo_root}); keep flight keys outside it")
    target.parent.mkdir(parents=True, exist_ok=True, mode=0o700)
    hex_text = secrets.token_bytes(KEY_HEX_DIGITS // 2).hex()
    try:
        fd = os.open(target, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
    except FileExistsError:
        raise KeyPolicyError(f"{target} already exists; refusing to overwrite a key") from None
    with os.fdopen(fd, "w", encoding="ascii") as handle:
        handle.write(hex_text + "\n")
    if os.name == "posix":
        os.chmod(target, 0o600)
    return CheckedKey("key", target.resolve(), fingerprint_text(hex_text))
