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


if __name__ == "__main__":
    unittest.main()
