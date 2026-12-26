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
     (LCRP) over the same SWD pins (OpenOCD, tools/swd_link.py), so any
     ST-Link will do; --link uart uses USART2 instead. The bootloader writes HyperFlash, validates CRC32 + SHA-256 (+ the Ed25519
     signature on a signing bootloader) and boots it.
  3. provision (optional): a provisioning record with the vehicle's SEDSnet
     E2E key, stored by the bootloader in internal flash (sector 6).
Both are LaunchCore's tools/launchcore_flash.py with a board profile generated
from config/h7-prototype.flash.json and Bootloader/board_config.h.

Signing (LaunchCore 3.0, docs/flight-keys.md): Debug builds a no-sign bench
bootloader and unsigned images; Release and --flight build a signing
bootloader and sign the images and bundle with the team key
(keys/seds-signing.lckey in LaunchCore), asking for its passphrase once per
build unless `launchcore_keys.py remember` stored it in the OS password store.

Examples
  ./build.py build                          # Debug build, everything
  ./build.py build --release --app-version 1.2.0
  ./build.py build --flight --app-version 1.3.0   # docs/flight-keys.md
  ./build.py flash --flight --provision-e2e e2e-h7-prototype   # + the vehicle's E2E key
  ./build.py flash --dry-run                # print every SWD/LCRP step, touch nothing
  ./build.py hwtest --all --run             # test the board itself before the main firmware
  ./build.py hwtest --ram --flash --run     # ... or one part at a time (hwtest -h lists them)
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
import hwtest  # noqa: E402
import option_bytes  # noqa: E402
import stlink  # noqa: E402
import swd_link  # noqa: E402
import venv_bootstrap  # noqa: E402
from lc_formats import FormatError, parse_image_header  # noqa: E402

PROJECT = "H7-Prototype"
BOOTLOADER_BIN = f"{PROJECT}Bootloader.bin"
BOOTLOADER_ELF = f"{PROJECT}Bootloader.elf"
BOOTLOADER_HEX = f"{PROJECT}Bootloader.hex"  # for SWD: first stage + both bootloader copies
APP_ELF = f"{PROJECT}.elf"
APP_SLOT_B_ELF = f"{PROJECT}-slotB.elf"
SLOT_A_IMAGE = f"{PROJECT}.slotA.launchcore.img"
SLOT_B_IMAGE = f"{PROJECT}.slotB.launchcore.img"
BOOTLOADER_BUNDLE = f"{PROJECT}.bootloader.lcbundle"
PACKAGE = f"{PROJECT}.seds"
ARTIFACTS = (BOOTLOADER_ELF, BOOTLOADER_BIN, BOOTLOADER_HEX, APP_ELF, APP_SLOT_B_ELF, SLOT_A_IMAGE,
             SLOT_B_IMAGE, BOOTLOADER_BUNDLE, PACKAGE)

