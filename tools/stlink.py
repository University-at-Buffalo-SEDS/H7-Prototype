"""STM32CubeProgrammer / ST-Link helpers shared by build.py and tests.

Pure functions build command lines; nothing here talks to hardware except
`probe_device_id`, which runs the CLI.
"""

from __future__ import annotations

import glob
import os
import re
import shlex
import shutil
import subprocess
from pathlib import Path
from typing import Callable, Iterable, Optional, Sequence

STM32H735_DEVICE_ID = 0x483

CLI_NAMES = ("STM32_Programmer_CLI", "STM32ProgrammerCLI")
CLI_DEFAULT_LOCATIONS = (
    "/Applications/STMicroelectronics/STM32Cube/STM32CubeProgrammer/STM32CubeProgrammer.app/"
    "Contents/MacOs/bin/STM32_Programmer_CLI",
    "/opt/ST/STM32CubeCLT_*/STM32CubeProgrammer/bin/STM32_Programmer_CLI",
    os.path.expanduser("~/STMicroelectronics/STM32Cube/STM32CubeProgrammer/bin/STM32_Programmer_CLI"),
    "/usr/local/STMicroelectronics/STM32Cube/STM32CubeProgrammer/bin/STM32_Programmer_CLI",
    "C:/Program Files/STMicroelectronics/STM32Cube/STM32CubeProgrammer/bin/STM32_Programmer_CLI.exe",
    "C:/ST/STM32CubeCLT_*/STM32CubeProgrammer/bin/STM32_Programmer_CLI.exe",
)

# ST-Link V3 VCP USB IDs (V3E/V3SET/V3MINI/V3PWR variants).
STLINK_VID = 0x0483
STLINK_V3_VCP_PIDS = (0x374E, 0x374F, 0x3753, 0x3754, 0x3757)


def _version_key(path: str) -> tuple:
    return tuple(int(n) for n in re.findall(r"\d+", path))


def find_programmer_cli(explicit: Optional[str] = None,
                        env: Optional[dict] = None,
                        which: Callable[[str], Optional[str]] = shutil.which,
                        locations: Sequence[str] = CLI_DEFAULT_LOCATIONS,
                        exists: Callable[[str], bool] = os.path.isfile) -> Optional[str]:
    """--stm32prog-cli, then $STM32_PROGRAMMER_CLI, then PATH, then default installs."""
    env = os.environ if env is None else env
    if explicit:
        return explicit
    if env.get("STM32_PROGRAMMER_CLI"):
        return env["STM32_PROGRAMMER_CLI"]
    for name in CLI_NAMES:
        found = which(name)
        if found:
            return found
    for pattern in locations:
        matches = sorted(glob.glob(pattern), key=_version_key, reverse=True) if "*" in pattern \
            else [pattern]
        for match in matches:
            if exists(match):
                return match
    return None


def connect_args(connect: str) -> list[str]:
    """`-c port=SWD mode=UR` -> ['-c', 'port=SWD', 'mode=UR']."""
    parts = shlex.split(connect)
    if not parts:
        raise ValueError("empty STM32_Programmer_CLI connect string")
    return ["-c", *parts]


def probe_command(cli: str, connect: str) -> list[str]:
    return [cli, *connect_args(connect)]


def parse_device_id(output: str) -> Optional[int]:
    clean = re.sub(r"\x1b\[[0-9;]*m", "", output)
    found = re.search(r"Device ID\s*:\s*(0x[0-9a-fA-F]+)", clean)
    return int(found.group(1), 16) if found else None


def probe_device_id(cli: str, connect: str, runner=None) -> tuple[Optional[int], str]:
    runner = runner or subprocess.run
    result = runner(probe_command(cli, connect), capture_output=True, text=True, timeout=60)
    output = (result.stdout or "") + (result.stderr or "")
    return (parse_device_id(output) if result.returncode == 0 else None), output


def program_command(cli: str, connect: str, bin_path: Path, address: int,
                    erase_sectors: Iterable[int] = (), reset: bool = True) -> list[str]:
    """Erase the given internal sectors, write + verify the binary, then reset."""
    cmd = [cli, *connect_args(connect)]
    sectors = sorted(set(erase_sectors))
    if sectors:
        cmd += ["-e", *[str(sector) for sector in sectors]]
    cmd += ["-w", str(bin_path), f"0x{address:08X}", "-v"]
    if reset:
        cmd.append("-rst")
    return cmd


def reset_command(cli: str, connect: str) -> list[str]:
    return [cli, *connect_args(connect), "-rst"]


def detect_vcp_ports(comports: Optional[Callable[[], Iterable]] = None) -> list[str]:
    """Device paths of attached ST-Link V3 VCPs (requires pyserial unless injected)."""
    if comports is None:
        from serial.tools import list_ports  # type: ignore
        comports = list_ports.comports
    found = []
    for port in comports():
        if getattr(port, "vid", None) == STLINK_VID and getattr(port, "pid", None) in STLINK_V3_VCP_PIDS:
            device = port.device
            # macOS exposes /dev/tty.* and /dev/cu.*; cu does not wait for DCD.
            if device.startswith("/dev/tty.usbmodem"):
                device = device.replace("/dev/tty.", "/dev/cu.", 1)
            if device not in found:
                found.append(device)
    return sorted(found)
