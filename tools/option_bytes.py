"""STM32H735 option bytes: decode the FLASH option registers and plan protection
changes (docs/flash-protection.md). Pure functions: nothing here talks to a
device, and build.py's `protect` command only prints the plan (dry run).

Registers (RM0468, STM32H72x/73x, single bank, 8 x 128 KiB sectors):
  FLASH_OPTSR_CUR  0x5200201C  RDP[15:8], BOR_LEV[3:2], IWDG1_SW[4], SECURITY[21], ...
  FLASH_PRAR_CUR1  0x52002028  PCROP area: START[11:0], END[27:16] (256-byte units), DMEP[31]
  FLASH_SCAR_CUR1  0x52002030  secure area: START[11:0], END[27:16] (256-byte units), DMES[31]
  FLASH_WPSN_CUR1  0x52002038  WRPSN[7:0]: bit n == 0 -> sector n write protected
  FLASH_BOOT_CUR   0x52002040  BOOT_ADD0[15:0], BOOT_ADD1[31:16] (address >> 16)
These are peripheral registers, readable over SWD at every RDP level below 2
(`STM32_Programmer_CLI -c port=SWD mode=HOTPLUG -r32 <addr> 4`).
"""

from __future__ import annotations

import re
from dataclasses import dataclass, field
from typing import Callable, Optional

FLASH_BASE = 0x08000000
SECTOR_BYTES = 0x20000
SECTORS = 8
DEVICE_ID = 0x483

REGISTERS = {
    "OPTSR": 0x5200201C,
    "PRAR": 0x52002028,
    "SCAR": 0x52002030,
    "WPSN": 0x52002038,
    "BOOT": 0x52002040,
}

RDP_LEVEL0 = 0xAA
RDP_LEVEL2 = 0xCC
RDP_LEVEL1 = 0xBB  # any value other than 0xAA / 0xCC is level 1; 0xBB is the conventional one

BOR_THRESHOLDS = {0: "off (POR/PDR only, ~1.62 V)", 1: "level 1 (~2.1 V)", 2: "level 2 (~2.4 V)",
                  3: "level 3 (~2.7 V)"}

# STM32_Programmer_CLI -ob field names. RDP and BOR_LEV are the CLI's names on
# every STM32 family. The write-protection field name for this part has not
# been confirmed: the first `-ob displ` on a real board settles it (bring-up).
OB_FIELD_RDP = "RDP"
OB_FIELD_BOR = "BOR_LEV"
OB_FIELD_WRP_SECTOR0 = "nWRP0"
UNVERIFIED_FIELDS = frozenset({OB_FIELD_WRP_SECTOR0})

RDP2_PHRASE = "PERMANENTLY LOCK {board}"


class OptionBytesError(ValueError):
    pass


def rdp_level(rdp: int) -> int:
    return 0 if rdp == RDP_LEVEL0 else 2 if rdp == RDP_LEVEL2 else 1


def decode_optsr(value: int) -> dict:
    rdp = (value >> 8) & 0xFF
    return {
        "rdp": rdp,
        "rdp_level": rdp_level(rdp),
        "bor_level": (value >> 2) & 0x3,
        "iwdg1_software": bool(value & (1 << 4)),
        "nrst_stop_d1": bool(value & (1 << 6)),
        "nrst_stby_d1": bool(value & (1 << 7)),
        "fz_iwdg_stop": bool(value & (1 << 17)),
        "fz_iwdg_sdby": bool(value & (1 << 18)),
        "security": bool(value & (1 << 21)),
        "io_hslv": bool(value & (1 << 29)),
        "opt_busy": bool(value & 1),
        "optchangeerr": bool(value & (1 << 30)),
    }


def decode_wpsn(value: int) -> list[int]:
    """Write-protected sectors (bit n clear -> sector n protected)."""
    return [n for n in range(SECTORS) if not value & (1 << n)]


def decode_area(value: int) -> Optional[dict]:
    """PRAR/SCAR: None when the area is disabled (START > END)."""
    start, end = value & 0xFFF, (value >> 16) & 0xFFF
    if start > end:
        return None
    return {"start": FLASH_BASE + start * 256, "end": FLASH_BASE + end * 256 + 255,
            "erase_on_regression": bool(value >> 31)}


def decode_boot(value: int) -> dict:
    return {"boot_add0": (value & 0xFFFF) << 16, "boot_add1": ((value >> 16) & 0xFFFF) << 16}