DEVICE_ID = stlink.STM32H735_DEVICE_ID
# The software reset also frees a processor that hangs on a memory that does not
# answer; without it the programmer cannot stop it ("DEV_TARGET_NOT_HALTED").
SWD_CONNECT = "port=SWD mode=NORMAL reset=SWrst"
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
    encryption: bool = True
    key_file: Optional[Path] = None
    app_version: Optional[str] = None
    bootloader_version: Optional[int] = None
    signing_key: Optional[Path] = None       # .lckey; None: CMake default (LaunchCore team key)
    public_keys: list = field(default_factory=list)  # .pub files; empty: CMake default
    sign: Optional[bool] = None              # None: Debug unsigned, Release/flight signed
    sedsnet_ref: str = "main"
    launchcore: Optional[Path] = None        # local checkout; None: the pinned release (or the cached choice)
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

    @property
    def signing(self) -> bool:
        if self.sign is not None:
            return self.sign
        return self.flight or self.build_type != "Debug"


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
    if bl_version is not None and bl_version < 3:
        raise FriendlyError("--bootloader-version must be an integer >= 3 (LaunchCore 3.0 bootloaders)")
    crash_ms = getattr(args, "test_crash_after_ms", None) or 0
    if crash_ms and not TEST_CRASH_MIN_MS <= crash_ms < TEST_CRASH_MAX_MS:
        raise FriendlyError(f"--test-crash-after-ms must be {TEST_CRASH_MIN_MS}..{TEST_CRASH_MAX_MS - 1} "
                            "(before the earliest link-up confirm)")
    if crash_ms and getattr(args, "flight", False):
        raise FriendlyError("--test-crash-after-ms makes a rollback test image; never in a flight build")
    key_file = _abs(getattr(args, "key_file", None))
    if key_file is not None and not getattr(args, "encryption", False):
        raise FriendlyError("--key-file does nothing with --no-encryption")
    sign = getattr(args, "sign", None)
    if getattr(args, "flight", False):
        if sign is False:
            raise FriendlyError("--no-sign makes a no-sign bench bootloader; never in a flight build")
        if key_file is not None:
            raise FriendlyError("Flight images carry no E2E key: provision the vehicle's key at flash time "
                                "(./build.py flash --flight --provision-e2e NAME; docs/flight-keys.md)")
    opts = BuildOptions(
        build_type=build_type_from_args(args),
        encryption=bool(getattr(args, "encryption", False)),
        key_file=key_file,
        app_version=app_version,
        bootloader_version=bl_version,
        signing_key=_abs(getattr(args, "signing_key", None)),
        public_keys=[_abs(path) for path in (getattr(args, "public_key", None) or [])],
        sign=sign,
        sedsnet_ref=getattr(args, "sedsnet_ref", None) or "main",
        launchcore=getattr(args, "launchcore", None),
        watchdog=not getattr(args, "no_watchdog", False),
        generator=getattr(args, "generator", "Ninja") or "Ninja",
        toolchain=_abs(getattr(args, "toolchain", None)),
        flight=bool(getattr(args, "flight", False)),
        test_crash_after_ms=crash_ms,
    )
    for label, path in (("--key-file", opts.key_file), ("--signing-key", opts.signing_key),
                        *(("--public-key", path) for path in opts.public_keys)):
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
        f"-DH7_SIGNING={'ON' if opts.signing else 'OFF'}",
        # Explicit (empty = LaunchCore's team key) so a key from an earlier
        # configure never lingers in the cache.
        f"-DH7_SIGNING_KEY_FILE={opts.signing_key or ''}",
        f"-DH7_SIGNING_PUBLIC_KEYS={';'.join(str(path) for path in opts.public_keys)}",
        # Always explicit, so a rollback test image never lingers in the cache.
        f"-DH7_TEST_CRASH_AFTER_MS={opts.test_crash_after_ms}",
        # CMake's packaging/signing steps run with the same (venv) interpreter.
        f"-DPython3_EXECUTABLE={sys.executable}",
    ]
    # Unset options keep CMake's default (or the value already in the cache).
    if opts.launchcore is not None:
        path = "" if str(opts.launchcore) == "pinned" else opts.launchcore
        cmd.append(f"-DFETCHCONTENT_SOURCE_DIR_SEDSLAUNCHCORE={path}")
    if opts.key_file is not None:
        cmd.append(f"-DH7_ENCRYPTION_KEY_FILE={opts.key_file}")
    if opts.app_version is not None:
        cmd.append(f"-DLAUNCHCORE_APP_VERSION={opts.app_version}")
    # Without --bootloader-version: back to the value in CMakeLists.txt, not the
    # last configure's (a stale cached version would make OTA skip the new bootloader).
    if opts.bootloader_version is not None:
        cmd.append(f"-DH7_BOOTLOADER_VERSION={opts.bootloader_version}")
    else:
        cmd.append("-UH7_BOOTLOADER_VERSION")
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


def launchcore_choice(text: str) -> Path:
    if text == "pinned":
        return Path(text)
    path = Path(text).expanduser().resolve()
    if not (path / "cmake" / "launchcore_stm32.cmake").is_file():
        raise argparse.ArgumentTypeError(f"{path} is not a LaunchCore checkout")
    return path


def cache_value(build_dir: Path, key: str) -> Optional[str]:
    cache = build_dir / "CMakeCache.txt"
    if not cache.is_file():
        return None
    for line in cache.read_text(encoding="utf-8", errors="replace").splitlines():
        if line.startswith(f"{key}:"):
            return line.split("=", 1)[1] if "=" in line else None
    return None


def check_flight_options(ui: UI, opts: BuildOptions) -> None:
    """Flight builds: signed, watchdog on, no compiled-in E2E key (docs/flight-keys.md)."""
    if not opts.flight:
        return
    if opts.watchdog is False:
        raise FriendlyError("--no-watchdog is a diagnostic option; a flight build keeps IWDG1 on.")
    if not opts.signing:
        raise FriendlyError("A flight build is always signed.")
    if not opts.encryption:
        ui.say("warn", "Flight build with --no-encryption: the SEDSnet link is not end-to-end encrypted.")


def launchcore_dir(build_dir: Path) -> Path:
    """The LaunchCore this build uses: --launchcore, or the one CMake fetched."""
    local = cache_value(build_dir, "FETCHCONTENT_SOURCE_DIR_SEDSLAUNCHCORE")
    if local:
        return Path(local)
    return build_dir / "_deps" / "sedslaunchcore-src"


def launchcore_tool(build_dir: Path, name: str) -> Path:
    script = launchcore_dir(build_dir) / "tools" / name
    if not script.is_file():
        raise FriendlyError(
            f"LaunchCore's {name} ({script}) is missing: the {build_dir.name} build directory has not been "
            "configured. Run ./build.py build" + mode_flag(build_dir) + " first.")
    return script


