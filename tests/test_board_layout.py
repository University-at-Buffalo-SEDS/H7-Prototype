"""Memory map sanity (Bootloader/board_config.h) and bootloader clock tree vs the IOC."""
import glob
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


def launchcore_clock_header():
    """LaunchCore's stm32h7_clock.h from a configured build dir (None if not fetched)."""
    for cand in sorted(glob.glob(os.path.join(
            ROOT, "build/*/_deps/sedslaunchcore-src/bootloader/include/launchcore/drivers/stm32h7_clock.h"))):
        return open(cand).read()
    return None


class ClockTree(unittest.TestCase):
    """The bootloader programs the clock tree the app's SystemClock_Config() expects to find.

    Bootloader/board_port.c uses LaunchCore's LAUNCHCORE_STM32H7_CLOCK_H7_PROTOTYPE,
    so its values are compared with the IOC."""

    def test_board_port_uses_h7_prototype_clock(self):
        src = open(os.path.join(ROOT, "Bootloader/board_port.c")).read()
        self.assertIn("LAUNCHCORE_STM32H7_CLOCK_H7_PROTOTYPE", src)
        self.assertIn("launchcore_stm32h7_clock_init", src)

    def test_bootloader_matches_ioc(self):
        hdr = launchcore_clock_header()
        if hdr is None:
            self.skipTest("LaunchCore not fetched yet (run ./build.py build)")
        ioc = {}
        for line in open(os.path.join(ROOT, "H7-Prototype.ioc")):
            if "=" in line:
                k, v = line.strip().split("=", 1)
                ioc[k] = v
        start = hdr.index("#define LAUNCHCORE_STM32H7_CLOCK_H7_PROTOTYPE")
        macro = hdr[start:hdr.index("}", start)]
        def field(name):
            m = re.search(r"\." + name + r"\s*=\s*([A-Za-z0-9_]+?)u?\s*,", macro)
            self.assertIsNotNone(m, name)
            return m.group(1)
        self.assertEqual(field("pllm"), ioc["RCC.DIVM1"])
        self.assertEqual(field("plln"), ioc["RCC.DIVN1"])
        self.assertEqual(field("pllp"), ioc["RCC.DIVP1"])
        self.assertEqual(field("pllq"), ioc["RCC.DIVQ1"])
        self.assertEqual(field("pllr"), ioc["RCC.DIVR1"])
        for name, key in (("ahb_div", "RCC.HPRE"), ("apb3_div", "RCC.D1PPRE"),
                          ("apb1_div", "RCC.D2PPRE1"), ("apb2_div", "RCC.D2PPRE2"),
                          ("apb4_div", "RCC.D3PPRE")):
            self.assertEqual(field(name), ioc[key], name)
        self.assertEqual(field("supply"), "PWR_DIRECT_SMPS_SUPPLY")
        self.assertEqual(field("voltage_scale"), "PWR_REGULATOR_VOLTAGE_SCALE0")
        self.assertEqual(field("hse_state"), "RCC_HSE_BYPASS")
        self.assertEqual(ioc["RCC.PWR_Regulator_Voltage_Scale"], "PWR_REGULATOR_VOLTAGE_SCALE0")


if __name__ == "__main__":
    unittest.main()
