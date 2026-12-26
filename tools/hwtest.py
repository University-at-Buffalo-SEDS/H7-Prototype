"""Hardware tests on SEDS SparkCore (HwTest/): the board's tests, benchmarks and
selections are in HwTest/board.json; the options, the selection, the host tool
command line and the exit codes come from SparkCore (sparkcore.board,
docs/host-tools.md there). This file only finds SparkCore.

Copied from SparkCore's tools/board_hwtest.py.example into a board repository
as tools/hwtest.py; keep it free of board logic.

SparkCore is, in this order: the given checkout (./build.py hwtest --sparkcore
DIR), $SPARKCORE_DIR, or the commit pinned in cmake/sparkcore_fetch.cmake
(SPARKCORE_REF), cached in .deps/sparkcore-<commit>, where the HwTest CMake
build looks too. The cache is fetched on first use."""

from __future__ import annotations

import os
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path
from typing import Optional

REPO_ROOT = Path(__file__).resolve().parent.parent
BOARD_DIR = REPO_ROOT / "HwTest"
BUILD_DIR = "HwTest"  # under build/
FETCH = REPO_ROOT / "cmake" / "sparkcore_fetch.cmake"
URL = "https://github.com/University-at-Buffalo-SEDS/SEDSSparkCore.git"


def pinned_ref() -> str:
    m = re.search(r"^set\(SPARKCORE_REF ([0-9a-f]{40})\)", FETCH.read_text(encoding="utf-8"), re.M)
    if not m:
        raise LookupError(f"{FETCH}: no set(SPARKCORE_REF <commit>) line")
    return m.group(1)


def cache_dir() -> Path:
    return REPO_ROOT / ".deps" / f"sparkcore-{pinned_ref()}"


def _usable(path: Path) -> bool:
    return (path / "host" / "sparkcore" / "board.py").is_file() and (path / "cmake" / "sparkcore.cmake").is_file()


def _fetch(target: Path) -> None:
    target.parent.mkdir(parents=True, exist_ok=True)
    tmp = Path(tempfile.mkdtemp(prefix=".sparkcore-", dir=target.parent))
    try:
        subprocess.run(["git", "clone", "--quiet", URL, str(tmp / "src")], check=True)
        subprocess.run(["git", "-C", str(tmp / "src"), "checkout", "--quiet", pinned_ref()], check=True)
        (tmp / "src").rename(target)
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


def find_sparkcore(given: Optional[Path] = None, fetch: bool = True) -> Path:
    """The SparkCore checkout to use; LookupError when there is none (and fetch is off or fails)."""
    for candidate in (given, os.environ.get("SPARKCORE_DIR")):
        if candidate:
            path = Path(candidate).expanduser().resolve()
            if not _usable(path):
                raise LookupError(f"{path} is not a SparkCore 0.2 (or newer) checkout")
            return path
    cache = cache_dir()
    if not _usable(cache) and fetch:
        try:
            _fetch(cache)
        except (OSError, subprocess.SubprocessError) as error:
            raise LookupError(f"could not fetch SparkCore {pinned_ref()[:12]} into {cache}: {error}") from None
    if not _usable(cache):
        raise LookupError(f"SparkCore {pinned_ref()[:12]} is not in {cache}; use --sparkcore DIR or a network")
    return cache


def board(sparkcore: Optional[Path] = None, fetch: bool = True, dest_prefix: str = "hw_"):
    """sparkcore.board.BoardTests for HwTest/board.json, from the SparkCore found."""
    root = find_sparkcore(sparkcore, fetch)
    host = str(root / "host")
    if host not in sys.path:
        sys.path.insert(0, host)
    from sparkcore.board import BoardTests  # noqa: E402 (found at run time)

    return BoardTests(BOARD_DIR, root, dest_prefix)
