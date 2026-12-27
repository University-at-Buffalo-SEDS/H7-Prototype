"""Regenerating with STM32CubeMX must not break the firmware.

- every board hook lives in a USER CODE block and is still present
- the IOC still disables the init calls the application must not make
  (OCTOSPI1/2 are owned by the bootloader and execute-in-place; SD init is
  deferred to the SD thread; IWDG1 starts after the app initialises)
- the checked-in IOC matches tools/gen_ioc.py (the generator is the reviewable
  source of the pin/peripheral decisions)
"""
import os
import re
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def load_ioc(path):
    out = {}
    with open(path) as f:
        for line in f:
            line = line.rstrip("\n")
            if "=" in line and not line.startswith("#"):
                k, v = line.split("=", 1)
                out[k] = v
    return out


class RegenerationSafety(unittest.TestCase):
    def test_user_code_hooks_present(self):
        r = subprocess.run([sys.executable, os.path.join(ROOT, "tools/apply_user_code.py"), "--check"],
                           capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stderr)

    def test_forbidden_init_calls_disabled(self):
        ioc = load_ioc(os.path.join(ROOT, "H7-Prototype.ioc"))
        funcs = ioc["ProjectManager.functionlistsort"].split(",")
        flags = {f.split("-")[1]: f.split("-")[3] for f in funcs}
        for fn in ("MX_OCTOSPI1_Init", "MX_OCTOSPI2_Init", "MX_SDMMC1_SD_Init", "MX_IWDG1_Init"):
            self.assertEqual(flags.get(fn), "true", f"{fn} must be 'do not generate call'")
        main = open(os.path.join(ROOT, "Core/Src/main.c")).read()
        body = main[main.index("int main(void)"):main.index("MX_ThreadX_Init();")]
        for fn in ("MX_OCTOSPI1_Init()", "MX_OCTOSPI2_Init()", "MX_SDMMC1_SD_Init()", "MX_IWDG1_Init()"):
            self.assertNotIn(fn, body)

    def test_ioc_invariants(self):
        ioc = load_ioc(os.path.join(ROOT, "H7-Prototype.ioc"))
        self.assertEqual(ioc["RCC.SupplySource"], "PWR_DIRECT_SMPS_SUPPLY")
        self.assertEqual(ioc["RCC.QSPICLockSelection"], "RCC_OSPICLKSOURCE_D1HCLK",
                         "OCTOSPI must not be clocked from a PLL the app reprograms while executing in place")
        self.assertEqual(ioc["CORTEX_M7.CPU_DCache"], "Enabled")
        self.assertEqual(ioc["CORTEX_M7.BaseAddress_S-Cortex_Memory_Protection_Unit_Region3_Settings_S"], "0x30000000")
        self.assertEqual(ioc["CORTEX_M7.IsCacheable_S-Cortex_Memory_Protection_Unit_Region3_Settings_S"],
                         "MPU_ACCESS_NOT_CACHEABLE")
        self.assertEqual(ioc["ADC1.ConversionDataManagement"], "ADC_CONVERSIONDATA_DMA_CIRCULAR")
        self.assertEqual(ioc["OCTOSPI1.LatencyMode"], "HAL_OSPI_VARIABLE_LATENCY")

    def test_ioc_matches_generator(self):
        with tempfile.TemporaryDirectory() as d:
            out = os.path.join(d, "gen.ioc")
            subprocess.run([sys.executable, os.path.join(ROOT, "tools/gen_ioc.py"), out], check=True,
                           capture_output=True)
            gen = load_ioc(out)
        ioc = load_ioc(os.path.join(ROOT, "H7-Prototype.ioc"))
        skip = re.compile(r"^(Mcu\.Pin\d+|Mcu\.IP\d+|.*IPParameters|.*_SwParameter|ProjectManager\.Project.*)$")
        def same(k, a, b):
            if b is None:
                return False
            if k.endswith("GPIOParameters"):  # CubeMX reorders this list
                return sorted(a.split(",")) == sorted(b.split(","))
            return a == b
        diffs = [(k, v, ioc.get(k)) for k, v in gen.items() if not skip.match(k) and not same(k, v, ioc.get(k))]
        self.assertEqual(diffs, [], "H7-Prototype.ioc and tools/gen_ioc.py disagree")
        self.assertEqual(sorted(v for k, v in gen.items() if re.match(r"^Mcu\.IP\d+$", k)),
                         sorted(v for k, v in ioc.items() if re.match(r"^Mcu\.IP\d+$", k)))