def signing_key_file(build_dir: Path) -> Path:
    """The .lckey this build signs with (CMake default: LaunchCore's team key)."""
    cached = cache_value(build_dir, "H7_SIGNING_KEY_FILE")
    return Path(cached) if cached else launchcore_dir(build_dir) / "keys" / "seds-signing.lckey"


def public_key_files(build_dir: Path) -> list[Path]:
    """The .pub files the signing bootloader of this build trusts."""
    cached = cache_value(build_dir, "H7_SIGNING_PUBLIC_KEYS")
    if cached:
        return [Path(item) for item in cached.split(";") if item]
    return [launchcore_dir(build_dir) / "keys" / "seds-signing.pub"]


def flight_post_checks(ui: UI, opts: BuildOptions, runner=None) -> None:
    """After a flight build: the cache is a signed flight configuration, every
    image and the bundle verify with the trusted public keys, and no artifact
    carries the development E2E key."""
    runner = runner or subprocess.run
    build_dir = opts.build_dir
    expected = {"H7_FLIGHT_BUILD": "ON", "CMAKE_BUILD_TYPE": "Release", "H7_SIGNING": "ON"}
    for name, value in expected.items():
        actual = cache_value(build_dir, name)
        if actual != value:
            raise FriendlyError(f"Flight build check: {name} in {build_dir / 'CMakeCache.txt'} is {actual!r}, "
                                f"expected {value!r}. Delete {build_dir} and rebuild.")
    blobs = {name: (build_dir / name).read_bytes()
             for name in (BOOTLOADER_BIN, SLOT_A_IMAGE, SLOT_B_IMAGE, BOOTLOADER_BUNDLE)
             if (build_dir / name).is_file()}
    if len(blobs) != 4:
        raise FriendlyError(f"Flight build check: missing artifacts in {build_dir}")
    dev_keys = {name: flight_keys.key_bytes(opts.repo_root / "config" / name)
                for name in flight_keys.DEV_KEY_NAMES if (opts.repo_root / "config" / name).is_file()}
    hits = flight_keys.scan_for_keys(blobs, dev_keys)
    if hits:
        raise FriendlyError("Flight build check: development key bytes found in " + ", ".join(hits))
    verify = [sys.executable, str(launchcore_tool(build_dir, "launchcore_sign.py")), "verify"]
    for pub in public_key_files(build_dir):
        verify += ["--pub", str(pub)]
    verify += [str(build_dir / name) for name in (SLOT_A_IMAGE, SLOT_B_IMAGE, BOOTLOADER_BUNDLE)]
    result = runner(verify, capture_output=True, text=True)
    if result.returncode != 0:
        raise FriendlyError("Flight build check: an image or the bundle does not verify with the trusted "
                            "public keys.\n" + ((result.stdout or "") + (result.stderr or "")).strip())
    ui.say("ok", "Flight checks passed: signed flight configuration, every image and the bundle verify with "
                 "the trusted public keys, no development key in any artifact.")
    ui.say("info", "Flash it with: ./build.py flash --flight --no-build --provision-e2e <vehicle secret>")


def do_build(ui: UI, opts: BuildOptions) -> Path:
    for tool in ("cmake", "ninja" if opts.generator == "Ninja" else None):
        if tool and which(tool) is None:
            raise FriendlyError(f"{tool} not found on PATH.")
    if not opts.toolchain_file.is_file():
        raise FriendlyError(f"Toolchain file not found: {opts.toolchain_file}\n"
                            "Pass --toolchain <file> to override.")
    check_flight_options(ui, opts)
    ensure_toolchain_on_path(ui)
    opts.build_dir.mkdir(parents=True, exist_ok=True)
    if opts.signing:
        ui.say("info", "Signed build: the images and bootloader bundle are signed at the end of the build "
                       "(passphrase prompt unless stored with launchcore_keys.py remember).")
    run(ui, configure_command(opts), cwd=opts.repo_root, what="CMake configure")
    run(ui, build_command(opts), cwd=opts.repo_root, what="Build")
    summarize_build(ui, opts.build_dir)
    if opts.flight:
        flight_post_checks(ui, opts)
    return opts.build_dir

