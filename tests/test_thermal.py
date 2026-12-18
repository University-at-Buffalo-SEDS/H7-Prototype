"""Host tests for the thermal protection policy (App/Src/h7_thermal.c) and its wiring."""
import os
import re
import subprocess
import tempfile
import unittest

from test_core_pure import CC, ROOT


def build():
    out = os.path.join(tempfile.mkdtemp(), "thermal")
    subprocess.run([CC, "-std=c11", "-Wall", "-Wextra", "-Werror", "-O1", "-DH7_THERMAL_HOST_TEST",
                    "-I", os.path.join(ROOT, "App/Inc"), os.path.join(ROOT, "tests/native/thermal_harness.c"),
                    os.path.join(ROOT, "App/Src/h7_thermal.c"), "-lm", "-o", out], check=True)
    return out


@unittest.skipIf(CC is None, "no host C compiler")
class ThermalPolicy(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.exe = build()

    def run_rows(self, rows):
        text = "".join(" ".join(str(v) for v in row) + "\n" for row in rows)
        out = subprocess.run([self.exe], input=text, capture_output=True, text=True, check=True).stdout.splitlines()
        steps = [tuple(int(v) for v in line.split()) for line in out if not line.startswith(("map", "restart"))]
        mapping = [tuple(int(v) for v in line.split()[1:]) for line in out if line.startswith("map")]
        return steps, mapping

    def steps(self, rows):
        return [s for s, _ in self.run_rows(rows)[0]]

    def test_slows_once_a_second_from_90(self):
        rows = [(1000 + 250 * i, 91) for i in range(20)]
        self.assertEqual(self.steps(rows), [1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 4, 4, 4, 4])

    def test_slows_at_every_reading_from_the_100_c_limit(self):
        self.assertEqual(self.steps([(1000 + 250 * i, 100) for i in range(6)]), [1, 2, 3, 4, 4, 4])

    def test_holds_between_the_limits_and_steps_up_when_cool(self):
        rows = [(1000, 91), (2000, 91), (3000, 88), (9000, 88), (9250, 85), (12000, 85), (12250, 85),
                (15250, 50), (18250, 50)]
        self.assertEqual(self.steps(rows), [1, 2, 2, 2, 1, 1, 0, 0, 0])

    def test_settles_where_the_temperature_holds(self):
        rows, step, t = [], 0, 1000
        temp_for = {0: 95, 1: 88, 2: 84, 3: 80, 4: 78}
        for _ in range(200):
            rows.append((t, temp_for[step]))
            step = self.steps(rows)[-1]
            t += 250
        self.assertTrue(all(s <= 1 for s in self.steps(rows)))

    def test_critical_goes_straight_to_the_slowest_step(self):
        steps, _ = self.run_rows([(1000, 40), (1250, 115), (1500, 114), (5000, 85), (8000, 85)])
        self.assertEqual(steps, [(0, 0), (4, 1), (4, 0), (3, 0), (2, 0)])

    def test_one_adc3_sample_at_critical_only_slows(self):
        # (ms, hotter sensor, DTS): ADC3 alone at 120 C once is treated as the limit.
        steps, _ = self.run_rows([(1000, 40, 40), (1250, 120, 80), (1500, 50, 50)])
        self.assertEqual(steps, [(0, 0), (1, 0), (1, 0)])

    def test_two_critical_readings_in_a_row_are_critical(self):
        steps, _ = self.run_rows([(1000, 40, 40), (1250, 120, 80), (1500, 118, "nan")])
        self.assertEqual(steps, [(0, 0), (1, 0), (4, 1)])

    def test_the_dts_alone_confirms_critical(self):
        steps, _ = self.run_rows([(1000, 40, 40), (1250, 116, 116)])
        self.assertEqual(steps, [(0, 0), (4, 1)])

    def restart(self, marker, ok, dts):
        out = subprocess.run([self.exe], input=f"restart {marker} {ok} {dts}\n", capture_output=True, text=True,
                             check=True).stdout.splitlines()
        return int(out[0].split()[1])

    def test_start_up_check(self):
        none, report, down = 0, 1, 2
        self.assertEqual(self.restart(0, 1, 120), none)    # no thermal power-down before
        self.assertEqual(self.restart(1, 1, 105), down)    # still at the restart limit
        self.assertEqual(self.restart(1, 1, 104.9), report)
        self.assertEqual(self.restart(1, 0, 120), report)  # unreadable: start and report it

    def test_unreadable_sensor_counts_as_hot_but_not_critical(self):
        steps, _ = self.run_rows([(1000 * i, "nan") for i in range(1, 8)])
        self.assertEqual(steps, [(0, 0), (0, 0), (0, 0), (1, 0), (2, 0), (3, 0), (4, 0)])
        self.assertEqual(self.steps([(1000, "nan"), (2000, "nan"), (3000, "nan"), (4000, 50), (5000, "nan")]),
                         [0, 0, 0, 0, 0])

    def test_first_reading_is_not_held_back(self):
        self.assertEqual(self.steps([(5, 91), (300, 91), (1005, 91)]), [1, 1, 2])

    def test_step_table(self):
        _, mapping = self.run_rows([])
        self.assertEqual(mapping, [(0, 1, 0), (1, 2, 0), (2, 2, 1), (3, 2, 2), (4, 2, 3)])


class ThermalWiring(unittest.TestCase):
    def read(self, rel):
        with open(os.path.join(ROOT, rel), encoding="utf-8") as f:
            return f.read()

    def test_limits_stay_below_the_rated_junction_temperature(self):
        header = self.read("App/Inc/h7_thermal.h")
        value = {k: float(v) for k, v in re.findall(r"#define H7_THERMAL_(\w+)_C ([\d.]+)f", header)}
        self.assertLess(value["COOL"], value["HOT"])
        self.assertLess(value["HOT"], value["LIMIT"])
        self.assertEqual(value["LIMIT"], 100.0)  # Rylan: hotter wears the H7 out, risk of thermal runaway
        self.assertEqual(value["CRITICAL"], 115.0)  # emergency power-down
        self.assertLess(value["LIMIT"], value["RESTART"])
        self.assertLess(value["RESTART"], value["CRITICAL"])

    def test_service_thread_polls_it(self):
        app = self.read("App/Src/h7_app.c")
        self.assertIn("h7_thermal_poll(&s_sensors, now)", app)
        self.assertIn("h7_thermal_boot_check()", app)
        self.assertIn("SEDS_DT_H7_SENSORS", app)
        self.assertIn("h7_thermal_threadx_init(byte_pool)", app)

    def test_emergency_reports_then_powers_down(self):
        src = self.read("App/Src/h7_thermal.c")
        body = src[src.index("static void emergency"):src.index("void h7_thermal_poll")]
        order = [body.index(k) for k in ("stop_outputs()", "SEDS_DT_GENERIC_ERROR", "tx_thread_sleep", "power_down()")]
        self.assertEqual(order, sorted(order))
        self.assertNotIn("FLASH->OPT", src)  # no option byte changes (FZ_IWDG_SDBY stays as it is)
        self.assertIn("capture_state() != ADC_CAP_STATE_IDLE", body)  # waits (bounded) for the SD file to close

    def test_power_down_arms_the_watchdog_first(self):
        # The start-up check runs before MX_IWDG1_Init and the reset out of Standby
        # stops a software-started IWDG: power_down() must start it itself.
        src = self.read("App/Src/h7_thermal.c")
        body = src[src.index("static void power_down"):src.index("static float hottest")]
        order = [body.index(k) for k in ("set_marker()", "arm_watchdog()", "PENDSTCLR", "HAL_PWR_EnterSTANDBYMode")]
        self.assertEqual(order, sorted(order))
        marker = src[src.index("static void set_marker"):src.index("static void power_down")]
        self.assertLess(marker.index("PWR_CR1_DBP"), marker.index("RTC->BKP30R = SHUTDOWN_MAGIC"))
        emergency = src[src.index("static void emergency"):src.index("void h7_thermal_poll")]
        self.assertLess(emergency.index("set_marker()"), emergency.index("stop_outputs()"))
        arm = src[src.index("static void arm_watchdog"):src.index("static void power_down")]
        for k in ("0xCCCCu", "0x5555u", "PR = 4u", "RLR = 2000u", "0xAAAAu"):
            self.assertIn(k, arm)

    def test_clock_step_never_raises_the_bus_clock(self):
        src = self.read("App/Src/h7_thermal.c")
        body = src[src.index("static void set_cpu_divider"):src.index("/* Sleeps the CPU")]
        slow = body.index("write_d1cfgr(RCC_D1CFGR_D1CPRE, RCC_SYSCLK_DIV2)")
        self.assertLess(slow, body.index("write_d1cfgr(RCC_D1CFGR_HPRE, RCC_HCLK_DIV1)"))
        fast = body.index("write_d1cfgr(RCC_D1CFGR_HPRE, RCC_HCLK_DIV2)")
        self.assertLess(fast, body.index("write_d1cfgr(RCC_D1CFGR_D1CPRE, RCC_SYSCLK_DIV1)"))

    def test_bootloader_runs_launchcore_thermal(self):
        cfg = self.read("Bootloader/board_launchcore_config.h")
        self.assertIn("#define LAUNCHCORE_THERMAL 1", cfg)
        self.assertIn("#define LAUNCHCORE_THERMAL_POWER_DOWN 1", cfg)
        cmake = self.read("cmake/launchcore_h7.cmake")
        for src in ("bootloader/src/thermal.c", "bootloader/src/thermal_boot.c", "stm32h7/stm32h7_thermal.c"):
            self.assertIn(src, cmake)
        # Same marker and restart temperature as the bootloader's (LaunchCore defaults).
        thermal = self.read("App/Src/h7_thermal.c")
        self.assertIn("0x54484F54u", thermal)
        self.assertIn("h7_boot_after_thermal_shutdown()", thermal)

    def test_status_reports_the_real_cpu_clock(self):
        app = self.read("App/Src/h7_app.c")
        self.assertIn("s[63] = (uint8_t)(h7_cpu_hz() / 5000000u);", app)
        self.assertNotIn("HAL_RCC_GetSysClockFreq", app)


def build_sensors():
    out = os.path.join(tempfile.mkdtemp(), "sensors")
    subprocess.run([CC, "-std=c11", "-Wall", "-Wextra", "-Werror", "-O1", "-DH7_SENSORS_HOST_TEST",
                    "-I", os.path.join(ROOT, "App/Inc"), os.path.join(ROOT, "tests/native/sensors_harness.c"),
                    os.path.join(ROOT, "App/Src/h7_sensors.c"), "-lm", "-o", out], check=True)
    return out


@unittest.skipIf(CC is None, "no host C compiler")
class AdcSensorMath(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.exe = build_sensors()

    def calc(self, *rows):
        text = "".join(" ".join(str(v) for v in r) + "\n" for r in rows)
        out = subprocess.run([self.exe], input=text, capture_output=True, text=True, check=True).stdout.split("\n")
        return [line.split() for line in out if line]

    def test_12_bit_calibration(self):
        # Calibrated at 3.3 V: VREFINT 1.2 V -> 1489; sensor 30 C -> 900, 130 C -> 1200.
        # Measured against the 3.0 V REF3430: VREFINT -> 1638; a sensor voltage of 0.8462 V (80 C) -> 1155.
        (ok, temp, vref), = self.calc((900, 1200, 1489, 1155, 1638))
        self.assertEqual(ok, "ok")
        self.assertAlmostEqual(float(vref), 3.0, delta=0.005)
        self.assertAlmostEqual(float(temp), 80.0, delta=0.6)

    def test_16_bit_calibration_gives_the_same(self):
        (ok, temp, vref), = self.calc((900 * 16, 1200 * 16, 1489 * 16, 1155, 1638))
        self.assertEqual(ok, "ok")
        self.assertAlmostEqual(float(vref), 3.0, delta=0.005)
        self.assertAlmostEqual(float(temp), 80.0, delta=0.6)

    def test_nonsense_is_refused(self):
        self.assertEqual(self.calc((1200, 900, 1489, 1100, 1638), (900, 1200, 0, 1100, 1638),
                                   (900, 1200, 1489, 1100, 0), (900, 1200, 1489, 5000, 1638),
                                   (900, 1200, 1489, 4095, 1638)),
                         [["bad"]] * 5)
