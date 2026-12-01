"""Shared helpers for the tools tests (no test cases here).

- locate the LaunchCore tools (build/*/_deps/sedslaunchcore-src, else the
  sibling SEDSLauchCore checkout),
- build synthetic slot images with LaunchCore's mkimage.py,
- build bootloader-only bundles with LaunchCore's mkbundle.py.
"""

from __future__ import annotations

import importlib.util
import struct
import subprocess
import sys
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


def make_bundle(tmp: Path, bootloader: Path, version: int, name: str = "bootloader") -> Path:
    """Bootloader-only bundle via LaunchCore's mkbundle.py (dummy 32-byte signature)."""
    if LAUNCHCORE is None:
        raise RuntimeError("LaunchCore tools not found")
    signature = tmp / f"{name}.sig"
    signature.write_bytes(bytes(range(32)))
    out = tmp / f"{name}.lcbundle"
    subprocess.run([sys.executable, str(LAUNCHCORE / "tools" / "mkbundle.py"),
                    "--bootloader", str(bootloader), "--bootloader-version", str(version),
                    "--bootloader-signature", str(signature), "--output", str(out)],
                   check=True, stdout=subprocess.DEVNULL)
    return out
