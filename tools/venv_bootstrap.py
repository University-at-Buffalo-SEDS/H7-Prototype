"""Project virtual environment for build.py (stdlib only).

build.py calls ensure_and_reexec() before doing anything else:

  * creates <repo>/.venv on first use -- with `uv venv` when uv is on PATH,
    otherwise `python3 -m venv`;
  * installs tools/requirements.txt into it (`uv pip install` or pip), and
    records a hash of the requirements + interpreter so later runs skip the
    install until the requirements change;
  * re-executes build.py with the venv's interpreter, so every Python tool it
    launches (recovery client, packaging, CMake's Python steps, tests) uses the
    same environment.

Opt out with `--no-venv` or H7_NO_VENV=1 (uses the current interpreter).
`./build.py clean --venv` deletes the environment.
"""
from __future__ import annotations

import hashlib
import os
import shutil
import subprocess
import sys
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[1]
VENV_DIR = REPO_ROOT / ".venv"
REQUIREMENTS = REPO_ROOT / "tools" / "requirements.txt"
STAMP_NAME = ".h7-requirements.sha256"
REEXEC_MARK = "H7_BUILD_IN_VENV"


def venv_python(venv: Path = VENV_DIR) -> Path:
    if os.name == "nt":
        return venv / "Scripts" / "python.exe"
    return venv / "bin" / "python"


def requirements_digest(requirements: Path = REQUIREMENTS) -> str:
    h = hashlib.sha256()
    h.update(requirements.read_bytes() if requirements.exists() else b"")
    h.update(f"{sys.version_info.major}.{sys.version_info.minor}".encode())
    return h.hexdigest()


def inside_venv(venv: Path = VENV_DIR) -> bool:
    try:
        return Path(sys.prefix).resolve() == venv.resolve()
    except OSError:
        return False


def _log(msg: str) -> None:
    print(f"[venv] {msg}", file=sys.stderr, flush=True)


def _create(venv: Path, uv: str | None) -> None:
    if uv:
        _log(f"creating {venv} with uv")
        subprocess.run([uv, "venv", "--quiet", "--python", sys.executable, str(venv)], check=True)
    else:
        _log(f"creating {venv} with {sys.executable} -m venv")
        subprocess.run([sys.executable, "-m", "venv", str(venv)], check=True)


def _install(venv: Path, uv: str | None, requirements: Path) -> None:
    if not requirements.exists():
        return
    py = venv_python(venv)
    if uv:
        _log(f"installing {requirements.name} with uv")
        subprocess.run([uv, "pip", "install", "--quiet", "--python", str(py), "-r", str(requirements)], check=True)
    else:
        _log(f"installing {requirements.name} with pip")
        subprocess.run([str(py), "-m", "pip", "install", "--quiet", "--disable-pip-version-check", "-r",
                        str(requirements)], check=True)


def ensure_venv(venv: Path = VENV_DIR, requirements: Path = REQUIREMENTS, uv: str | None = None) -> Path:
    """Create/update the environment if needed; return its interpreter."""
    uv = uv if uv is not None else shutil.which("uv")
    py = venv_python(venv)
    if not py.exists():
        if venv.exists():  # half-created or from another platform: start over
            shutil.rmtree(venv)
        _create(venv, uv)
    stamp = venv / STAMP_NAME
    digest = requirements_digest(requirements)
    if not stamp.exists() or stamp.read_text().strip() != digest:
        _install(venv, uv, requirements)
        stamp.write_text(digest + "\n")
    return py


def wants_venv(argv: list[str]) -> bool:
    if os.environ.get("H7_NO_VENV") or os.environ.get(REEXEC_MARK) or "--no-venv" in argv:
        return False
    # Deleting the environment must not create it first.
    return not ("clean" in argv and "--venv" in argv)


def ensure_and_reexec(script: Path, argv: list[str]) -> list[str]:
    """Run inside the project venv. Returns argv with build.py-only flags removed."""
    use = wants_venv(argv)
    argv = [a for a in argv if a != "--no-venv"]
    if not use or inside_venv():
        return argv
    try:
        py = ensure_venv()
    except (OSError, subprocess.CalledProcessError) as error:
        _log(f"could not prepare {VENV_DIR} ({error}); continuing with {sys.executable}")
        return argv
    env = dict(os.environ, **{REEXEC_MARK: "1"})
    os.execve(str(py), [str(py), str(script), *argv], env)
    return argv  # unreachable