def parse_r32_output(text: str) -> dict[int, int]:
    """Words from `STM32_Programmer_CLI ... -r32 <addr> <n>` output: lines like
    `0x5200201C : 1BC6AAF0 ...` (ANSI colours removed)."""
    clean = re.sub(r"\x1b\[[0-9;]*m", "", text)
    words: dict[int, int] = {}
    for match in re.finditer(r"(?m)^\s*0x([0-9A-Fa-f]{8})\s*:\s*((?:[0-9A-Fa-f]{8}\s*)+)$", clean):
        address = int(match.group(1), 16)
        for index, word in enumerate(match.group(2).split()):
            words[address + 4 * index] = int(word, 16)
    return words


def describe(registers: dict[str, int]) -> list[str]:
    """Human-readable state from raw register values (any subset of REGISTERS)."""
    lines = []
    if "OPTSR" in registers:
        o = decode_optsr(registers["OPTSR"])
        lines.append(f"RDP 0x{o['rdp']:02X} = level {o['rdp_level']}")
        lines.append(f"BOR_LEV {o['bor_level']} = {BOR_THRESHOLDS[o['bor_level']]}")
        lines.append(f"IWDG1 {'software' if o['iwdg1_software'] else 'hardware (always on)'} start")
        if o["security"]:
            lines.append("SECURITY set: secure access mode enabled")
        if o["optchangeerr"]:
            lines.append("OPTCHANGEERR set: the last option change failed")
    if "WPSN" in registers:
        sectors = decode_wpsn(registers["WPSN"])
        lines.append("WRP sectors: " + (", ".join(map(str, sectors)) if sectors else "none"))
    for name, label in (("PRAR", "PCROP area"), ("SCAR", "secure area")):
        if name in registers:
            area = decode_area(registers[name])
            lines.append(f"{label}: " + ("disabled" if area is None else
                                         f"0x{area['start']:08X}-0x{area['end']:08X}"
                                         f"{' (erased on RDP regression)' if area['erase_on_regression'] else ''}"))
    if "BOOT" in registers:
        b = decode_boot(registers["BOOT"])
        lines.append(f"BOOT_ADD0 0x{b['boot_add0']:08X}, BOOT_ADD1 0x{b['boot_add1']:08X}")
    return lines


# --------------------------------------------------------------------------- plans

PROFILES = ("wrp", "rdp1", "rdp2")


@dataclass
class Step:
    title: str
    command: list[str] = field(default_factory=list)
    note: str = ""
    writes: bool = False
    confirmation: Optional[str] = None  # "yes" or the exact phrase to type


@dataclass
class Plan:
    profile: str
    expected: dict
    steps: list[Step]
    warnings: list[str]


READ_SPAN = REGISTERS["BOOT"] + 4 - REGISTERS["OPTSR"]


def read_command(cli: str, connect: str) -> list[str]:
    """One read of OPTSR_CUR..BOOT_CUR (10 words)."""
    return [cli, "-c", *connect.split(), "-r32", f"0x{REGISTERS['OPTSR']:08X}", f"0x{READ_SPAN:X}"]


def registers_from_words(words: dict[int, int]) -> dict[str, int]:
    return {name: words[address] for name, address in REGISTERS.items() if address in words}


