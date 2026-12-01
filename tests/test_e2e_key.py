"""App/Src/h7_e2e.c: the SEDSnet E2E key comes from the provisioning record;
the compiled-in development key is only a fallback in non-flight builds."""
import os
import re
import subprocess
import tempfile
import unittest

from test_core_pure import CC, ROOT
from test_tools_support import LAUNCHCORE

PROVISIONED, DEV_FALLBACK, NONE = 1, 2, 0
OK, ERR_NONE, ERR_CORRUPT = 0, 1, 2


def compile_harness(fallback):
    out = os.path.join(tempfile.mkdtemp(), "e2e")
    subprocess.run([CC, "-std=c11", "-Wall", "-Wextra", "-Werror", "-O1", f"-DH7_E2E_DEV_FALLBACK={fallback}",
                    "-I", os.path.join(ROOT, "tests/native/stubs"), "-I", os.path.join(ROOT, "App/Inc"),
                    "-I", str(LAUNCHCORE / "bootloader" / "include"),
                    os.path.join(ROOT, "tests/native/e2e_key_harness.c"), os.path.join(ROOT, "App/Src/h7_e2e.c"),
                    "-o", out], check=True)
    return out


@unittest.skipIf(CC is None, "no host C compiler")
@unittest.skipIf(LAUNCHCORE is None or not (LAUNCHCORE / "bootloader/include/launchcore/provision.h").is_file(),
                 "LaunchCore 3.0 not fetched")
class E2EKeySource(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.bench = compile_harness(1)
        cls.flight = compile_harness(0)

    def run_cases(self, exe, *rows):
        text = "".join(" ".join(str(v) for v in row) + "\n" for row in rows)
        out = subprocess.run([exe], input=text, capture_output=True, text=True, check=True).stdout.split()
        return [tuple(out[i:i + 4]) for i in range(0, len(out), 4)]

    def test_provisioned_key_wins_in_every_build(self):
        for exe in (self.bench, self.flight):
            self.assertEqual(self.run_cases(exe, (OK, 32, 1, "12345678"), (OK, 32, 0, "0")),
                             [(str(PROVISIONED), "12345678", "10", "2f"),
                              (str(PROVISIONED), "48370001", "10", "2f")])

    def test_bench_falls_back_to_dev_key(self):
        rows = [(ERR_NONE, 0, 0, "0"), (ERR_CORRUPT, 0, 0, "0"), (OK, 16, 0, "0")]
        self.assertEqual(self.run_cases(self.bench, *rows), [(str(DEV_FALLBACK), "48370001", "d0", "ef")] * 3)

    def test_flight_has_no_key_without_provisioning(self):
        rows = [(ERR_NONE, 0, 0, "0"), (ERR_CORRUPT, 0, 0, "0"), (OK, 16, 0, "0"), (OK, 64, 0, "0")]
        self.assertEqual(self.run_cases(self.flight, *rows), [(str(NONE), "00000000", "00", "00")] * 4)


class Wiring(unittest.TestCase):
    def read(self, rel):
        with open(os.path.join(ROOT, rel), encoding="utf-8") as f:
            return f.read()

    def test_application_reads_but_never_writes_the_record(self):
        driver = self.read("App/Src/h7_storage_driver.c")
        self.assertIn(".provision_base = BOARD_PROVISION_BASE", driver)
        writable = driver[driver.index("internal_writable[] = {"):]
        writable = writable[:writable.index("};")]
        self.assertNotIn("PROVISION", writable)

    def test_telemetry_never_talks_in_the_clear_without_a_key(self):
        text = self.read("App/Src/h7_telemetry.c")
        self.assertIn("if (h7_e2e_load_key(key, &key_id) == H7_E2E_KEY_NONE) return false;", text)
        self.assertIn("memset(key, 0, sizeof(key));", text)
        # Only h7_e2e.c sees the development key array.
        self.assertIsNone(re.search(r"\bg_h7_e2e_key\b", text))


if __name__ == "__main__":
    unittest.main()
