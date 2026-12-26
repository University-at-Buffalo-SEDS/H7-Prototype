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

import json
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


def _head(path: Path) -> str:
    """The commit checked out in path ("" when it is not a git checkout)."""
    try:
        out = subprocess.run(["git", "-C", str(path), "rev-parse", "HEAD"], capture_output=True, text=True, check=False)
    except OSError:
        return ""
    return str(out.stdout or "").strip() if out.returncode == 0 else ""


def _cached(path: Path) -> bool:
    """The cache holds SparkCore at exactly the pinned commit."""
    return _usable(path) and _head(path) == pinned_ref()


def _fetch(target: Path) -> None:
    target.parent.mkdir(parents=True, exist_ok=True)
    tmp = Path(tempfile.mkdtemp(prefix=".sparkcore-", dir=target.parent))
    try:
        subprocess.run(["git", "clone", "--quiet", URL, str(tmp / "src")], check=True)
        subprocess.run(["git", "-C", str(tmp / "src"), "checkout", "--quiet", pinned_ref()], check=True)
        (tmp / "src").rename(target)
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


def find_sparkcore(given: Optional[Path] = None, fetch: bool = True, quiet: bool = False) -> Path:
    """The SparkCore checkout to use; LookupError when there is none (and fetch is off or fails).
    An override (--sparkcore, $SPARKCORE_DIR) is announced on stderr unless quiet."""
    for source, candidate in (("--sparkcore", given), ("$SPARKCORE_DIR", os.environ.get("SPARKCORE_DIR"))):
        if candidate:
            path = Path(candidate).expanduser().resolve()
            if not _usable(path):
                raise LookupError(f"{path} is not a SparkCore 0.2 (or newer) checkout")
            if not quiet:
                head = _head(path)
                note = "the pinned commit" if head == pinned_ref() else \
                    f"not the pinned {pinned_ref()[:12]}" + (f" (at {head[:12]})" if head else "")
                print(f"SparkCore from {source}: {path}, {note}", file=sys.stderr)
            return path
    cache = cache_dir()
    if _usable(cache) and not _cached(cache):
        raise LookupError(f"{cache} is not at the pinned commit {pinned_ref()[:12]} (HEAD {_head(cache)[:12] or 'unknown'}); "
                          "delete it and run again")
    if not _usable(cache) and fetch:
        try:
            _fetch(cache)
        except (OSError, subprocess.SubprocessError) as error:
            raise LookupError(f"could not fetch SparkCore {pinned_ref()[:12]} into {cache}: {error}") from None
    if not _cached(cache):
        raise LookupError(f"SparkCore {pinned_ref()[:12]} is not in {cache}; use --sparkcore DIR or a network")
    return cache


def offline_help(prog: str = "./build.py hwtest") -> str:
    """A short list of the board's tests, selections and benchmarks from board.json, for -h before
    SparkCore is here (the full option list needs it)."""
    mf = json.loads((BOARD_DIR / "board.json").read_text(encoding="utf-8"))
    lines = [f"usage: {prog} [--all | --full | --<test> ...] [--bench NAME ...] [--run] ...", "",
             f"{mf.get('name', 'Board')} hardware tests (HwTest/board.json):"]
    for test in mf.get("tests", []):
        extra = f" Needs {test['needs']}." if test.get("needs") else ""
        lines.append(f"  --{test['name']:<12} {test.get('help') or test.get('what', '')}{extra}")
    for sel in mf.get("selections", []):
        names = ", ".join(f"--{n}" for n in (sel["name"], *sel.get("aliases", [])))
        lines.append(f"  {names}: {sel.get('help', '')}")
    benches = [b["name"] for b in mf.get("benchmarks", [])]
    if benches:
        lines.append("benchmarks (--bench NAME ..., --all-bench): " + ", ".join(benches))
    lines += ["", f"SparkCore {pinned_ref()[:12]} is not here yet, so this is the short list. It is fetched into",
              f"{cache_dir()} by the next {prog} without -h; or give --sparkcore DIR or $SPARKCORE_DIR."]
    return "\n".join(lines)


def board(sparkcore: Optional[Path] = None, fetch: bool = True, dest_prefix: str = "hw_", quiet: bool = False):
    """sparkcore.board.BoardTests for HwTest/board.json, from the SparkCore found."""
    root = find_sparkcore(sparkcore, fetch, quiet)
    host = str(root / "host")
    if host not in sys.path:
        sys.path.insert(0, host)
    from sparkcore.board import BoardTests  # noqa: E402 (found at run time)

    return BoardTests(BOARD_DIR, root, dest_prefix)
