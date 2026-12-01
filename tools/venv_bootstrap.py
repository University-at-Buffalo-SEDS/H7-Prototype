"""Project virtual environment for build.py (stdlib only).

build.py calls ensure_and_reexec() before doing anything else:

  * creates <repo>/.venv on first use -- with `uv venv` when uv is on PATH,
    otherwise (or when uv fails) `python3 -m venv`;
  * installs tools/requirements.txt into it (`uv pip install`, retried with
    `--no-cache`, then with the venv's own pip; or pip alone without uv), and
    records a hash of the requirements + interpreter so later runs skip the
    install until the requirements change. A failing uv is usually an
    unwritable uv cache (for example ~/.cache/uv once created with sudo);
  * the requirements include LaunchCore's pinned host-tool packages, so
    LaunchCore's signing, key and flash tools find them here and never create
    a venv of their own;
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


def _remove_venv(venv: Path) -> None:
    """Remove a half-made environment, but only ever a virtual environment."""
    if not venv.exists() and not venv.is_symlink():
        return
    if venv.is_symlink() or not ((venv / "pyvenv.cfg").is_file() or not any(venv.iterdir())):
        raise OSError(f"{venv} exists but is not a Python virtual environment; move it away")
    shutil.rmtree(venv)


def _create(venv: Path, uv: str | None) -> None:
    if uv:
        _log(f"creating {venv} with uv")
        try:
            subprocess.run([uv, "venv", "--quiet", "--python", sys.executable, str(venv)], check=True)
            return
        except (OSError, subprocess.CalledProcessError) as error:
            # uv could not make it (often an unwritable cache): the standard
            # library can.
            _log(f"uv venv failed ({error}); creating it with {sys.executable} -m venv")
            _remove_venv(venv)
    else:
        _log(f"creating {venv} with {sys.executable} -m venv")
    subprocess.run([sys.executable, "-m", "venv", str(venv)], check=True)


def install_attempts(venv: Path, uv: str | None, requirements: Path) -> list[list[list[str]]]:
    """Install commands, tried in order until one sequence succeeds."""
    py = str(venv_python(venv))
    pip = [py, "-m", "pip", "install", "--quiet", "--disable-pip-version-check", "-r", str(requirements)]
    if not uv:
        return [[pip]]
    return [
        [[uv, "pip", "install", "--quiet", "--python", py, "-r", str(requirements)]],
        # uv's shared cache can be unwritable (created by `sudo uv`, full disk).
        [[uv, "pip", "install", "--quiet", "--no-cache", "--python", py, "-r", str(requirements)]],
        # A uv-made venv has no pip until ensurepip adds it.
        [[py, "-m", "ensurepip", "--upgrade"], pip],
    ]


def _install(venv: Path, uv: str | None, requirements: Path) -> None:
    if not requirements.exists():
        return
    attempts = install_attempts(venv, uv, requirements)
    _log(f"installing {requirements.name} with {'uv' if uv else 'pip'}")
    for index, commands in enumerate(attempts):
        try:
            for cmd in commands:
                subprocess.run(cmd, check=True)
            return
        except (OSError, subprocess.CalledProcessError) as error:
            if index == len(attempts) - 1:
                raise
            nxt = "uv without its cache" if index == 0 else "the venv's pip"
            _log(f"install failed ({error}); retrying with {nxt}. If uv's cache is not writable, fix its "
                 "ownership (sudo chown -R \"$USER\" ~/.cache/uv) or run `uv cache clean`.")


def ensure_venv(venv: Path = VENV_DIR, requirements: Path = REQUIREMENTS, uv: str | None = None) -> Path:
    """Create/update the environment if needed; return its interpreter."""
    uv = uv if uv is not None else shutil.which("uv")
    py = venv_python(venv)
    if not py.exists():
        _remove_venv(venv)  # half-created or from another platform: start over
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
