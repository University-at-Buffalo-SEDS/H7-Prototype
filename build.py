#!/usr/bin/env python3
"""
Build, flash and package helper for the H7 Prototype (STM32H735 + HyperFlash).

The LaunchCore bootloader lives in internal flash (0x08000000); the application
executes in place from HyperFlash slots A/B (0x90040000 / 0x91040000). The
ST-Link cannot program HyperFlash, so a full flash is two stages:

  1. bootloader: SWD (STM32_Programmer_CLI) writes H7-PrototypeBootloader.bin
     to 0x08000000, erases the LaunchCore metadata sectors so the bootloader
     stays in recovery, and resets the MCU.
  2. app: the slot-A image is streamed to the bootloader's recovery protocol
     (LCRP, USART2 at 115200) over the ST-Link V3 virtual COM port. The
     bootloader writes HyperFlash, validates CRC32 + SHA-256 and boots it.

Examples
  ./build.py build                          # Debug build, everything
  ./build.py build --release --app-version 1.2.0 --encryption
  ./build.py build --flight --encryption --signing-key ~/h7-keys/signing.key \
                   --key-file ~/h7-keys/e2e.key  # docs/flight-keys.md
  ./build.py keygen --output ~/h7-keys/signing.key
  ./build.py protect --profile wrp --bor-level 3  # dry run: prints the option-byte plan
  ./build.py symbols                        # bring-up variables: addresses + read commands
  ./build.py decode bootinfo dump.txt       # decode memory read back with STM32_Programmer_CLI
  ./build.py flash                          # build + bootloader + app
  ./build.py flash --stage app --no-build   # re-install only the app
  ./build.py flash --stage bootloader --erase-persist
  ./build.py ota --port /dev/cu.usbmodem1201 # USB OTA via the h7-ui tool
  ./build.py package --release              # re-run mkpackage
  ./build.py test
  ./build.py clean
"""
from __future__ import annotations

import argparse
import glob
import os
import re
import shlex
import shutil
import stat
import struct
import subprocess
import sys
import time
from dataclasses import dataclass, field
from pathlib import Path
from typing import Optional

REPO_ROOT = Path(__file__).resolve().parent
TOOLS_DIR = REPO_ROOT / "tools"
sys.path.insert(0, str(TOOLS_DIR))

import bringup  # noqa: E402
import flight_keys  # noqa: E402
import option_bytes  # noqa: E402
import stlink  # noqa: E402
import venv_bootstrap  # noqa: E402
from lc_formats import FormatError, parse_image_header  # noqa: E402

PROJECT = "H7-Prototype"
BOOTLOADER_BIN = f"{PROJECT}Bootloader.bin"
BOOTLOADER_ELF = f"{PROJECT}Bootloader.elf"
APP_ELF = f"{PROJECT}.elf"
APP_SLOT_B_ELF = f"{PROJECT}-slotB.elf"
SLOT_A_IMAGE = f"{PROJECT}.slotA.launchcore.img"
SLOT_B_IMAGE = f"{PROJECT}.slotB.launchcore.img"
BOOTLOADER_BUNDLE = f"{PROJECT}.bootloader.lcbundle"
PACKAGE = f"{PROJECT}.h7fw"
ARTIFACTS = (BOOTLOADER_ELF, BOOTLOADER_BIN, APP_ELF, APP_SLOT_B_ELF, SLOT_A_IMAGE,
             SLOT_B_IMAGE, BOOTLOADER_BUNDLE, PACKAGE)

DEVICE_ID = stlink.STM32H735_DEVICE_ID
CUBECLT_GCC_GLOB = "/opt/ST/STM32CubeCLT_*/GNU-tools-for-STM32/bin"
UI_BINARY = REPO_ROOT / "ui" / "target" / "release" / ("h7-ui.exe" if os.name == "nt" else "h7-ui")

# Rollback test images (--test-crash-after-ms) must reset before the earliest
# link-up confirm, BOOT_CONFIRM_LINK_MIN_MS in App/Inc/boot_confirm.h.
TEST_CRASH_MIN_MS = 1000
TEST_CRASH_MAX_MS = 5000

PERSIST_CONTENTS = ("the persistent store (LaunchCore persistent records and board settings "
                    "such as calibration)")


# ---------------------------------------------------------------------------
# UI / errors
# ---------------------------------------------------------------------------

def _supports_unicode() -> bool:
    return "utf" in (sys.stdout.encoding or "").lower() and sys.stdout.isatty()


@dataclass(frozen=True)
class UI:
    emoji: str = "auto"  # auto | on | off

    def sym(self, kind: str) -> str:
        if self.emoji == "on" or (self.emoji == "auto" and _supports_unicode()):
            return {"ok": "✅", "warn": "⚠️ ", "err": "❌", "run": "▶️ ",
                    "info": "ℹ️ ", "step": "\U0001f449"}.get(kind, "*")
        return {"ok": "[OK]", "warn": "[WARN]", "err": "[ERR]", "run": "[RUN]",
                "info": "[INFO]", "step": "[NEXT]"}.get(kind, "[*]")

    def say(self, kind: str, msg: str) -> None:
        print(f"{self.sym(kind)} {msg}", flush=True)


class FriendlyError(RuntimeError):
    pass


def die(ui: UI, msg: str, code: int = 2) -> None:
    ui.say("err", msg)
    raise SystemExit(code)


def which(cmd: str) -> Optional[str]:
    return shutil.which(cmd)


def run(ui: UI, cmd: list[str], cwd: Optional[Path] = None, env: Optional[dict] = None,
        what: Optional[str] = None) -> None:
    ui.say("run", " ".join(shlex.quote(str(c)) for c in cmd))
    try:
        subprocess.run([str(c) for c in cmd], check=True, cwd=str(cwd) if cwd else None, env=env)
    except FileNotFoundError:
        raise FriendlyError(f"Command not found: {cmd[0]}\nMake sure it is installed and on PATH.")
    except subprocess.CalledProcessError as error:
        raise FriendlyError(f"{what or Path(str(cmd[0])).name} failed (exit {error.returncode}). "
                            "See the output above.")


# ---------------------------------------------------------------------------
# board_config.h (literal macros only)
# ---------------------------------------------------------------------------

def board_config_path(repo_root: Path = REPO_ROOT) -> Path:
    return repo_root / "Bootloader" / "board_config.h"


