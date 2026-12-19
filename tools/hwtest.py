"""Hardware test firmware on SEDS SparkCore (HwTest/, docs/hardware-tests.md):
the tests and benchmarks behind `./build.py hwtest`, read from HwTest/board.json
(the one place they are listed), and the SparkCore host tool that runs them.

SparkCore itself (runner, protocol, live view, saved runs) comes in by
FetchContent at the commit pinned in cmake/sparkcore_fetch.cmake, or from a
local checkout with ./build.py hwtest --sparkcore DIR."""

from __future__ import annotations

import json
from dataclasses import dataclass
from pathlib import Path
from typing import Iterable, Optional

REPO_ROOT = Path(__file__).resolve().parent.parent
MANIFEST = REPO_ROOT / "HwTest" / "board.json"
BUILD_DIR = "HwTest"
# SparkCore's exit codes (host/sparkcore/monitor.py); 4: no verdict came.
EXIT_CODES = {"PASS": 0, "FAIL": 1, "INCOMPLETE": 3}
NO_VERDICT = 4


@dataclass(frozen=True)
class HwTest:
    name: str
    help: str
    needs: str = ""             # external set-up; such tests are not part of --all
    only_by_name: bool = False  # run only when named (led-fun)


@dataclass(frozen=True)
class Bench:
    name: str
    help: str
    requires: str = ""


def _load() -> dict:
    return json.loads(MANIFEST.read_text(encoding="utf-8"))


_DATA = _load()
PROJECT: str = _DATA.get("project", "H7-HwTest")
TESTS = tuple(HwTest(t["name"], t.get("help") or t["what"], t.get("needs", ""), bool(t.get("only_by_name", False)))
              for t in _DATA["tests"])
BENCHES = tuple(Bench(b["name"], b.get("help", ""), b.get("requires", "")) for b in _DATA.get("benchmarks", []))
NAMES = tuple(test.name for test in TESTS)
BENCH_NAMES = tuple(bench.name for bench in BENCHES)


def select(wanted: Iterable[str], everything: bool, all_but_sd: bool = False,
           full: bool = False) -> list[str]:
    """Chosen tests in firmware order. --all adds every test that needs no wiring,
    --all-sdmmc the same without the SD card, --full every test. Tests marked
    only_by_name (led-fun) come only when named."""
    chosen = set(wanted)
    for test in TESTS:
        if test.only_by_name:
            continue
        if full or (everything and not test.needs) or (all_but_sd and not test.needs and test.name != "sd"):
            chosen.add(test.name)
    return [name for name in NAMES if name in chosen]


def select_benches(wanted: Iterable[str], everything: bool) -> list[str]:
    chosen = set(BENCH_NAMES) if everything else set(wanted)
    return [name for name in BENCH_NAMES if name in chosen]


def needs(names: Iterable[str]) -> list[str]:
    chosen = set(names)
    return [f"{test.name}: {test.needs}" for test in TESTS if test.name in chosen and test.needs]


def sparkcore_dir(build_dir: Path, cache_value) -> Path:
    """The SparkCore this build uses: --sparkcore, or the one CMake fetched."""
    local = cache_value(build_dir, "FETCHCONTENT_SOURCE_DIR_SEDSSPARKCORE")
    return Path(local) if local else build_dir / "_deps" / "sedssparkcore-src"


def run_command(python: str, sparkcore: Path, names: list[str], benches: list[str], runs: Path,
                uart: Optional[str], connect: str, plain: bool, follow: bool) -> list[str]:
    """SparkCore's `run`: resets the board, shows the run live (or as text with
    plain) and saves it as text and JSON under runs/."""
    cmd = [python, str(sparkcore / "tools" / "sparkcore.py"), "run", "--board", str(MANIFEST.parent),
           *names, "--runs", str(runs)]
    if benches:
        cmd += ["--bench", *benches]
    if uart:
        cmd += ["--uart", uart]
    elif connect:
        cmd += ["--connect", connect]
    if plain:
        cmd.append("--plain")
    if follow:
        cmd.append("--follow")
    return cmd