# U2 (REF3430) drives VREF+. The MCU's own reference buffer (VREFBUF) drives the same pin, so
# enabling it would damage the board: no source names it, its clock enable or its address.
VREFBUF = re.compile(r"VREFBUF|RCC_VREF_CLK|RCC_APB4(?:LP)?ENR_VREF|APB4_GRP1_PERIPH_VREF|0x58003C0", re.IGNORECASE)
VREFBUF_FOLDERS = ("App", "Core", "Bootloader", "HwTest", "FileX", "USBX", "AZURE_RTOS", "cmake")
VREFBUF_SUFFIXES = (".c", ".h", ".cpp", ".s", ".S", ".ld", ".txt", ".cmake", ".py", ".json")
# VREFBUF_CSR and VREFBUF_CCR (RM0468): never in a built image.
VREFBUF_WORDS = (0x58003C00, 0x58003C04)


def vrefbuf_files(root):
    files = [Path(root) / "H7-Prototype.ioc"]
    for folder in VREFBUF_FOLDERS:
        files += [f for f in (Path(root) / folder).rglob("*") if f.is_file() and f.suffix in VREFBUF_SUFFIXES]
    return files


def vrefbuf_lines(root):
    """'path:line' of every source line under root that names VREFBUF."""
    return [f"{f.relative_to(Path(root))}:{n}" for f in vrefbuf_files(root)
            for n, line in enumerate(f.read_text(errors="replace").splitlines(), 1) if VREFBUF.search(line)]


def image_holds_vrefbuf(image):
    data = Path(image).read_bytes()
    return any(word.to_bytes(4, "little") in data for word in VREFBUF_WORDS)


class TestExternalReference(unittest.TestCase):
    def test_nothing_uses_vrefbuf(self):
        """U2 (REF3430) drives VREF+. The MCU's own reference buffer (VREFBUF)
        drives the same pin, so enabling it would damage the board."""
        self.assertGreater(len(vrefbuf_files(ROOT)), 50)
        self.assertEqual(vrefbuf_lines(ROOT), [])

    def test_the_source_check_finds_what_it_must(self):
        """A planted VREFBUF line fails in every kind of source the HwTest image is built from
        (SparkCore checked these before its rules became generic)."""
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            planted = {"HwTest/src/a.c": "VREFBUF->CSR |= VREFBUF_CSR_ENVR;", "HwTest/src/b.S": "ldr r0, =0x58003C00",
                       "HwTest/hwtest.ld": "VREFBUF_REG = 0x58003C00;", "HwTest/board.json": '"x": "RCC_APB4ENR_VREFEN"',
                       "HwTest/gen.py": "RCC_VREF_CLK_ENABLE = 1", "App/c.h": "__HAL_RCC_VREF_CLK_ENABLE();",
                       "cmake/d.cmake": "# APB4_GRP1_PERIPH_VREF"}
            for name, line in planted.items():
                (root / name).parent.mkdir(parents=True, exist_ok=True)
                (root / name).write_text(line + "\n")
            (root / "H7-Prototype.ioc").write_text("")
            self.assertEqual(sorted(u.split(":")[0] for u in vrefbuf_lines(root)), sorted(planted))

    def test_the_image_check_finds_what_it_must(self):
        with tempfile.TemporaryDirectory() as tmp:
            image = Path(tmp) / "a.bin"
            image.write_bytes(b"\x00" * 16 + (0x58003C00).to_bytes(4, "little"))
            self.assertTrue(image_holds_vrefbuf(image))
            image.write_bytes(b"\x00" * 16 + (0x58003C04).to_bytes(4, "little") + (0x46007400).to_bytes(4, "little"))
            self.assertTrue(image_holds_vrefbuf(image))  # VREFBUF_CCR
            image.write_bytes(b"\x00" * 16 + (0x58003800).to_bytes(4, "little"))
            self.assertFalse(image_holds_vrefbuf(image))

    def test_built_images_hold_no_vrefbuf_address(self):
        """Built images (app, slot B, bootloader, HwTest; build/*/*.bin, or the files in
        H7_IMAGES=a.bin:b.bin) never hold the VREFBUF register addresses."""
        given = [Path(p) for p in os.environ.get("H7_IMAGES", "").split(os.pathsep) if p]
        images = given or sorted((Path(ROOT) / "build").glob("*/*.bin"))
        if not images:
            self.skipTest("no built images (./build.py build, or set H7_IMAGES)")
        self.assertEqual([str(i) for i in images if image_holds_vrefbuf(i)], [])


if __name__ == "__main__":
    unittest.main()
