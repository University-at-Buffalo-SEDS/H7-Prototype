"""Host tests for the boot-confirm policy (App/Src/boot_confirm.c) and its wiring."""
import os
import re
import subprocess
import unittest

from test_core_pure import CC, ROOT, build

WAIT, REQUESTED, LINK_UP, FALLBACK = 0, 1, 2, 3


@unittest.skipIf(CC is None, "no host C compiler")
class BootConfirmPolicy(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.exe = build("boot_confirm_harness.c", ["App/Src/boot_confirm.c"])

    def decide(self, *rows):
        text = "".join(" ".join(str(int(v)) for v in row) + "\n" for row in rows)
        out = subprocess.run([self.exe], input=text, capture_output=True, text=True, check=True).stdout.split("\n")
        self.assertEqual(out[len(rows)], "null 0")
        return [int(line) for line in out[:len(rows)]]

    # row: uptime_ms, host_packets, heartbeat_age_ms, host_connected, requested

    def test_link_up_confirms_after_minimum_uptime(self):
        self.assertEqual(self.decide((4999, 3, 5, 1, 0), (5000, 3, 5, 1, 0), (7000, 1, 1000, 1, 0)),
                         [WAIT, LINK_UP, LINK_UP])

    def test_link_up_needs_every_condition(self):
        self.assertEqual(self.decide(
            (6000, 0, 5, 1, 0),      # port open, but nothing from the host reached the endpoint
            (6000, 4, 5, 0, 0),      # packets earlier, port closed now
            (6000, 4, 1001, 1, 0),   # telemetry thread stalled: never confirm a hung image
            (9999, 4, 5000, 1, 0),
        ), [WAIT, WAIT, WAIT, WAIT])

    def test_fallback_unchanged(self):
        self.assertEqual(self.decide((9999, 0, 0, 0, 0), (10000, 0, 0, 0, 0), (10000, 0, 9000, 0, 0)),
                         [WAIT, FALLBACK, FALLBACK])

    def test_operator_request_wins(self):
        self.assertEqual(self.decide((0, 0, 0, 0, 1), (100, 0, 5000, 0, 1)), [REQUESTED, REQUESTED])

    def test_long_uptime_falls_back(self):
        # Any uptime past the fallback confirms (largest 32-bit tick).
        self.assertEqual(self.decide((0xFFFFFFFF, 0, 0, 0, 0)), [FALLBACK])


class BootConfirmWiring(unittest.TestCase):
    def read(self, rel):
        with open(os.path.join(ROOT, rel), encoding="utf-8") as f:
            return f.read()

    def test_minimum_uptime_exceeds_watchdog_period(self):
        header = self.read("App/Inc/boot_confirm.h")
        link_min = int(re.search(r"#define BOOT_CONFIRM_LINK_MIN_MS (\d+)u", header).group(1))
        fallback = int(re.search(r"#define BOOT_CONFIRM_FALLBACK_MS (\d+)u", header).group(1))
        iwdg = self.read("Core/Src/iwdg.c")
        prescaler = int(re.search(r"IWDG_PRESCALER_(\d+)", iwdg).group(1))
        reload = int(re.search(r"Init\.Reload = (\d+);", iwdg).group(1))
        iwdg_ms = prescaler * reload * 1000 // 32000  # LSI 32 kHz
        self.assertEqual(iwdg_ms, 4000)
        self.assertGreater(link_min, iwdg_ms)
        self.assertLess(link_min, fallback)

    def test_service_thread_uses_policy(self):
        app = self.read("App/Src/h7_app.c")
        self.assertIn("boot_confirm_decide(&in)", app)
        self.assertNotIn("CONFIRM_AFTER_MS", app)
        tel = self.read("App/Src/h7_telemetry.c")
        # Only commands the endpoint recognises count as link evidence.
        endpoint = tel[tel.index("static SedsResult board_endpoint"):tel.index("/* Implemented in h7_app.c. */")]
        self.assertLess(endpoint.index("default:"), endpoint.index("s_host_packets++"))


if __name__ == "__main__":
    unittest.main()
