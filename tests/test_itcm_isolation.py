"""The HyperFlash programming path must never execute from the HyperFlash.

While a page program or an erase slice runs, OCTOSPI1 is out of memory-mapped
mode, so any instruction fetch from 0x90000000.. faults. The routines live in
.itcm_text (ITCM, 0x00000000..0x0000FFFF); this test disassembles every linked
application ELF and fails if a branch/call inside .itcm_text targets an address
outside ITCM, or if a literal-pool load could jump there via `bx`/`blx reg`
(register-indirect branches are rejected outright: they cannot be checked).
"""
import glob
import os
import re
import shutil
import subprocess
import unittest

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
ITCM_END = 0x00010000
BRANCH = re.compile(r"^\s*([0-9a-f]+):\s+(?:[0-9a-f]{4}\s?){1,2}\s+(b[a-z.]*|bl|blx|cbn?z)\s+([0-9a-f]+)?", re.I)


def objdump():
    for cand in ("arm-none-eabi-objdump",
                 "/opt/ST/STM32CubeCLT_1.20.0/GNU-tools-for-STM32/bin/arm-none-eabi-objdump"):
        path = shutil.which(cand) or (cand if os.path.exists(cand) else None)
        if path:
            return path
    return None


def app_elfs():
    elfs = []
    for pattern in ("build/*/H7-Prototype.elf", "build/*/H7-Prototype-slotB.elf"):
        elfs.extend(glob.glob(os.path.join(ROOT, pattern)))
    return sorted(elfs)


class ItcmIsolation(unittest.TestCase):
    def test_itcm_code_never_leaves_itcm(self):
        tool = objdump()
        elfs = app_elfs()
        if tool is None or not elfs:
            self.skipTest("needs arm-none-eabi-objdump and a built application ELF")
        for elf in elfs:
            out = subprocess.run([tool, "-d", "-j", ".itcm_text", elf], capture_output=True, text=True,
                                 check=True).stdout
            self.assertIn("hb_flash_program_page", out, f"{elf}: HyperFlash routines not in ITCM")
            bad = []
            for line in out.splitlines():
                m = BRANCH.match(line)
                if not m:
                    if re.search(r"\b(bx|blx)\s+r(?!14\b|lr\b)\d+", line) or re.search(r"\b(bx|blx)\s+(r[0-9]|r1[0-2]|ip)\b", line):
                        bad.append(line.strip())
                    continue
                target = m.group(3)
                if target is None:
                    continue
                if int(target, 16) >= ITCM_END:
                    bad.append(line.strip())
            self.assertEqual(bad, [], f"{elf}: .itcm_text branches outside ITCM:\n" + "\n".join(bad))


if __name__ == "__main__":
    unittest.main()