def board_macro(text: str, name: str) -> int:
    found = re.findall(rf"(?m)^[ \t]*#define[ \t]+{re.escape(name)}[ \t]+"
                       rf"(0x[0-9A-Fa-f]+|[0-9]+)[uUlL]*[ \t]*(?:/[/*].*)?$", text)
    if len(found) != 1:
        raise FriendlyError(f"board_config.h must define {name} exactly once as a literal "
                            f"(found {len(found)}).")
    return int(found[0], 0)


@dataclass(frozen=True)
class BoardLayout:
    flash_base: int
    flash_size: int
    sector_bytes: int
    bootloader_size: int
    metadata_bases: tuple[int, int]
    metadata_bytes: int
    persist_base: int
    persist_size: int
    slot_a_base: int
    slot_a_size: int
    slot_b_base: int

    def sectors(self, base: int, size: int) -> list[int]:
        if (base < self.flash_base or base + size > self.flash_base + self.flash_size or
                (base - self.flash_base) % self.sector_bytes or size % self.sector_bytes or size <= 0):
            raise FriendlyError(f"Region 0x{base:08X}+0x{size:X} is not whole internal flash "
                                "sectors: check board_config.h")
        first = (base - self.flash_base) // self.sector_bytes
        return list(range(first, first + size // self.sector_bytes))

    @property
    def metadata_sectors(self) -> list[int]:
        return sorted({s for base in self.metadata_bases for s in self.sectors(base, self.metadata_bytes)})

    @property
    def persist_sectors(self) -> list[int]:
        return self.sectors(self.persist_base, self.persist_size)

    @property
    def bootloader_sectors(self) -> list[int]:
        return self.sectors(self.flash_base, self.bootloader_size)


def load_board_layout(path: Optional[Path] = None) -> BoardLayout:
    path = path or board_config_path()
    try:
        text = path.read_text(encoding="utf-8")
    except OSError as error:
        raise FriendlyError(f"Cannot read {path}: {error}")
    m = lambda name: board_macro(text, name)  # noqa: E731
    layout = BoardLayout(
        flash_base=m("LAUNCHCORE_INTERNAL_FLASH_BASE"),
        flash_size=m("LAUNCHCORE_INTERNAL_FLASH_SIZE"),
        sector_bytes=m("BOARD_INTERNAL_SECTOR_BYTES"),
        bootloader_size=m("LAUNCHCORE_BOOTLOADER_SIZE"),
        metadata_bases=(m("BOARD_METADATA0_BASE"), m("BOARD_METADATA1_BASE")),
        metadata_bytes=m("BOARD_METADATA_BYTES"),
        persist_base=m("BOARD_PERSIST_BASE"),
        persist_size=m("BOARD_PERSIST_SIZE"),
        slot_a_base=m("BOARD_SLOT_A_BASE"),
        slot_a_size=m("BOARD_SLOT_A_SIZE"),
        slot_b_base=m("BOARD_SLOT_B_BASE"),
    )
    # Validate every region now so mistakes fail before touching hardware.
    overlap = set(layout.bootloader_sectors) & (set(layout.metadata_sectors) | set(layout.persist_sectors))
    if overlap or set(layout.metadata_sectors) & set(layout.persist_sectors):
        raise FriendlyError("board_config.h regions overlap (bootloader/metadata/persist)")
    return layout


# ---------------------------------------------------------------------------
# Build
# ---------------------------------------------------------------------------

@dataclass
class BuildOptions:
    build_type: str = "Debug"
    encryption: bool = False
    key_file: Optional[Path] = None
    app_version: Optional[str] = None
    bootloader_version: Optional[int] = None
    signing_key: Optional[Path] = None
    sedsnet_ref: str = "main"
    watchdog: bool = True
    test_crash_after_ms: int = 0
    generator: str = "Ninja"
    toolchain: Optional[Path] = None
    repo_root: Path = REPO_ROOT
    flight: bool = False

    @property
    def build_dir(self) -> Path:
        return self.repo_root / "build" / ("Flight" if self.flight else self.build_type)

    @property
    def toolchain_file(self) -> Path:
        return self.toolchain or (self.repo_root / "cmake" / "gcc-arm-none-eabi.cmake")


def build_type_from_args(args: argparse.Namespace) -> str:
    """CMAKE_BUILD_TYPE: flight builds are Release builds."""
    return "Release" if getattr(args, "release", False) or getattr(args, "flight", False) else "Debug"


def build_dir_name(args: argparse.Namespace) -> str:
    """build/<name>: Flight builds get their own directory (it holds flight key material)."""
    return "Flight" if getattr(args, "flight", False) else build_type_from_args(args)


def mode_flag(build_dir: Path) -> str:
    """The build.py flag that selects build_dir, for hints."""
    return {"Release": " --release", "Flight": " --flight"}.get(build_dir.name, "")


def _abs(path: Optional[str]) -> Optional[Path]:
    return Path(path).expanduser().resolve() if path else None


def options_from_args(args: argparse.Namespace) -> BuildOptions:
    app_version = getattr(args, "app_version", None)
    if app_version is not None and not re.fullmatch(r"\d+\.\d+\.\d+", app_version):
        raise FriendlyError(f"--app-version {app_version!r} must be MAJOR.MINOR.PATCH (e.g. 1.2.3)")
    bl_version = getattr(args, "bootloader_version", None)
    if bl_version is not None and bl_version < 2:
        raise FriendlyError("--bootloader-version must be an integer >= 2")
    crash_ms = getattr(args, "test_crash_after_ms", None) or 0
    if crash_ms and not TEST_CRASH_MIN_MS <= crash_ms < TEST_CRASH_MAX_MS:
        raise FriendlyError(f"--test-crash-after-ms must be {TEST_CRASH_MIN_MS}..{TEST_CRASH_MAX_MS - 1} "
                            "(before the earliest link-up confirm)")
    if crash_ms and getattr(args, "flight", False):
        raise FriendlyError("--test-crash-after-ms makes a rollback test image; never in a flight build")
    key_file = _abs(getattr(args, "key_file", None))
    if key_file is not None and not getattr(args, "encryption", False):
        raise FriendlyError("--key-file only applies with --encryption")
    opts = BuildOptions(
        build_type=build_type_from_args(args),
        encryption=bool(getattr(args, "encryption", False)),
        key_file=key_file,
        app_version=app_version,
        bootloader_version=bl_version,
        signing_key=_abs(getattr(args, "signing_key", None)),
        sedsnet_ref=getattr(args, "sedsnet_ref", None) or "main",
        watchdog=not getattr(args, "no_watchdog", False),
        generator=getattr(args, "generator", "Ninja") or "Ninja",
        toolchain=_abs(getattr(args, "toolchain", None)),
        flight=bool(getattr(args, "flight", False)),
        test_crash_after_ms=crash_ms,
    )
    for label, path in (("--key-file", opts.key_file), ("--signing-key", opts.signing_key)):
        if path is not None and not path.is_file():
            raise FriendlyError(f"{label} {path} does not exist")
    return opts


def configure_command(opts: BuildOptions) -> list[str]:
    cmd = [
        "cmake", "-S", str(opts.repo_root), "-B", str(opts.build_dir), "-G", opts.generator,
        f"-DCMAKE_TOOLCHAIN_FILE={opts.toolchain_file}",
        f"-DCMAKE_BUILD_TYPE={opts.build_type}",
        "-DCMAKE_EXPORT_COMPILE_COMMANDS=ON",
        f"-DH7_ENABLE_ENCRYPTION={'ON' if opts.encryption else 'OFF'}",
        f"-DENABLE_BOARD_WATCHDOG={'ON' if opts.watchdog else 'OFF'}",
        f"-DSEDSNET_GIT_REF={opts.sedsnet_ref}",
        f"-DH7_FLIGHT_BUILD={'ON' if opts.flight else 'OFF'}",
        # Always explicit, so a rollback test image never lingers in the cache.
        f"-DH7_TEST_CRASH_AFTER_MS={opts.test_crash_after_ms}",
        # CMake's packaging/signing steps run with the same (venv) interpreter.
        f"-DPython3_EXECUTABLE={sys.executable}",
    ]
    # Unset options keep CMake's default (or the value already in the cache).
    if opts.key_file is not None:
        cmd.append(f"-DH7_ENCRYPTION_KEY_FILE={opts.key_file}")
    if opts.app_version is not None:
        cmd.append(f"-DLAUNCHCORE_APP_VERSION={opts.app_version}")
    if opts.bootloader_version is not None:
        cmd.append(f"-DH7_BOOTLOADER_VERSION={opts.bootloader_version}")
    if opts.signing_key is not None:
        cmd.append(f"-DH7_BOOTLOADER_SIGNING_KEY_FILE={opts.signing_key}")
    return cmd


def build_command(opts: BuildOptions) -> list[str]:
    return ["cmake", "--build", str(opts.build_dir), "--parallel"]


def ensure_toolchain_on_path(ui: UI, env: Optional[dict] = None) -> None:
    """Add the STM32CubeCLT GNU tools to PATH when arm-none-eabi-gcc is missing."""
    env = os.environ if env is None else env
    if shutil.which("arm-none-eabi-gcc", path=env.get("PATH")):
        return
    candidates = sorted(glob.glob(CUBECLT_GCC_GLOB),
                        key=lambda p: tuple(int(n) for n in re.findall(r"\d+", p)), reverse=True)
    for candidate in candidates:
        if (Path(candidate) / "arm-none-eabi-gcc").exists():
            env["PATH"] = candidate + os.pathsep + env.get("PATH", "")
            ui.say("info", f"Using ARM toolchain from {candidate}")
            return
    raise FriendlyError("arm-none-eabi-gcc not found. Install the Arm GNU toolchain or "
                        "STM32CubeCLT (expected under /opt/ST/STM32CubeCLT_*/GNU-tools-for-STM32/bin).")


def cache_value(build_dir: Path, key: str) -> Optional[str]:
    cache = build_dir / "CMakeCache.txt"
    if not cache.is_file():
        return None
    for line in cache.read_text(encoding="utf-8", errors="replace").splitlines():
        if line.startswith(f"{key}:"):
            return line.split("=", 1)[1] if "=" in line else None
    return None


def check_flight_options(ui: UI, opts: BuildOptions) -> list:
    """Flight builds: refuse dev keys, keys inside the repo, loose permissions (docs/flight-keys.md)."""
    if not opts.flight:
        return []
    if opts.watchdog is False:
        raise FriendlyError("--no-watchdog is a diagnostic option; a flight build keeps IWDG1 on.")
    try:
        keys = flight_keys.check_flight_keys(opts.signing_key, opts.key_file, opts.encryption, opts.repo_root)
    except flight_keys.KeyPolicyError as error:
        raise FriendlyError(str(error))
    for key in keys:
        ui.say("ok", f"Flight {key.label}: {key.path} (fingerprint {key.short})")
    if not opts.encryption:
        ui.say("warn", "Flight build without --encryption: the SEDSnet link is not end-to-end encrypted.")
    return keys


def make_private_dir(path: Path) -> None:
    path.mkdir(parents=True, exist_ok=True)
    if os.name == "posix":
        path.chmod(0o700)


def flight_post_checks(ui: UI, opts: BuildOptions, keys: list, runner=None) -> None:
    """After a flight build: the cache uses the checked keys, no artifact carries a
    development key, and the bootloader bundle verifies with the flight signing key."""
    runner = runner or subprocess.run
    build_dir = opts.build_dir
    expected = {"H7_FLIGHT_BUILD": "ON", "CMAKE_BUILD_TYPE": "Release"}
    for key in keys:
        name = "H7_BOOTLOADER_SIGNING_KEY_FILE" if key.label.startswith("bootloader") else "H7_ENCRYPTION_KEY_FILE"
        expected[name] = str(key.path)
    for name, value in expected.items():
        actual = cache_value(build_dir, name)
        same = actual is not None and (actual == value or (value.startswith("/") and
                                                           Path(actual).resolve() == Path(value)))
        if not same:
            raise FriendlyError(f"Flight build check: {name} in {build_dir / 'CMakeCache.txt'} is {actual!r}, "
                                f"expected {value!r}. Delete {build_dir} and rebuild.")
    dev_keys = {}
    for name in flight_keys.DEV_KEY_NAMES:
        path = opts.repo_root / "config" / name
        if path.is_file():
            dev_keys[name] = flight_keys.key_bytes(path)
    blobs = {name: (build_dir / name).read_bytes()
             for name in (BOOTLOADER_BIN, SLOT_A_IMAGE, SLOT_B_IMAGE, BOOTLOADER_BUNDLE)
             if (build_dir / name).is_file()}
    if len(blobs) != 4:
        raise FriendlyError(f"Flight build check: missing artifacts in {build_dir}")
    hits = flight_keys.scan_for_keys(blobs, dev_keys)
    if hits:
        raise FriendlyError("Flight build check: development key bytes found in " + ", ".join(hits))
    signing = next(key for key in keys if key.label.startswith("bootloader"))
    verify = [sys.executable, str(launchcore_dir(build_dir) / "tools" / "sign_bootloader.py"), "verify",
              "--key-file", str(signing.path), "--bundle", str(build_dir / BOOTLOADER_BUNDLE)]
    result = runner(verify, capture_output=True, text=True)
    if result.returncode != 0:
        raise FriendlyError("Flight build check: the bootloader bundle does not verify with the flight "
                            "signing key.\n" + ((result.stdout or "") + (result.stderr or "")).strip())
    make_private_dir(build_dir)
    ui.say("ok", "Flight checks passed: flight keys in the cache, no development key in any artifact, "
                 "bundle signature verified with the flight signing key.")
    ui.say("warn", f"{build_dir} holds the flight keys (generated sources and binaries): keep it private "
                   "and remove it with ./build.py clean --flight when done.")


def do_build(ui: UI, opts: BuildOptions) -> Path:
    for tool in ("cmake", "ninja" if opts.generator == "Ninja" else None):
        if tool and which(tool) is None:
            raise FriendlyError(f"{tool} not found on PATH.")
    if not opts.toolchain_file.is_file():
        raise FriendlyError(f"Toolchain file not found: {opts.toolchain_file}\n"
                            "Pass --toolchain <file> to override.")
    keys = check_flight_options(ui, opts)
    ensure_toolchain_on_path(ui)
    if opts.flight:
        make_private_dir(opts.build_dir)
    else:
        opts.build_dir.mkdir(parents=True, exist_ok=True)
    run(ui, configure_command(opts), cwd=opts.repo_root, what="CMake configure")
    run(ui, build_command(opts), cwd=opts.repo_root, what="Build")
    summarize_build(ui, opts.build_dir)
    if opts.flight:
        flight_post_checks(ui, opts, keys)
    return opts.build_dir


def summarize_build(ui: UI, build_dir: Path) -> None:
    settings = [(key, cache_value(build_dir, key)) for key in (
        "LAUNCHCORE_APP_VERSION", "H7_BOOTLOADER_VERSION", "H7_ENABLE_ENCRYPTION",
        "ENABLE_BOARD_WATCHDOG", "SEDSNET_GIT_REF", "H7_FLIGHT_BUILD", "H7_TEST_CRASH_AFTER_MS")]
    shown = ", ".join(f"{k}={v}" for k, v in settings if v is not None)
    if shown:
        ui.say("info", f"Configuration: {shown}")
    crash = cache_value(build_dir, "H7_TEST_CRASH_AFTER_MS")
    if crash not in (None, "0"):
        ui.say("warn", f"ROLLBACK TEST IMAGE: the application resets itself {crash} ms after boot and never "
                       "confirms. Install it only over OTA to the inactive slot (docs/bringup.md).")
    missing = []
    for name in ARTIFACTS:
        path = build_dir / name
        if path.is_file():
            ui.say("ok", f"{path.relative_to(REPO_ROOT) if path.is_relative_to(REPO_ROOT) else path}"
                         f"  ({path.stat().st_size:,} bytes)")
        else:
            missing.append(name)
    if missing:
        ui.say("warn", "Not produced by this build: " + ", ".join(missing))


def require_artifact(build_dir: Path, name: str, hint: str = "Run ./build.py build first.") -> Path:
    path = build_dir / name
    if not path.is_file():
        raise FriendlyError(f"Missing build artifact {path}\n{hint}")
    return path


# ---------------------------------------------------------------------------
# Flash
# ---------------------------------------------------------------------------

def require_cli(explicit: Optional[str]) -> str:
    cli = stlink.find_programmer_cli(explicit)
    if cli is None:
        raise FriendlyError(
            "STM32_Programmer_CLI not found.\nInstall STM32CubeProgrammer or STM32CubeCLT, then add "
            "it to PATH, set STM32_PROGRAMMER_CLI, or pass --stm32prog-cli /path/to/STM32_Programmer_CLI.")
    if not (os.path.isfile(cli) or which(cli)):
        raise FriendlyError(f"STM32_Programmer_CLI not found at {cli}")
    return cli


def verify_stm32_target(ui: UI, cli: str, connect: str, runner=None) -> None:
    """Refuse to flash anything but an STM32H735 (device ID 0x483)."""
    runner = runner or subprocess.run
    ui.say("run", " ".join(shlex.quote(c) for c in stlink.probe_command(cli, connect)))
    try:
        device_id, output = stlink.probe_device_id(cli, connect, runner=runner)
    except (OSError, subprocess.SubprocessError) as error:
        raise FriendlyError(f"Could not run STM32_Programmer_CLI: {error}")
    if device_id != DEVICE_ID:
        actual = f"0x{device_id:03X}" if device_id is not None else "no device"
        tail = "\n".join(output.strip().splitlines()[-6:])
        raise FriendlyError(
            f"Refusing to flash: expected STM32H735 (device ID 0x{DEVICE_ID:03X}), found {actual}.\n"
            "Check the ST-Link USB cable, the SWD wiring and target power. If the app holds the "
            "debug port, try --stm32prog-connect \"port=SWD mode=UR reset=HWrst\".\n" + tail)
    ui.say("ok", f"Connected to STM32H735 (device ID 0x{DEVICE_ID:03X})")


def bootloader_erase_sectors(layout: BoardLayout, erase_persist: bool) -> list[int]:
    sectors = list(layout.metadata_sectors)
    if erase_persist:
        sectors += layout.persist_sectors
    return sorted(set(sectors))


def flash_bootloader(ui: UI, build_dir: Path, layout: BoardLayout, cli: str, connect: str,
                     erase_persist: bool, runner=None) -> None:
    bin_path = require_artifact(build_dir, BOOTLOADER_BIN)
    size = bin_path.stat().st_size
    if size == 0 or size > layout.bootloader_size:
        raise FriendlyError(f"{BOOTLOADER_BIN} is {size} bytes; the bootloader region holds "
                            f"{layout.bootloader_size}.")
    verify_stm32_target(ui, cli, connect, runner=runner)
    sectors = bootloader_erase_sectors(layout, erase_persist)
    ui.say("info", f"Erasing LaunchCore metadata (sectors "
                   f"{', '.join(map(str, layout.metadata_sectors))}) so the bootloader enters recovery.")
    if erase_persist:
        ui.say("warn", f"Also erasing {PERSIST_CONTENTS} at 0x{layout.persist_base:08X} (sectors "
                       f"{', '.join(map(str, layout.persist_sectors))}).")
    run(ui, stlink.program_command(cli, connect, bin_path, layout.flash_base, sectors, reset=True),
        what="STM32_Programmer_CLI")
    ui.say("ok", f"Bootloader programmed at 0x{layout.flash_base:08X} and verified; target reset.")


def pyserial_available() -> bool:
    try:
        import serial  # noqa: F401
        from serial.tools import list_ports  # noqa: F401
        return True
    except ImportError:
        return False


def resolve_vcp_port(explicit: Optional[str], comports=None) -> str:
    if explicit:
        return explicit
    if comports is None and not pyserial_available():
        raise FriendlyError("pyserial is missing: run without --no-venv (build.py installs it into .venv), "
                            "or python3 -m pip install pyserial")
    ports = stlink.detect_vcp_ports(comports)
    if not ports:
        raise FriendlyError(
            "No ST-Link V3 virtual COM port found. Connect the ST-Link (VCP wired to the board's "
            "P5/P6 USART2 header) or pass --port /dev/cu.usbmodemXXXX.")
    if len(ports) > 1:
        raise FriendlyError("Several ST-Link V3 VCPs found: " + ", ".join(ports) +
                            "\nPass --port to choose one.")
    return ports[0]


def launchcore_dir(build_dir: Path) -> Path:
    """LaunchCore checkout CMake fetched into this build directory."""
    return build_dir / "_deps" / "sedslaunchcore-src"


def launchcore_recover_script(build_dir: Path) -> Path:
    script = launchcore_dir(build_dir) / "tools" / "launchcore_recover.py"
    if not script.is_file():
        raise FriendlyError(
            f"LaunchCore's recovery client {script} is missing: the {build_dir.name} build directory "
            "has not been configured. Run ./build.py build" + mode_flag(build_dir) + " first.")
    return script


def recover_command(script: Path, port: str, image: Path, slot_base: int, wait: float,
                    reset_cmd: Optional[list[str]] = None, baud: int = 115200) -> list[str]:
    cmd = [sys.executable, str(script), port, str(image), "--slot-base", f"0x{slot_base:08X}",
           "--baud", str(baud), "--wait-for-bootloader", f"{wait:g}"]
    if reset_cmd:
        cmd += ["--reset-command", shlex.join(reset_cmd)]
    return cmd


def flash_app(ui: UI, build_dir: Path, layout: BoardLayout, port: Optional[str],
              cli: Optional[str], connect: str, wait: float, manual_reset: bool) -> None:
    image_path = require_artifact(build_dir, SLOT_A_IMAGE)
    script = launchcore_recover_script(build_dir)
    image = image_path.read_bytes()
    try:
        header = parse_image_header(image)
    except FormatError as error:
        raise FriendlyError(f"{SLOT_A_IMAGE}: {error}")
    if header.slot_base_addr != layout.slot_a_base:
        raise FriendlyError(f"{SLOT_A_IMAGE} is linked for 0x{header.slot_base_addr:08X}; recovery "
                            f"installs slot A (0x{layout.slot_a_base:08X}).")
    if len(image) > layout.slot_a_size:
        raise FriendlyError(f"{SLOT_A_IMAGE} ({len(image)} bytes) exceeds slot A "
                            f"({layout.slot_a_size} bytes).")
    if not pyserial_available():
        raise FriendlyError("pyserial is missing: run without --no-venv (build.py installs it into .venv), "
                            "or python3 -m pip install pyserial")
    vcp = resolve_vcp_port(port)
    reset_cmd = None
    if cli is not None and not manual_reset:
        reset_cmd = stlink.reset_command(cli, connect)
        ui.say("info", "The target is reset over SWD while the recovery client polls the VCP.")
    else:
        ui.say("step", f"Press the board's RESET button now (waiting up to {wait:g} s).")
    ui.say("info", f"Streaming {SLOT_A_IMAGE} v{header.version} ({len(image):,} bytes) over {vcp} "
                   "(115200 baud: about 11 KiB/s).")
    try:
        run(ui, recover_command(script, vcp, image_path, layout.slot_a_base, wait, reset_cmd),
            what="Recovery upload")
    except FriendlyError as error:
        raise FriendlyError(
            f"{error}\nPossible fixes:\n"
            "- Make sure the bootloader is flashed: ./build.py flash --stage bootloader\n"
            "- Check that the ST-Link VCP is wired to the board's USART2 header (P5/P6) and that no "
            "other program (serial monitor) has the port open.\n"
            "- Retry with --manual-reset and press RESET when prompted.")
    ui.say("ok", "Application installed in slot A; the board is booting it.")


def persist_choice(args: argparse.Namespace) -> bool:
    return bool(getattr(args, "erase_persist", False)) and not getattr(args, "keep_persist", False)


def do_flash(ui: UI, args: argparse.Namespace) -> None:
    opts = options_from_args(args)
    stage = args.stage
    erase_persist = persist_choice(args)
    if stage == "app" and erase_persist:
        raise FriendlyError("--erase-persist needs SWD: use --stage bootloader or --stage all.")
    layout = load_board_layout()
    if not args.no_build:
        do_build(ui, opts)
    build_dir = opts.build_dir
    if not build_dir.is_dir():
        raise FriendlyError(f"{build_dir} does not exist. Run ./build.py build first.")

    cli: Optional[str] = None
    if stage in ("all", "bootloader"):
        cli = require_cli(args.stm32prog_cli)
        ui.say("info", f"Stage 1/2: bootloader over SWD ({cli})" if stage == "all"
               else f"Bootloader over SWD ({cli})")
        flash_bootloader(ui, build_dir, layout, cli, args.stm32prog_connect, erase_persist)
        if stage == "bootloader":
            ui.say("step", "The bootloader is waiting in recovery (metadata erased). Install the app "
                           "with: ./build.py flash --stage app --no-build" + mode_flag(build_dir))
            return
        time.sleep(0.5)  # let the bootloader start its recovery loop
    if stage in ("all", "app"):
        if cli is None and not args.manual_reset:
            cli = stlink.find_programmer_cli(args.stm32prog_cli)
            if cli is None:
                ui.say("warn", "STM32_Programmer_CLI not found; you will need to reset the board by hand.")
        if stage == "all":
            ui.say("info", "Stage 2/2: application over the bootloader recovery link")
        flash_app(ui, build_dir, layout, args.port, cli, args.stm32prog_connect, args.wait,
                  args.manual_reset)
        ui.say("step", "Done. Later updates can go over USB: ./build.py ota --port <usb device>")


# ---------------------------------------------------------------------------
# OTA / package / clean / test
# ---------------------------------------------------------------------------

def ota_command(ui_binary: Path, port: str, package: Path, encrypt: bool,
                key_file: Optional[Path], bootloader: bool = False) -> list[str]:
    cmd = [str(ui_binary), "ota", "--port", port, str(package)]
    if bootloader:
        cmd.append("--bootloader")
    if encrypt:
        cmd.append("--encrypt")
    if key_file is not None:
        cmd += ["--key-file", str(key_file)]
    return cmd


def ensure_ui_binary(ui: UI) -> Path:
    if UI_BINARY.is_file():
        return UI_BINARY
    manifest = REPO_ROOT / "ui" / "Cargo.toml"
    if not manifest.is_file():
        raise FriendlyError(f"{UI_BINARY} is missing and {manifest} does not exist.")
    if which("cargo") is None:
        raise FriendlyError("cargo not found; install Rust (https://rustup.rs) to build the h7-ui tool.")
    run(ui, ["cargo", "build", "--release", "--manifest-path", str(manifest)], cwd=REPO_ROOT / "ui",
        what="cargo build")
    if not UI_BINARY.is_file():
        raise FriendlyError(f"cargo finished but {UI_BINARY} was not produced.")
    return UI_BINARY


def do_ota(ui: UI, args: argparse.Namespace) -> None:
    build_dir = REPO_ROOT / "build" / build_dir_name(args)
    package = Path(args.file).expanduser().resolve() if args.file else build_dir / PACKAGE
    if not package.is_file():
        raise FriendlyError(f"{package} not found. Run ./build.py build{mode_flag(build_dir)} or pass a file.")
    key_file = _abs(args.key_file)
    if key_file is not None and not key_file.is_file():
        raise FriendlyError(f"--key-file {key_file} does not exist")
    binary = ensure_ui_binary(ui)
    if args.bootloader:
        ui.say("warn", "Bootloader update: keep the ST-Link attached and the supply stable "
                       "(docs/bringup.md, step g).")
    run(ui, ota_command(binary, args.port, package, args.encrypt, key_file, args.bootloader),
        what="h7-ui ota")
    ui.say("ok", "OTA finished.")


def package_command(build_dir: Path, app_version: str, bootloader_version: int,
                    output: Path, with_bundle: bool) -> list[str]:
    cmd = [sys.executable, str(TOOLS_DIR / "mkpackage.py"),
           "--slot-a", str(build_dir / SLOT_A_IMAGE), "--slot-b", str(build_dir / SLOT_B_IMAGE)]
    if with_bundle:
        cmd += ["--bootloader-bundle", str(build_dir / BOOTLOADER_BUNDLE)]
    cmd += ["--app-version", app_version, "--bootloader-version", str(bootloader_version),
            "--output", str(output)]
    return cmd


def do_package(ui: UI, args: argparse.Namespace) -> None:
    build_dir = REPO_ROOT / "build" / build_dir_name(args)
    slot_a = require_artifact(build_dir, SLOT_A_IMAGE)
    require_artifact(build_dir, SLOT_B_IMAGE)
    try:
        app_version = parse_image_header(slot_a.read_bytes(), verify_payload=False).version
    except FormatError as error:
        raise FriendlyError(f"{SLOT_A_IMAGE}: {error}")
    bundle = build_dir / BOOTLOADER_BUNDLE
    bl_version = None
    if bundle.is_file():
        data = bundle.read_bytes()
        if len(data) >= 24:
            bl_version = struct.unpack_from("<I", data, 20)[0]
    else:
        ui.say("warn", f"{BOOTLOADER_BUNDLE} not found; packaging without a bootloader update.")
    if bl_version is None:
        cached = cache_value(build_dir, "H7_BOOTLOADER_VERSION")
        bl_version = int(cached) if cached and cached.isdigit() else 2
    output = Path(args.output).resolve() if args.output else build_dir / PACKAGE
    run(ui, package_command(build_dir, app_version, bl_version, output, bundle.is_file()),
        what="mkpackage")
    ui.say("ok", f"Package: {output}")


def clean_target(repo_root: Path, build_type: Optional[str]) -> Path:
    build_root = repo_root / "build"
    target = build_root / build_type if build_type else build_root
    for path in (build_root, target):
        if path.is_symlink():
            raise FriendlyError(f"Refusing to clean through a symbolic link: {path}")
    return target


def do_clean(ui: UI, args: argparse.Namespace) -> None:
    if getattr(args, "venv", False):
        venv = venv_bootstrap.VENV_DIR
        if venv.is_symlink():
            raise FriendlyError(f"Refusing to remove a symbolic link: {venv}")
        if venv.exists():
            shutil.rmtree(venv)
            ui.say("ok", f"Removed {venv}")
        else:
            ui.say("info", "No .venv to remove")
        return
    build_type = build_dir_name(args) if (args.release or args.debug or getattr(args, "flight", False)) else None
    target = clean_target(REPO_ROOT, build_type)
    if not target.exists():
        ui.say("info", "Already clean")
        return
    size = sum(f.stat().st_size for f in target.rglob("*") if f.is_file() and not f.is_symlink())
    shutil.rmtree(target)
    ui.say("ok", f"Removed {target} ({size / 1048576:.1f} MiB)")


def do_keygen(ui: UI, args: argparse.Namespace) -> None:
    try:
        key = flight_keys.generate_key_file(Path(args.output), REPO_ROOT)
    except flight_keys.KeyPolicyError as error:
        raise FriendlyError(str(error))
    ui.say("ok", f"Wrote a new 32-byte key to {key.path} (mode 600, fingerprint {key.short}).")
    ui.say("info", "Back it up offline and record the fingerprint (docs/flight-keys.md).")


def parse_decode_args(items: list[str]) -> dict[str, int]:
    registers = {}
    for item in items:
        name, _, value = item.partition("=")
        name = name.strip().upper()
        if name not in option_bytes.REGISTERS or not value:
            raise FriendlyError(f"--decode {item!r}: use REG=0xVALUE with REG one of "
                                + ", ".join(option_bytes.REGISTERS))
        try:
            registers[name] = int(value, 0) & 0xFFFFFFFF
        except ValueError:
            raise FriendlyError(f"--decode {item!r}: {value!r} is not a number")
    return registers


def do_protect(ui: UI, args: argparse.Namespace) -> None:
    """Dry run only: print what an option-byte change would do (docs/flash-protection.md).
    Nothing here connects to a device."""
    if args.apply:
        raise FriendlyError("Applying option bytes is not implemented: this is a proposal "
                            "(docs/flash-protection.md). WRP/RDP 1 need a reviewed apply step; RDP level 2 "
                            "is permanent and needs Rylan's explicit decision.")
    if args.decode:
        registers = parse_decode_args(args.decode)
        for line in option_bytes.describe(registers):
            ui.say("info", line)
        for problem in option_bytes.preflight(registers) if "OPTSR" in registers else []:
            ui.say("warn", f"Would refuse to change protection: {problem}")
        return
    cli = stlink.find_programmer_cli(args.stm32prog_cli) or "STM32_Programmer_CLI"
    try:
        the_plan = option_bytes.plan(args.profile, args.bor_level, args.board or "", cli, args.stm32prog_connect)
    except option_bytes.OptionBytesError as error:
        raise FriendlyError(str(error))
    ui.say("warn", f"DRY RUN ({args.profile}): nothing is sent to the board. Expected end state: "
                   + ", ".join(f"{k}={v}" for k, v in the_plan.expected.items()))
    for warning in the_plan.warnings:
        ui.say("warn", warning)
    for index, step in enumerate(the_plan.steps, 1):
        kind = "WRITE" if step.writes else "read"
        ui.say("step", f"{index}. [{kind}] {step.title}")
        if step.command:
            print("     " + " ".join(shlex.quote(c) for c in step.command))
        if step.note:
            print(f"     ({step.note})")
        if step.confirmation:
            print(f"     confirmation required: type {step.confirmation!r}")


def nm_text(elf: Path, runner=None) -> Optional[str]:
    if not elf.is_file():
        return None
    runner = runner or subprocess.run
    nm = shutil.which("arm-none-eabi-nm") or "arm-none-eabi-nm"
    try:
        result = runner([nm, "-S", str(elf)], capture_output=True, text=True, check=True)
    except (OSError, subprocess.CalledProcessError) as error:
        raise FriendlyError(f"arm-none-eabi-nm failed on {elf}: {error}")
    return result.stdout


def do_symbols(ui: UI, args: argparse.Namespace, runner=None) -> None:
    """Print where the bring-up checklist's values live (docs/bringup.md)."""
    build_dir = REPO_ROOT / "build" / build_dir_name(args)
    if runner is None:
        ensure_toolchain_on_path(ui)
    images = {"bootloader": nm_text(build_dir / BOOTLOADER_ELF, runner), "app": nm_text(build_dir / APP_ELF, runner)}
    if all(text is None for text in images.values()):
        raise FriendlyError(f"No ELFs in {build_dir}. Run ./build.py build{mode_flag(build_dir)} first.")
    cli = stlink.find_programmer_cli(getattr(args, "stm32prog_cli", None)) or "STM32_Programmer_CLI"
    ui.say("info", f"Symbols from {build_dir} (read live with SWD attached; HOTPLUG does not reset or halt).")
    ui.say("info", f"Boot-info block: 0x{bringup.BOOT_INFO_ADDR:08X} ({bringup.BOOT_INFO_SIZE} bytes, written "
                   "by the bootloader before the jump): "
                   + " ".join(bringup.hotplug_read(cli, bringup.BOOT_INFO_ADDR, bringup.BOOT_INFO_SIZE)))
    for image, name, symbol, expect, count in bringup.symbol_rows(images):
        if images[image] is None:
            ui.say("warn", f"{image:10} {name}: {image} ELF missing")
        elif symbol is None:
            ui.say("warn", f"{image:10} {name}: {'not found' if count == 0 else f'{count} definitions'}")
        else:
            offset = bringup.aligned_span(symbol.address, symbol.size)[2]
            ui.say("ok", f"{image:10} {name} @ 0x{symbol.address:08X} ({symbol.size} B): {expect}")
            print("           " + " ".join(bringup.hotplug_read(cli, symbol.address, symbol.size))
                  + (f"   (byte {offset} of the first word, little-endian)" if offset else ""))


def do_decode(ui: UI, args: argparse.Namespace) -> None:
    source = sys.stdin.buffer.read() if args.file == "-" else Path(args.file).read_bytes()
    try:
        fields = bringup.DECODERS[args.kind](bringup.load_dump(source))
    except bringup.DecodeError as error:
        raise FriendlyError(f"{args.kind}: {error}")
    for key, value in fields.items():
        print(f"{key:20} {value}")


def test_command() -> list[str]:
    return [sys.executable, "-m", "unittest", "discover", "-s", "tests", "-p", "test_*.py"]


def do_test(ui: UI, args: argparse.Namespace) -> None:
    if not (REPO_ROOT / "tests").is_dir():
        raise FriendlyError("tests/ directory not found")
    run(ui, test_command(), cwd=REPO_ROOT, what="Unit tests")
    ui.say("ok", "All tests passed.")


# ---------------------------------------------------------------------------
# CLI
# ---------------------------------------------------------------------------

def add_mode(sp: argparse.ArgumentParser) -> None:
    mode = sp.add_mutually_exclusive_group()
    mode.add_argument("--debug", action="store_true", help="Debug build in build/Debug (default).")
    mode.add_argument("--release", action="store_true", help="Release build in build/Release.")
    mode.add_argument("--flight", action="store_true",
                      help="Flight build in build/Flight: Release, keys outside the repository, development "
                           "keys refused (docs/flight-keys.md).")


def add_build_options(sp: argparse.ArgumentParser) -> None:
    add_mode(sp)
    sp.add_argument("--encryption", action="store_true",
                    help="Enable end-to-end encryption (H7_ENABLE_ENCRYPTION=ON).")
    sp.add_argument("--key-file", help="Encryption key file (default config/dev_e2e.key; "
                                       "required outside the repo with --flight --encryption).")
    sp.add_argument("--app-version", help="Application version M.m.p (default 1.0.0).")
    sp.add_argument("--bootloader-version", type=int,
                    help="Bootloader version, integer >= 2 (default 2).")
    sp.add_argument("--signing-key", help="Bootloader HMAC signing key (default "
                                          "config/dev_bootloader_signing.key; required outside the repo "
                                          "with --flight).")
    sp.add_argument("--sedsnet-ref", choices=["main", "dev"], default="main",
                    help="SEDSnet branch (default main).")
    sp.add_argument("--no-watchdog", action="store_true",
                    help="Disable the board watchdog (diagnostic builds).")
    sp.add_argument("--test-crash-after-ms", type=int, metavar="MS",
                    help=f"Bring-up rollback test image: reset MS ({TEST_CRASH_MIN_MS}-{TEST_CRASH_MAX_MS - 1}) "
                         "after boot, before confirming. Refused with --flight.")


def make_parser() -> argparse.ArgumentParser:
    p = argparse.ArgumentParser(prog="build.py", description=__doc__.split("\n\n")[0].strip(),
                                formatter_class=argparse.RawDescriptionHelpFormatter,
                                epilog="Run './build.py <command> -h' for command options.")
    p.add_argument("--trace", action="store_true", help="Show Python tracebacks on errors.")
    p.add_argument("--emoji", choices=["auto", "on", "off"], default="auto")
    p.add_argument("--toolchain", help="CMake toolchain file (default cmake/gcc-arm-none-eabi.cmake).")
    p.add_argument("--generator", default="Ninja", help="CMake generator (default Ninja).")
    p.add_argument("--no-venv", action="store_true",
                   help="Use the current Python instead of the project .venv (also H7_NO_VENV=1).")
    sub = p.add_subparsers(dest="cmd", required=True)

    b = sub.add_parser("build", help="Configure and build everything (bootloader, images, package).")
    add_build_options(b)

    f = sub.add_parser("flash", help="Flash the bootloader over SWD and the app over the recovery link.")
    add_build_options(f)
    f.add_argument("--stage", choices=["all", "bootloader", "app"], default="all",
                   help="all (default) = bootloader then app.")
    f.add_argument("--port", help="ST-Link VCP serial device (auto-detected with pyserial).")
    persist = f.add_mutually_exclusive_group()
    persist.add_argument("--erase-persist", action="store_true",
                         help="Also erase the persistent store (internal sectors 3-4).")
    persist.add_argument("--keep-persist", action="store_true",
                         help="Keep the persistent store (default).")
    f.add_argument("--stm32prog-cli", help="STM32_Programmer_CLI path "
                                           "(default: $STM32_PROGRAMMER_CLI, PATH, standard installs).")
    f.add_argument("--stm32prog-connect", default="port=SWD",
                   help="STM32_Programmer_CLI -c arguments (default \"port=SWD\").")
    f.add_argument("--no-build", action="store_true", help="Flash the existing build without rebuilding.")
    f.add_argument("--wait", type=float, default=30.0,
                   help="Seconds to wait for the bootloader's recovery prompt (default 30).")
    f.add_argument("--manual-reset", action="store_true",
                   help="Do not reset over SWD in the app stage; press RESET when prompted.")

    o = sub.add_parser("ota", help="USB OTA through the h7-ui tool.")
    add_mode(o)
    o.add_argument("--port", required=True, help="Board USB CDC device.")
    o.add_argument("file", nargs="?", help=f"Package (default build/<Debug|Release>/{PACKAGE}).")
    o.add_argument("--encrypt", action="store_true", help="Encrypt the OTA session.")
    o.add_argument("--key-file", help="Encryption key file passed to h7-ui.")
    o.add_argument("--bootloader", action="store_true",
                   help="Install the package's bootloader bundle instead of the application.")

    c = sub.add_parser("clean", help="Remove build/ (or only build/Debug|Release).")
    add_mode(c)
    c.add_argument("--venv", action="store_true", help="Remove the project .venv instead of build output.")
    k = sub.add_parser("keygen", help="Create a random flight key file outside the repository (mode 600).")
    k.add_argument("--output", required=True, help="New key file (must not exist; outside the repository).")
    pr = sub.add_parser("protect", help="Dry run: print the option-byte protection plan "
                                        "(docs/flash-protection.md). Never touches the board.")
    pr.add_argument("--profile", choices=option_bytes.PROFILES, default="wrp",
                    help="wrp = write-protect sector 0; rdp1 = + readout level 1; rdp2 = + PERMANENT level 2.")
    pr.add_argument("--bor-level", type=int, choices=sorted(option_bytes.BOR_THRESHOLDS),
                    help="Also set the brown-out reset level (0-3).")
    pr.add_argument("--board", help="Board name, used in the RDP 2 typed confirmation and backup file names.")
    pr.add_argument("--decode", action="append", metavar="REG=0xVALUE",
                    help="Decode register values read elsewhere (OPTSR, WPSN, PRAR, SCAR, BOOT); repeatable.")
    pr.add_argument("--stm32prog-cli", help="STM32_Programmer_CLI path shown in the plan.")
    pr.add_argument("--stm32prog-connect", default="port=SWD mode=UR",
                    help="Connect arguments shown in the plan (default \"port=SWD mode=UR\").")
    pr.add_argument("--apply", action="store_true", help="Not implemented (refused): see docs/flash-protection.md.")
    sy = sub.add_parser("symbols", help="Bring-up variables: ELF addresses and STM32_Programmer_CLI read "
                                        "commands (prints only; docs/bringup.md).")
    add_mode(sy)
    sy.add_argument("--stm32prog-cli", help="STM32_Programmer_CLI path shown in the commands.")
    de = sub.add_parser("decode", help="Decode memory read back with STM32_Programmer_CLI (-r32 text or raw).")
    de.add_argument("kind", choices=sorted(bringup.DECODERS))
    de.add_argument("file", help="Dump file, or - for stdin.")
    sub.add_parser("test", help="Run the Python unit tests.")
    pk = sub.add_parser("package", help=f"Re-run mkpackage to rebuild {PACKAGE}.")
    add_mode(pk)
    pk.add_argument("--output", help="Output path.")
    return p


def main(argv: Optional[list[str]] = None) -> int:
    args = make_parser().parse_args(argv)
    ui = UI(args.emoji)
    handlers = {"build": lambda: do_build(ui, options_from_args(args)), "flash": lambda: do_flash(ui, args),
                "ota": lambda: do_ota(ui, args), "clean": lambda: do_clean(ui, args),
                "test": lambda: do_test(ui, args), "package": lambda: do_package(ui, args),
                "keygen": lambda: do_keygen(ui, args), "protect": lambda: do_protect(ui, args),
                "symbols": lambda: do_symbols(ui, args), "decode": lambda: do_decode(ui, args)}
    try:
        handlers[args.cmd]()
    except FriendlyError as error:
        if args.trace:
            raise
        die(ui, str(error))
    except KeyboardInterrupt:
        die(ui, "Interrupted.", code=130)
    except Exception as error:  # noqa: BLE001
        if args.trace:
            raise
        die(ui, f"Unexpected error: {type(error).__name__}: {error}\n"
                "Tip: re-run with --trace for a full traceback.")
    return 0


if __name__ == "__main__":
    # Re-run inside <repo>/.venv (created with uv when available) unless --no-venv.
    raise SystemExit(main(venv_bootstrap.ensure_and_reexec(Path(__file__).resolve(), sys.argv[1:])))