def summarize_build(ui: UI, build_dir: Path) -> None:
    settings = [(key, cache_value(build_dir, key)) for key in (
        "LAUNCHCORE_APP_VERSION", "H7_BOOTLOADER_VERSION", "H7_SIGNING", "H7_ENABLE_ENCRYPTION",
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


USB_PORT = "usb"  # the port value that stands for the bootloader's own USB port


def recovery_port(args: argparse.Namespace, dry_run: bool = False) -> Optional[str]:
    """Where the bootloader and the hardware tests talk to us: "swd" (any ST-Link,
    the default), "usb" (the board's USB-C port, bootloader only) or a serial device
    wired to USART2."""
    if args.link == "usb":
        if args.port:
            raise FriendlyError("--link usb finds the board by itself; leave --port out (it is for USART2).")
        if not dry_run and not pyserial_available():
            raise FriendlyError("pyserial is missing: run without --no-venv (build.py installs it into .venv), "
                                "or python3 -m pip install pyserial")
        return USB_PORT
    if args.port or args.link == "uart":
        return args.port if dry_run else resolve_vcp_port(args.port)
    if not dry_run and swd_link.find_openocd() is None:
        raise FriendlyError("OpenOCD not found. It carries the data over SWD, which an ST-Link V2 without a serial "
                            "port needs.\nInstall it (brew install open-ocd, or apt install openocd), set OPENOCD to "
                            "its path, or wire USART2 and use --link uart.")
    return swd_link.PORT


E2E_KEY_ID = 0x48370001  # App/Inc/sedsnet_hw_crypto.h H7_E2E_KEY_ID
FLASH_PROFILE_BASE = REPO_ROOT / "config" / "h7-prototype.flash.json"
FLASH_PROFILE = "h7-prototype.flash.json"


def flash_profile(build_dir: Path, layout: BoardLayout, connect: str, base: Optional[dict] = None) -> dict:
    """The launchcore_flash.py board profile for this build: config/h7-prototype.flash.json
    plus everything that follows from board_config.h and the build directory."""
    import json
    profile = dict(base if base is not None else json.loads(FLASH_PROFILE_BASE.read_text()))
    profile.update({
        "device_id": f"0x{DEVICE_ID:03X}",
        "programmer": {**profile.get("programmer", {}), "connect": connect},
        "bootloader": {"file": str(build_dir / BOOTLOADER_HEX), "address": f"0x{layout.flash_base:08X}",
                       "max_size": f"0x{layout.bootloader_size:X}"},
        "erase_sectors": list(layout.metadata_sectors),
        "persist_sectors": list(layout.persist_sectors),
        "slot_a_base": f"0x{layout.slot_a_base:08X}",
        "app": str(build_dir / SLOT_A_IMAGE),
    })
    if cache_value(build_dir, "H7_SIGNING") == "ON":
        profile["signing"] = {"public_keys": [str(path) for path in public_key_files(build_dir)]}
    else:
        profile.pop("signing", None)
    return profile


def provision_entries(args: argparse.Namespace) -> list[str]:
    entries = []
    if getattr(args, "provision_e2e", None):
        entries += [f"e2e-key=secret:{args.provision_e2e}", f"e2e-key-id=u32:0x{E2E_KEY_ID:08X}"]
    entries += list(getattr(args, "provision_entry", None) or [])
    return entries


def flash_stages(stage: str, provisioning: bool) -> str:
    """build.py --stage -> launchcore_flash.py --stage. verify resets the board
    into the application after the recovery session."""
    if stage == "bootloader":
        return "bootloader"
    if stage == "provision":
        if not provisioning:
            raise FriendlyError("--stage provision needs --provision-e2e NAME or --provision-entry TAG=KIND:VALUE")
        return "provision,verify"
    lcrp = ["app"] + (["provision"] if provisioning else []) + ["verify"]
    return ",".join((["bootloader"] if stage == "all" else []) + lcrp)


def flash_command(build_dir: Path, profile_path: Path, args: argparse.Namespace, stages: str,
                  port: Optional[str], cli: Optional[str]) -> list[str]:
    tool = launchcore_tool(build_dir, "launchcore_flash.py")
    start = [str(REPO_ROOT / "tools" / "flash_swd.py"), str(tool.parent), args.stm32prog_connect] \
        if port == swd_link.PORT else \
        [str(REPO_ROOT / "tools" / "flash_usb.py"), str(tool.parent), str(UI_BINARY) if UI_BINARY.is_file() else "-"] \
        if port == USB_PORT else [str(tool)]
    cmd = [sys.executable, *start,
           "--profile", str(profile_path), "--stage", stages, "--wait", f"{args.wait:g}"]
    if port and port not in (swd_link.PORT, USB_PORT):
        cmd += ["--port", port]
    if cli:
        cmd += ["--programmer-cli", cli]
    if args.manual_reset:
        cmd.append("--manual-reset")
    if persist_choice(args):
        cmd.append("--erase-persist")
    if getattr(args, "dry_run", False):
        cmd.append("--dry-run")
    entries = provision_entries(args)
    if entries:
        key_file = _abs(getattr(args, "signing_key", None)) or signing_key_file(build_dir)
        cmd += ["--key-file", str(key_file)]
        for entry in entries:
            cmd += ["--provision-entry", entry]
        if getattr(args, "no_bind_uid", False):
            cmd.append("--no-bind-uid")
    return cmd


def persist_choice(args: argparse.Namespace) -> bool:
    return bool(getattr(args, "erase_persist", False)) and not getattr(args, "keep_persist", False)


def do_flash(ui: UI, args: argparse.Namespace) -> None:
    opts = options_from_args(args)
    stage = args.stage
    if stage in ("app", "provision") and persist_choice(args):
        raise FriendlyError("--erase-persist needs SWD: use --stage bootloader or --stage all.")
    entries = provision_entries(args)
    if opts.flight and opts.encryption and stage != "bootloader" and not entries:
        raise FriendlyError("A flight image has no E2E key of its own: give the vehicle's secret, e.g. "
                            "--provision-e2e e2e-<vehicle> (docs/flight-keys.md).")
    layout = load_board_layout()
    if not args.no_build:
        do_build(ui, opts)
    build_dir = opts.build_dir
    if not build_dir.is_dir():
        raise FriendlyError(f"{build_dir} does not exist. Run ./build.py build{mode_flag(build_dir)} first.")
    stages = flash_stages(stage, bool(entries))
    dry_run = getattr(args, "dry_run", False)
    cli = stlink.find_programmer_cli(args.stm32prog_cli)
    if cli is None:
        if "bootloader" in stages and not dry_run:
            require_cli(args.stm32prog_cli)  # raises with install hints
        if not args.manual_reset and not dry_run:
            ui.say("warn", "STM32_Programmer_CLI not found; you will need to reset the board by hand.")
    port = args.port
    if stages != "bootloader":
        port = recovery_port(args, dry_run)
    profile_path = build_dir / FLASH_PROFILE
    import json
    profile_path.write_text(json.dumps(flash_profile(build_dir, layout, args.stm32prog_connect), indent=2) + "\n")
    if cache_value(build_dir, "H7_SIGNING") != "ON":
        ui.say("warn", "No-sign bench bootloader (Debug): it checks no signatures. Never fly it.")
    ui.say("info", f"Stages: {stages} (LaunchCore launchcore_flash.py, profile {profile_path})")
    try:
        run(ui, flash_command(build_dir, profile_path, args, stages, port, cli), what="launchcore_flash")
    except FriendlyError as error:
        raise FriendlyError(
            f"{error}\nPossible fixes:\n"
            "- Make sure the bootloader is flashed: ./build.py flash --stage bootloader\n"
            + ("- Check the ST-Link's SWD wires (P6: 2 SWDIO, 3 SWCLK; P5: 3 GND), and that no other program "
               "(CubeIDE, a GDB server) uses it.\n" if port == swd_link.PORT else
               "- Check the USB-C data cable on J12, and that h7-ui is closed.\n" if port == USB_PORT else
               "- Check that the serial adapter is wired to the board's USART2 header (P5/P6) and that no "
               "other program (serial monitor) has the port open.\n") +
            "- Retry with --manual-reset and press RESET when prompted.\n"
            "- A signing bootloader refuses unsigned images: flash a Release build, or re-flash the "
            "bootloader stage of this build first.")
    if stage == "bootloader":
        ui.say("step", "The bootloader is waiting in recovery (metadata erased). Install the app "
                       "with: ./build.py flash --stage app --no-build" + mode_flag(build_dir))
    elif not dry_run:
        ui.say("step", "Done. Later updates can go over USB: ./build.py ota --port <usb device>")


# ---------------------------------------------------------------------------
# Hardware tests (HwTest/, docs/hardware-tests.md)
# ---------------------------------------------------------------------------

def hwtest_configure_command(names: list[str], benches: list[str], args: argparse.Namespace) -> list[str]:
    cmd = ["cmake", "-S", str(REPO_ROOT / "HwTest"), "-B", str(REPO_ROOT / "build" / hwtest.BUILD_DIR),
           "-G", args.generator or "Ninja",
           f"-DCMAKE_TOOLCHAIN_FILE={_abs(args.toolchain) or REPO_ROOT / 'cmake' / 'gcc-arm-none-eabi.cmake'}",
           "-DCMAKE_BUILD_TYPE=Release", f"-DSPARKCORE_TESTS={';'.join(names)}",
           f"-DSPARKCORE_BENCHMARKS={';'.join(benches)}"]
    if getattr(args, "sparkcore", None):
        cmd.append(f"-DFETCHCONTENT_SOURCE_DIR_SEDSSPARKCORE={args.sparkcore}")
    elif getattr(args, "sparkcore", None) is None:
        cmd.append("-UFETCHCONTENT_SOURCE_DIR_SEDSSPARKCORE")
    return cmd


def sparkcore_choice(text: str) -> Path:
    path = Path(text).expanduser().resolve()
    if not (path / "cmake" / "sparkcore.cmake").is_file():
        raise argparse.ArgumentTypeError(f"{path} is not a SparkCore checkout")
    return path


def do_hwtest(ui: UI, args: argparse.Namespace) -> int:
    names = hwtest.select([name for name in hwtest.NAMES if getattr(args, f"hw_{name}")],
                          args.all, args.all_sdmmc, args.full)
    benches = hwtest.select_benches(args.bench or [], args.all_bench)
    if not names:
        raise FriendlyError("Choose what to test, e.g. ./build.py hwtest --ram --flash, or --all. "
                            "Use --all-sdmmc for all without an SD card, --full for the wired tests too. "
                            "./build.py hwtest -h lists the tests and benchmarks.")
    build_dir = REPO_ROOT / "build" / hwtest.BUILD_DIR
    ensure_toolchain_on_path(ui)
    build_dir.mkdir(parents=True, exist_ok=True)
    run(ui, hwtest_configure_command(names, benches, args), cwd=REPO_ROOT, what="CMake configure")
    run(ui, ["cmake", "--build", str(build_dir), "--parallel"], cwd=REPO_ROOT, what="Build")
    binary = require_artifact(build_dir, f"{hwtest.PROJECT}.bin")
    ui.say("ok", f"Hardware test firmware: {', '.join(names)}"
                 + (f"; benchmarks {', '.join(benches)}" if benches else "")
                 + f" ({binary.stat().st_size:,} bytes)  {binary}")
    for line in hwtest.needs(names):
        ui.say("step", f"Needs {line}")
    if not args.run:
        ui.say("step", "Add --run to program it and read the result.")
        return 0

    sparkcore = hwtest.sparkcore_dir(build_dir, cache_value)
    if not (sparkcore / "tools" / "sparkcore.py").is_file():
        raise FriendlyError(f"SparkCore's host tool is missing in {sparkcore}: the HwTest build was not configured.")
    layout = load_board_layout()
    cli = require_cli(args.stm32prog_cli)
    port = recovery_port(args)
    try:
        device_id, output = stlink.probe_device_id(cli, args.stm32prog_connect)
    except (OSError, subprocess.SubprocessError) as error:
        raise FriendlyError(f"Could not run STM32_Programmer_CLI: {error}")
    if device_id != DEVICE_ID:
        raise FriendlyError(
            f"Refusing to program: expected an STM32H735 (device ID 0x{DEVICE_ID:03X}), found "
            f"{'nothing' if device_id is None else f'0x{device_id:03X}'}. The board needs power on J13: USB does "
            "not supply it.\n" + "\n".join(output.strip().splitlines()[-6:]))
    ui.say("warn", "This replaces the bootloader (sector 0) and LaunchCore metadata copy 0 (sector 1). Metadata "
                   "copy 1, settings, the provisioning record and the HyperFlash slots stay. Afterwards put the "
                   "firmware back with a FULL ./build.py flash (not --stage bootloader or --stage app).")
    run(ui, stlink.program_command(cli, args.stm32prog_connect, binary, layout.flash_base, reset=False),
        what="STM32_Programmer_CLI")
    uart = None if port == swd_link.PORT else port
    plain = args.no_tui or not sys.stdout.isatty()
    cmd = hwtest.run_command(sys.executable, sparkcore, names, benches, build_dir / "runs", uart,
                             "" if uart else args.stm32prog_connect, plain, args.follow)
    code = subprocess.run(cmd, cwd=REPO_ROOT).returncode
    if code == hwtest.NO_VERDICT:
        ui.say("err", "No result. If the LEDs show a result (green breathing = pass, red blinking = fail), check "
                      "the wiring (SWD: P6 pins 2 and 3, GND on P5 pin 3; USART2: P5/P6 pin 7). D2 steady red = "
                      "it stopped while starting the clocks.")
        return 1
    verdict = {v: k for k, v in hwtest.EXIT_CODES.items()}.get(code)
    if verdict is None:
        raise FriendlyError(f"SparkCore's host tool failed (exit {code}).")
    ui.say({"PASS": "ok", "FAIL": "err"}.get(verdict, "warn"), f"Hardware test: {verdict}  (runs saved in "
           f"{build_dir / 'runs'}; compare two with {sparkcore / 'tools' / 'sparkcore.py'} compare A.json B.json)")
    return code


# ---------------------------------------------------------------------------
# OTA / package / clean / test
# ---------------------------------------------------------------------------

def ota_command(ui_binary: Path, port: str, package: Path, encrypt: bool,
                key_file: Optional[Path], part: Optional[str] = None) -> list[str]:
    """part: "bootloader" or "combined"; the application by itself when None."""
    cmd = [str(ui_binary), "ota", "--port", port, str(package)]
    if part:
        cmd.append(f"--{part}")
    if not encrypt:
        cmd.append("--no-encrypt")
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
    run(ui, ota_command(binary, args.port, package, args.encrypt, key_file, args.part),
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
        bl_version = int(cached) if cached and cached.isdigit() else 3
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
                      help="Flight build in build/Flight: Release, always signed, no compiled-in E2E key "
                           "(docs/flight-keys.md).")


def add_build_options(sp: argparse.ArgumentParser) -> None:
    add_mode(sp)
    sp.add_argument("--encryption", action=argparse.BooleanOptionalAction, default=True,
                    help="End-to-end encryption (H7_ENABLE_ENCRYPTION), on by default. h7-ui must have the same "
                         "setting: its option is --no-encrypt.")
    sp.add_argument("--key-file", help="Development E2E key compiled in as the fallback for boards without "
                                       "a provisioned key (default config/dev_e2e.key; refused with --flight).")
    sp.add_argument("--app-version", help="Application version M.m.p (default 1.0.0).")
    sp.add_argument("--bootloader-version", type=int,
                    help="Bootloader version, integer >= 3 (default 3).")
    sign = sp.add_mutually_exclusive_group()
    sign.add_argument("--sign", dest="sign", action="store_const", const=True, default=None,
                      help="Signing bootloader + signed images even for Debug.")
    sign.add_argument("--no-sign", dest="sign", action="store_const", const=False,
                      help="No-sign bench bootloader + unsigned images even for Release (refused with --flight).")
    sp.add_argument("--signing-key", help="Encrypted LaunchCore key file (.lckey) that signs images, bundles "
                                          "and provisioning records (default: LaunchCore's team key "
                                          "keys/seds-signing.lckey).")
    sp.add_argument("--public-key", action="append", metavar="PUB",
                    help="Public key (.pub) the signing bootloader trusts; repeatable, newest first "
                         "(default: LaunchCore's keys/seds-signing.pub).")
    sp.add_argument("--sedsnet-ref", choices=["main", "dev"], default="main",
                    help="SEDSnet branch (default main).")
    sp.add_argument("--launchcore", type=launchcore_choice, metavar="DIR",
                    help="Build with a local LaunchCore checkout instead of the pinned release. Stays in "
                         "effect for this build directory; 'pinned' goes back.")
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

    f = sub.add_parser("flash", help="Flash the bootloader, then the app through it. An ST-Link on SWD is enough.")
    add_build_options(f)
    f.add_argument("--stage", choices=["all", "bootloader", "app", "provision"], default="all",
                   help="all (default) = bootloader, app, provisioning (if any), reset; app = everything "
                        "after the bootloader; provision = only the provisioning record.")
    f.add_argument("--provision-e2e", metavar="SECRET",
                   help="Provision the vehicle's SEDSnet E2E key: the named secret in the key file "
                        "(e.g. e2e-h7-prototype; launchcore_keys.py add-secret).")
    f.add_argument("--provision-entry", action="append", metavar="TAG=KIND:VALUE",
                   help="Extra provisioning entry (launchcore_sign.py provision syntax); repeatable.")
    f.add_argument("--no-bind-uid", action="store_true",
                   help="Do not bind the provisioning record to this MCU's UID.")
    f.add_argument("--dry-run", action="store_true",
                   help="Print every programmer command and LCRP step; touch nothing.")
    f.add_argument("--link", choices=["swd", "usb", "uart"], default="swd",
                   help="swd (default): everything over the ST-Link's SWD pins, needs OpenOCD. "
                        "usb: the app through the bootloader's own USB port (J12); fastest, and with "
                        "--stage app no ST-Link. uart: USART2 through an ST-Link V3 VCP.")
    f.add_argument("--port", help="Serial device on USART2; implies --link uart.")
    persist = f.add_mutually_exclusive_group()
    persist.add_argument("--erase-persist", action="store_true",
                         help="Also erase the persistent store (internal sectors 3-4).")
    persist.add_argument("--keep-persist", action="store_true",
                         help="Keep the persistent store (default).")
    f.add_argument("--stm32prog-cli", help="STM32_Programmer_CLI path "
                                           "(default: $STM32_PROGRAMMER_CLI, PATH, standard installs).")
    f.add_argument("--stm32prog-connect", default=SWD_CONNECT,
                   help=f"STM32_Programmer_CLI -c arguments (default \"{SWD_CONNECT}\").")
    f.add_argument("--no-build", action="store_true", help="Flash the existing build without rebuilding.")
    f.add_argument("--wait", type=float, default=30.0,
                   help="Seconds to wait for the bootloader's recovery prompt (default 30).")
    f.add_argument("--manual-reset", action="store_true",
                   help="Do not reset over SWD in the app stage; press RESET when prompted.")

    h = sub.add_parser(
        "hwtest", help="Build (and --run) a small firmware that tests the board itself, part by part.",
        formatter_class=argparse.RawDescriptionHelpFormatter,
        description="Hardware test firmware on SEDS SparkCore: bare metal, without the bootloader, RTOS, SEDSnet\n"
                    "or h7-ui. The tests and benchmarks are listed in HwTest/board.json.\n"
                    "Pick any combination of tests. Results come over SWD (any ST-Link) and USART2 (115200 8N1)\n"
                    "and on the LEDs: green breathing = pass, red blinking = fail, amber = something skipped\n"
                    "(with --led-fun, a pass shows the RGB breathing instead). Details: docs/hardware-tests.md.",
        epilog="Exit code with --run: 0 pass, 1 fail or no answer, 3 incomplete (a test was skipped).\n\n"
               "  ./build.py hwtest --leds --run\n"
               "  ./build.py hwtest --ram --flash --run\n"
               "  ./build.py hwtest --all --run\n"
               "  ./build.py hwtest --all-sdmmc --run   (no SD card)\n"
               "  ./build.py hwtest --full --run        (everything; needs the wiring)")
    which_tests = h.add_argument_group("tests")
    which_tests.add_argument("--all", action="store_true",
                             help="Every test that needs no wiring: "
                                  + ", ".join(hwtest.select([], True)) + ".")
    which_tests.add_argument("--all-sdmmc", "--all-no-sd", action="store_true",
                             help="All minus SDMMC: as --all but without the SD card test, so a board "
                                  "with no card can pass.")
    which_tests.add_argument("--full", action="store_true",
                             help="Every test, also those that need wiring. Connect first: "
                                  + "; ".join(hwtest.needs(hwtest.NAMES)) + "; and an SD card.")
    for test in hwtest.TESTS:
        which_tests.add_argument(f"--{test.name}", dest=f"hw_{test.name}", action="store_true",
                                 help=test.help + (f" Needs {test.needs}." if test.needs else ""))
    benchmarks = h.add_argument_group("benchmarks (run only when every chosen test passed)")
    benchmarks.add_argument("--bench", nargs="+", choices=hwtest.BENCH_NAMES, metavar="NAME",
                            help="Benchmarks to build in and run: " + ", ".join(
                                f"{b.name}" + (f" (needs the {b.requires} test)" if b.requires else "")
                                for b in hwtest.BENCHES) + ".")
    benchmarks.add_argument("--all-bench", action="store_true", help="Every benchmark.")
    h.add_argument("--sparkcore", type=sparkcore_choice, metavar="DIR",
                   help="Use a local SparkCore checkout instead of the pinned release (cmake/sparkcore_fetch.cmake).")
    h.add_argument("--run", action="store_true",
                   help="Program the board over SWD (replaces the bootloader and metadata copy 0), reset it and "
                        "show the result; the run is saved in build/HwTest/runs.")
    h.add_argument("--follow", action="store_true",
                   help="With --run --no-tui: keep printing after the result (live ADC voltages) until Ctrl-C.")
    h.add_argument("--no-tui", action="store_true",
                   help="With --run: print the board's text and exit with the result, instead of the live view "
                        "that stays open until q. Automatic when the output is not a terminal.")
    h.add_argument("--link", choices=["swd", "uart"], default="swd",
                   help="swd (default): everything over the ST-Link's SWD pins, needs OpenOCD. "
                        "uart: USART2 through an ST-Link V3 VCP.")
    h.add_argument("--port", help="Serial device on USART2; implies --link uart.")
    h.add_argument("--stm32prog-cli", help="STM32_Programmer_CLI path "
                                           "(default: $STM32_PROGRAMMER_CLI, PATH, standard installs).")
    h.add_argument("--stm32prog-connect", default=SWD_CONNECT,
                   help=f"STM32_Programmer_CLI -c arguments (default \"{SWD_CONNECT}\").")

    o = sub.add_parser("ota", help="USB OTA through the h7-ui tool.")
    add_mode(o)
    o.add_argument("--port", required=True, help="Board USB CDC device.")
    o.add_argument("file", nargs="?", help=f"Package (default build/<Debug|Release>/{PACKAGE}).")
    o.add_argument("--encrypt", action=argparse.BooleanOptionalAction, default=True,
                   help="Encrypt the OTA session (default); --no-encrypt for firmware built with --no-encryption.")
    o.add_argument("--key-file", help="Encryption key file passed to h7-ui.")
    part = o.add_mutually_exclusive_group()
    part.add_argument("--bootloader", dest="part", action="store_const", const="bootloader",
                      help="Install only the bootloader. Without one of these options the board gets what it "
                           "needs: the application, and the bootloader when the package has a newer one.")
    part.add_argument("--application", dest="part", action="store_const", const="application",
                      help="Install only the application.")
    part.add_argument("--combined", dest="part", action="store_const", const="combined",
                      help="Install both in one transfer (what happens anyway when both are needed).")

    c = sub.add_parser("clean", help="Remove build/ (or only build/Debug|Release).")
    add_mode(c)
    c.add_argument("--venv", action="store_true", help="Remove the project .venv instead of build output.")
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
                "hwtest": lambda: do_hwtest(ui, args),
                "ota": lambda: do_ota(ui, args), "clean": lambda: do_clean(ui, args),
                "test": lambda: do_test(ui, args), "package": lambda: do_package(ui, args),
                "protect": lambda: do_protect(ui, args),
                "symbols": lambda: do_symbols(ui, args), "decode": lambda: do_decode(ui, args)}
    try:
        code = handlers[args.cmd]()
        if isinstance(code, int):  # hwtest --run: the verdict
            return code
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
