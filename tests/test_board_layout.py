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
                   (b["BOARD_PROVISION_BASE"], b["BOARD_PROVISION_SIZE"]),
                   (b["BOARD_BOOTLOADER_COPY_A_BASE"], b["BOARD_BOOTLOADER_STAGING_SIZE"]),
                   (b["BOARD_BOOTLOADER_COPY_B_BASE"], b["BOARD_BOOTLOADER_STAGING_SIZE"])]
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


class FirstBoot(unittest.TestCase):
    """What kept the application from starting on the first board."""

    @staticmethod
    def body(path, name):
        src = open(os.path.join(ROOT, path)).read()
        return src.split(name + "(void)\n{", 1)[1].split("\n}", 1)[0]

    def test_old_cache_contents_are_dropped_before_anything_else(self):
        body = self.body("Bootloader/board_port.c", "void launchcore_board_clock_init")
        self.assertLess(body.index("SCB_InvalidateDCache"), body.index("launchcore_stm32h7_clock_init"))

    def test_bootloader_led_is_released_before_the_jump(self):
        self.assertIn("breathe_start();", self.body("Bootloader/board_port.c", "void launchcore_board_clock_init"))
        body = self.body("Bootloader/board_port.c", "void launchcore_board_recovery_deinit")
        # Before the early return that skips the recovery links.
        self.assertLess(body.index("breathe_stop();"), body.index("return;"))

    def test_one_read_after_the_hyperram_delay_is_thrown_away(self):
        body = self.body("Bootloader/board_port.c", "bool launchcore_board_hyperram_controller_init")
        self.assertLess(body.index("memory_bus_read_delay"), body.index("HYPERRAM_MAPPED"))

    def test_fast_memory_clock_is_tried_before_mapped_mode(self):
        """The trial must end by itself: a mapped read without a strobe never does."""
        bus = open(os.path.join(ROOT, "Bootloader/memory_bus.c")).read()
        trial = bus[bus.index("static bool transfer("):bus.index("uint32_t memory_bus_flash_speed_up")]
        self.assertNotIn("0x7000", trial)
        self.assertNotIn("0x9000", trial)
        for name, reset in (("ram", "OSPI2"), ("flash", "OSPI1")):
            body = bus[bus.index(f"uint32_t memory_bus_{name}_speed_up"):].split("\n}\n")[0]
            self.assertLess(body.index("fast_clock("), body.index("back_to_slow("))
            self.assertIn(f"__HAL_RCC_{reset}_FORCE_RESET", bus)
            # The try at 100 MHz always ends at the clock the application starts with.
            body = bus[bus.index(f"bool memory_bus_{name}_try_max"):].split("\n}\n")[0]
            self.assertLess(body.index("max_clock("), body.index("back_to_fast("))

    def test_bootloader_hands_over_at_the_fast_clock(self):
        """The application restarts PLL2 while it runs from the flash."""
        body = self.body("Bootloader/board_port.c", "void launchcore_board_recovery_deinit")
        self.assertLess(body.index("memory_bus_all_fast();"), body.index("return;"))

    def test_full_speed_result_is_left_after_the_second_trial(self):
        """LaunchCore starts the RAM first, then the flash."""
        flash = self.body("Bootloader/board_port.c", "bool launchcore_board_hyperflash_controller_init")
        ram = self.body("Bootloader/board_port.c", "bool launchcore_board_hyperram_controller_init")
        self.assertLess(flash.index("memory_bus_flash_try_max("), flash.index("memory_bus_max_result_set(both)"))
        self.assertIn("memory_bus_max_result_set(false);", ram)
        self.assertNotIn("memory_bus_max_result_set(g_h7", ram)

    def test_application_takes_the_memories_to_full_speed_after_pll2(self):
        main = open(os.path.join(ROOT, "Core/Src/main.c")).read()
        body = main[main.index("int main(void)"):]
        self.assertLess(body.index("  PeriphCommonClock_Config();"), body.index("h7_memory_full_speed();"))
        self.assertLess(body.index("h7_memory_full_speed();"), body.index("MX_GPIO_Init();"))

    def test_first_stage_and_bootloader_agree(self):
        """Frozen: boards carry the first stage for good. A change here makes every
        new bootloader unusable on them."""
        layout = open(os.path.join(ROOT, "Bootloader/board_config.h")).read()
        config = open(os.path.join(ROOT, "Bootloader/board_launchcore_config.h")).read()
        cmake = open(os.path.join(ROOT, "cmake/launchcore_h7.cmake")).read()
        value = lambda text, name: int(re.search(rf"#define {name} (0x[0-9A-Fa-f]+)u", text)[1], 16)
        self.assertEqual(value(layout, "BOARD_BOOTLOADER_COPY_A_BASE"), 0x080A0000)
        self.assertEqual(value(layout, "BOARD_BOOTLOADER_COPY_B_BASE"), 0x080E0000)
        self.assertEqual(value(layout, "BOARD_BOOTLOADER_STAGING_SIZE"), 0x20000)
        self.assertEqual(value(config, "LAUNCHCORE_FIRST_STAGE_HANDOFF"), 0x20000080)
        self.assertEqual(value(config, "LAUNCHCORE_BOOTLOADER_RAM_BASE"), 0x24000000)
        self.assertIn("RAM_BASE 0x24000000 HANDOFF 0x20000080 STACK 0x20001000", cmake)

    def test_crc_state_is_set_before_bss_exists(self):
        body = self.body("App/Src/h7_boot_info.c", "bool launchcore_xip_external_ram_ready")
        self.assertLess(body.index("launchcore_crc32_self_test"), body.index("launchcore_boot_info_read"))

    def test_sd_thread_stack_fits_its_pool(self):
        """A ThreadX byte pool needs some of its bytes for itself."""
        def size(path, name):
            return eval(re.search(rf"#define {name} +([0-9*]+)", open(os.path.join(ROOT, path)).read())[1])
        stack = size("FileX/App/app_filex.c", "FX_APP_THREAD_STACK_SIZE")
        self.assertGreaterEqual(size("AZURE_RTOS/App/app_azure_rtos_config.h", "FX_APP_MEM_POOL_SIZE"), stack + 64)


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
