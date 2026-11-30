"""Memory map sanity (Bootloader/board_config.h) and bootloader clock tree vs the IOC."""
import os
import re
import unittest

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def board():
    vals = {}
    for line in open(os.path.join(ROOT, "Bootloader/board_config.h")):
        m = re.match(r"#define (\w+) (0x[0-9A-Fa-f]+|\d+)u?\s*$", line.strip())
        if m:
            vals[m.group(1)] = int(m.group(2), 0)
    return vals


class BoardLayout(unittest.TestCase):
    def setUp(self):
        self.b = board()

    def test_suffixes_unique_for_tooling(self):
        for suffix in ("SLOT_A_BASE", "SLOT_A_SIZE", "PERSIST_BASE", "PERSIST_SIZE", "INTERNAL_FLASH_BASE"):
            hits = [k for k in self.b if k.endswith(suffix)]
            self.assertEqual(len(hits), 1, f"{suffix}: {hits}")

    def test_slots(self):
        b = self.b
        for s in ("A", "B"):
            base, size = b[f"BOARD_SLOT_{s}_BASE"], b[f"BOARD_SLOT_{s}_SIZE"]
            self.assertEqual((base - b["BOARD_HYPERFLASH_BASE"]) % b["BOARD_HYPERFLASH_SECTOR_BYTES"], 0)
            self.assertEqual(size % b["BOARD_HYPERFLASH_SECTOR_BYTES"], 0)
            self.assertLessEqual(base + size, b["BOARD_HYPERFLASH_BASE"] + b["BOARD_HYPERFLASH_BYTES"])
        self.assertLessEqual(b["BOARD_SLOT_A_BASE"] + b["BOARD_SLOT_A_SIZE"], b["BOARD_SLOT_B_BASE"])
        self.assertGreaterEqual(b["BOARD_SLOT_A_BASE"] - b["BOARD_HYPERFLASH_BASE"], b["BOARD_HYPERFLASH_SECTOR_BYTES"],
                                "keep the first HyperFlash sector as a guard (hybrid 4 KiB sectors)")
        for vt, base in (("BOARD_VECTOR_TABLE", "BOARD_SLOT_A_BASE"), ("BOARD_SLOT_B_VECTOR_TABLE", "BOARD_SLOT_B_BASE")):
            self.assertEqual(b[vt] - b[base], b["BOARD_IMAGE_HEADER_BYTES"])
            self.assertEqual(b[vt] % 1024, 0, "Cortex-M7 VTOR needs 1 KiB alignment for 163+ IRQs")

    def test_internal_flash_regions(self):
        b = self.b
        sector = b["BOARD_INTERNAL_SECTOR_BYTES"]
        regions = [(b["LAUNCHCORE_INTERNAL_FLASH_BASE"], b["LAUNCHCORE_BOOTLOADER_SIZE"]),
                   (b["BOARD_METADATA0_BASE"], b["BOARD_METADATA_BYTES"]),
                   (b["BOARD_METADATA1_BASE"], b["BOARD_METADATA_BYTES"]),
                   (b["BOARD_PERSIST_BASE"], b["BOARD_PERSIST_SIZE"]),
                   (b["BOARD_BOOTLOADER_STAGING_BASE"], b["BOARD_BOOTLOADER_STAGING_SIZE"])]
        end = b["LAUNCHCORE_INTERNAL_FLASH_BASE"] + b["LAUNCHCORE_INTERNAL_FLASH_SIZE"]
        for base, size in regions:
            self.assertEqual((base - b["LAUNCHCORE_INTERNAL_FLASH_BASE"]) % sector, 0)
            self.assertEqual(size % sector, 0)
            self.assertLessEqual(base + size, end)
        regions.sort()
        for (b1, s1), (b2, _) in zip(regions, regions[1:]):
            self.assertLessEqual(b1 + s1, b2)
        self.assertEqual(b["BOARD_PERSIST_SIZE"] % (2 * sector), 0, "persist needs two whole-sector banks")
        self.assertEqual(b["BOARD_FLASH_WRITE_ALIGNMENT"] % b["BOARD_INTERNAL_WRITE_BYTES"], 0)
        self.assertEqual(b["BOARD_FLASH_WRITE_ALIGNMENT"] % b["BOARD_HYPERFLASH_ECC_UNIT_BYTES"], 0)


class ClockTree(unittest.TestCase):
    """The bootloader programs the clock tree the app's SystemClock_Config() expects to find."""

    def test_bootloader_matches_ioc(self):
        ioc = {}
        for line in open(os.path.join(ROOT, "H7-Prototype.ioc")):
            if "=" in line:
                k, v = line.strip().split("=", 1)
                ioc[k] = v
        src = open(os.path.join(ROOT, "Bootloader/platform.c")).read()
        def val(field):
            m = re.search(r"osc\.PLL\." + field + r"\s*=\s*(\d+);", src)
            return m.group(1)
        self.assertEqual(val("PLLM"), ioc["RCC.DIVM1"])
        self.assertEqual(val("PLLN"), ioc["RCC.DIVN1"])
        self.assertEqual(val("PLLP"), ioc["RCC.DIVP1"])
        self.assertEqual(val("PLLQ"), ioc["RCC.DIVQ1"])
        self.assertEqual(val("PLLR"), ioc["RCC.DIVR1"])
        for name, key in (("AHBCLKDivider", "RCC.HPRE"), ("APB3CLKDivider", "RCC.D1PPRE"),
                          ("APB1CLKDivider", "RCC.D2PPRE1"), ("APB2CLKDivider", "RCC.D2PPRE2"),
                          ("APB4CLKDivider", "RCC.D3PPRE")):
            self.assertRegex(src, r"clk\." + name + r"\s*=\s*" + ioc[key] + ";")
        self.assertIn("PWR_DIRECT_SMPS_SUPPLY", src)
        self.assertIn("PWR_REGULATOR_VOLTAGE_SCALE0", src)
        self.assertEqual(ioc["RCC.PWR_Regulator_Voltage_Scale"], "PWR_REGULATOR_VOLTAGE_SCALE0")


if __name__ == "__main__":
    unittest.main()