def plan(profile: str, bor_level: Optional[int], board: str, cli: str = "STM32_Programmer_CLI",
         connect: str = "port=SWD mode=UR") -> Plan:
    if profile not in PROFILES:
        raise OptionBytesError(f"unknown profile {profile!r} (choose {', '.join(PROFILES)})")
    if bor_level is not None and bor_level not in BOR_THRESHOLDS:
        raise OptionBytesError("BOR level must be 0..3")
    if profile == "rdp2" and not re.fullmatch(r"[A-Za-z0-9_-]{3,32}", board or ""):
        raise OptionBytesError("RDP level 2 needs --board <name> (3-32 letters, digits, - or _) "
                               "for the typed confirmation")
    base = [cli, "-c", *connect.split()]
    rdp = {"wrp": RDP_LEVEL0, "rdp1": RDP_LEVEL1, "rdp2": RDP_LEVEL2}[profile]
    expected = {"rdp_level": rdp_level(rdp), "wrp_sectors": [0]}
    if bor_level is not None:
        expected["bor_level"] = bor_level
    warnings = []
    unverified = sorted(UNVERIFIED_FIELDS)
    warnings.append("Field name(s) " + ", ".join(unverified) + " are unconfirmed for this part: check them "
                    "against `-ob displ` on the first board before any write.")
    steps = [
        Step("Identify the target (must report device ID 0x483)", base, "read only"),
        Step("Show every option byte with the CLI's field names", base + ["-ob", "displ"], "read only"),
        Step("Read the option registers (OPTSR_CUR..BOOT_CUR)", read_command(cli, connect),
             "read only; decode with ./build.py protect --decode OPTSR=0x... WPSN=0x..."),
    ]
    steps.append(Step("Refuse unless RDP is level 0, no PCROP/secure area is set and SECURITY is clear",
                      [], "checked from the decoded registers"))
    if profile in ("rdp1", "rdp2"):
        steps.append(Step("Back up the persistent store (calibration) while flash is still readable",
                          base + ["-u", "0x08060000", "0x40000", f"{board or 'board'}-persist.bin"],
                          "read only; RDP regression from level 1 erases all internal flash"))
    first = [f"{OB_FIELD_WRP_SECTOR0}=0"]
    if bor_level is not None:
        first.append(f"{OB_FIELD_BOR}={bor_level}")
    steps.append(Step("Write-protect sector 0 (bootloader)" + (f", BOR level {bor_level}" if bor_level is not None
                                                              else ""),
                      base + ["-ob", *first], "reversible at level 0/1 over SWD", True, "yes"))
    steps.append(Step("Re-read and verify WPSN/OPTSR", read_command(cli, connect), "read only"))
    if profile == "rdp1":
        steps.append(Step("Raise readout protection to level 1", base + ["-ob", f"{OB_FIELD_RDP}=0x{RDP_LEVEL1:02X}"],
                          "reversible, but going back to level 0 mass-erases internal flash", True, "yes"))
    if profile == "rdp2":
        phrase = RDP2_PHRASE.format(board=board)
        steps.append(Step("Raise readout protection to level 2 (PERMANENT)",
                          base + ["-ob", f"{OB_FIELD_RDP}=0x{RDP_LEVEL2:02X}"],
                          "IRREVERSIBLE: SWD/JTAG disabled forever, option bytes frozen. Requires Rylan's "
                          "explicit decision.", True, phrase))
        warnings.append("RDP level 2 is permanent. It is not to be applied without Rylan's explicit decision.")
    if profile in ("rdp1", "rdp2"):
        steps.append(Step("Power-cycle, then re-read and verify OPTSR", read_command(cli, connect),
                          "read only (FLASH registers stay readable at level 1)"))
    return Plan(profile, expected, steps, warnings)


def verify(expected: dict, registers: dict[str, int]) -> list[str]:
    """Mismatches between a plan's expected state and read-back registers."""
    problems = []
    if "OPTSR" not in registers or "WPSN" not in registers:
        return ["OPTSR and WPSN must both be read back"]
    o = decode_optsr(registers["OPTSR"])
    if o["opt_busy"] or o["optchangeerr"]:
        problems.append("option change still busy or failed (OPT_BUSY/OPTCHANGEERR)")
    if o["rdp_level"] != expected["rdp_level"]:
        problems.append(f"RDP level {o['rdp_level']}, expected {expected['rdp_level']}")
    if "bor_level" in expected and o["bor_level"] != expected["bor_level"]:
        problems.append(f"BOR_LEV {o['bor_level']}, expected {expected['bor_level']}")
    protected = decode_wpsn(registers["WPSN"])
    if protected != expected["wrp_sectors"]:
        problems.append(f"WRP sectors {protected}, expected {expected['wrp_sectors']}")
    if o["security"]:
        problems.append("SECURITY is set")
    return problems


def confirm(step: Step, ask: Callable[[str], str]) -> bool:
    """True only when the operator types exactly what the step requires."""
    if step.confirmation is None:
        return True
    answer = ask(f"{step.title}\nType {step.confirmation!r} to continue: ")
    return answer.strip() == step.confirmation if step.confirmation != "yes" else answer.strip().lower() == "yes"


def preflight(registers: dict[str, int]) -> list[str]:
    """Reasons to refuse any protection change from the current state."""
    problems = []
    o = decode_optsr(registers.get("OPTSR", 0))
    if "OPTSR" not in registers:
        problems.append("OPTSR not read")
    elif o["rdp_level"] != 0:
        problems.append(f"RDP is already level {o['rdp_level']}")
    if o["security"]:
        problems.append("SECURITY (secure access mode) is set")
    for name in ("PRAR", "SCAR"):
        if name in registers and decode_area(registers[name]) is not None:
            problems.append(f"{name} defines a protected area")
    return problems
