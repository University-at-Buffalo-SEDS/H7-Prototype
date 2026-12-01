"""Option-byte decoding and the dry-run protection plan (tools/option_bytes.py,
./build.py protect). Nothing here, and nothing under test, talks to a device."""
import io
import subprocess
import unittest
from contextlib import redirect_stdout
from unittest import mock

from test_tools_support import load_build_module

import option_bytes as ob

build = load_build_module()
QUIET = build.UI("off")


def optsr(rdp=0xAA, bor=0, iwdg_sw=True, security=False, busy=False):
    return (rdp << 8) | (bor << 2) | (iwdg_sw << 4) | (security << 21) | int(busy)


class DecodeTests(unittest.TestCase):
    def test_registers_match_rm0468(self):
        # FLASH base 0x52002000 + offsets from the CMSIS FLASH_TypeDef.
        self.assertEqual(ob.REGISTERS, {"OPTSR": 0x5200201C, "PRAR": 0x52002028, "SCAR": 0x52002030,
                                        "WPSN": 0x52002038, "BOOT": 0x52002040})

    def test_rdp_levels(self):
        for rdp, level in ((0xAA, 0), (0xBB, 1), (0x55, 1), (0x00, 1), (0xCC, 2)):
            self.assertEqual(ob.decode_optsr(optsr(rdp=rdp))["rdp_level"], level)

    def test_optsr_fields(self):
        d = ob.decode_optsr(optsr(rdp=0xBB, bor=3, iwdg_sw=False, security=True, busy=True))
        self.assertEqual((d["rdp"], d["bor_level"], d["iwdg1_software"], d["security"], d["opt_busy"]),
                         (0xBB, 3, False, True, True))

    def test_wpsn_and_areas(self):
        self.assertEqual(ob.decode_wpsn(0xFF), [])
        self.assertEqual(ob.decode_wpsn(0xFE), [0])
        self.assertEqual(ob.decode_wpsn(0x00), list(range(8)))
        self.assertIsNone(ob.decode_area(0x000000FF))  # START > END: disabled
        area = ob.decode_area((1 << 31) | (0x00F << 16) | 0x000)
        self.assertEqual((area["start"], area["end"], area["erase_on_regression"]),
                         (0x08000000, 0x08000FFF, True))
        self.assertEqual(ob.decode_boot(0x1FF00800), {"boot_add0": 0x08000000, "boot_add1": 0x1FF00000})

    def test_parse_r32_output(self):
        # Shape of STM32_Programmer_CLI -r32 output (synthetic values, ANSI colour codes included).
        text = ("      -------------------------------------------------------------------\n"
                "Reading 32-bit memory content\n  Size          : 40 Bytes\n  Address:      : 0x5200201C\n\n"
                "\x1b[39;49m0x5200201C : 1BC6AAF0 1BC6AAF0 00000000 000000FF\n"
                "0x5200202C : 000000FF 000000FF 000000FF 000000FF\n"
                "0x5200203C : 000000FE 1FF00800\n")
        regs = ob.registers_from_words(ob.parse_r32_output(text))
        self.assertEqual(regs, {"OPTSR": 0x1BC6AAF0, "PRAR": 0x000000FF, "SCAR": 0x000000FF,
                                "WPSN": 0x000000FF, "BOOT": 0x1FF00800})
        self.assertEqual(ob.parse_r32_output("Error: No STM32 target found!"), {})

    def test_describe_and_preflight(self):
        regs = {"OPTSR": optsr(), "WPSN": 0xFF, "PRAR": 0xFF, "SCAR": 0xFF}
        text = "\n".join(ob.describe(regs))
        self.assertIn("level 0", text)
        self.assertIn("WRP sectors: none", text)
        self.assertEqual(ob.preflight(regs), [])
        self.assertIn("already level 1", ob.preflight({"OPTSR": optsr(rdp=0xBB)})[0])
        self.assertTrue(ob.preflight({"OPTSR": optsr(), "PRAR": 0x00100000}))
        self.assertTrue(ob.preflight({"OPTSR": optsr(security=True)}))
        self.assertTrue(ob.preflight({}))


class PlanTests(unittest.TestCase):
    def writes(self, plan):
        return [s for s in plan.steps if s.writes]

    def test_wrp_plan(self):
        plan = ob.plan("wrp", None, "")
        writes = self.writes(plan)
        self.assertEqual(len(writes), 1)
        self.assertEqual(writes[0].command[-2:], ["-ob", "nWRP0=0"])
        self.assertFalse(any("RDP" in arg for s in plan.steps for arg in s.command))
        self.assertEqual(plan.expected, {"rdp_level": 0, "wrp_sectors": [0]})
        # Reads come first; every write needs a confirmation.
        self.assertFalse(plan.steps[0].writes or plan.steps[1].writes or plan.steps[2].writes)
        self.assertTrue(all(s.confirmation for s in writes))
        self.assertIn("nWRP0", plan.warnings[0])

    def test_rdp1_plan_backs_up_before_raising(self):
        plan = ob.plan("rdp1", 3, "h7-001")
        titles = [s.title for s in plan.steps]
        backup = next(i for i, t in enumerate(titles) if "Back up" in t)
        raise_rdp = next(i for i, s in enumerate(plan.steps) if "RDP=0xBB" in s.command)
        self.assertLess(backup, raise_rdp)
        self.assertIn("h7-001-persist.bin", plan.steps[backup].command)
        self.assertEqual(plan.expected, {"rdp_level": 1, "wrp_sectors": [0], "bor_level": 3})
        self.assertIn("BOR_LEV=3", self.writes(plan)[0].command)
        self.assertEqual(self.writes(plan)[-1].confirmation, "yes")

    def test_rdp2_needs_board_and_typed_phrase(self):
        with self.assertRaisesRegex(ob.OptionBytesError, "--board"):
            ob.plan("rdp2", None, "")
        with self.assertRaisesRegex(ob.OptionBytesError, "--board"):
            ob.plan("rdp2", None, "a b")
        plan = ob.plan("rdp2", None, "h7-001")
        last = self.writes(plan)[-1]
        self.assertIn("RDP=0xCC", last.command)
        self.assertEqual(last.confirmation, "PERMANENTLY LOCK h7-001")
        self.assertIn("IRREVERSIBLE", last.note)
        self.assertTrue(any("Rylan" in w for w in plan.warnings))
        self.assertFalse(ob.confirm(last, lambda prompt: "yes"))
        self.assertFalse(ob.confirm(last, lambda prompt: "permanently lock h7-001"))
        self.assertFalse(ob.confirm(last, lambda prompt: "PERMANENTLY LOCK h7-002"))
        self.assertTrue(ob.confirm(last, lambda prompt: "PERMANENTLY LOCK h7-001\n"))

    def test_plan_validation(self):
        with self.assertRaises(ob.OptionBytesError):
            ob.plan("rdp3", None, "")
        with self.assertRaises(ob.OptionBytesError):
            ob.plan("wrp", 4, "")

    def test_yes_confirmation(self):
        step = self.writes(ob.plan("wrp", None, ""))[0]
        self.assertTrue(ob.confirm(step, lambda p: "YES"))
        self.assertFalse(ob.confirm(step, lambda p: "y"))
        self.assertFalse(ob.confirm(step, lambda p: ""))

    def test_verify(self):
        expected = ob.plan("rdp1", 3, "b01").expected
        good = {"OPTSR": optsr(rdp=0xBB, bor=3), "WPSN": 0xFE}
        self.assertEqual(ob.verify(expected, good), [])
        self.assertEqual(len(ob.verify(expected, {"OPTSR": optsr(rdp=0xAA, bor=1), "WPSN": 0xFF})), 3)
        self.assertTrue(ob.verify(expected, {"OPTSR": optsr(rdp=0xBB, bor=3, busy=True), "WPSN": 0xFE}))
        self.assertTrue(ob.verify(expected, {"OPTSR": optsr(rdp=0xBB, bor=3)}))


class ProtectCommandTests(unittest.TestCase):
    def run_cli(self, *argv):
        out = io.StringIO()
        refuse = mock.Mock(side_effect=AssertionError("protect must not run any process"))
        with mock.patch.object(subprocess, "run", refuse), mock.patch.object(subprocess, "Popen", refuse), \
                mock.patch.object(build.stlink, "find_programmer_cli", return_value="/opt/cli"), \
                redirect_stdout(out):
            code = build.main(["--emoji", "off", *argv])
        return code, out.getvalue()

    def test_dry_run_prints_plan_only(self):
        for profile, extra in (("wrp", ()), ("rdp1", ("--bor-level", "3")), ("rdp2", ("--board", "h7-001"))):
            code, out = self.run_cli("protect", "--profile", profile, *extra)
            self.assertEqual(code, 0)
            self.assertIn("DRY RUN", out)
            self.assertIn("/opt/cli -c port=SWD mode=UR -ob displ", out)
        self.assertIn("PERMANENTLY LOCK h7-001", out)

    def test_apply_refused(self):
        with redirect_stdout(io.StringIO()), self.assertRaises(SystemExit):
            self.run_cli("protect", "--apply")
        with self.assertRaisesRegex(build.FriendlyError, "Rylan"):
            build.do_protect(QUIET, build.make_parser().parse_args(["protect", "--profile", "rdp2", "--apply"]))

    def test_decode(self):
        code, out = self.run_cli("protect", "--decode", "OPTSR=0x1BC6BBF0", "--decode", "wpsn=0xFE")
        self.assertEqual(code, 0)
        self.assertIn("level 1", out)
        self.assertIn("WRP sectors: 0", out)
        self.assertIn("Would refuse", out)
        for bad in ("FOO=1", "OPTSR", "OPTSR=zz"):
            with self.assertRaises(build.FriendlyError):
                build.parse_decode_args([bad])


if __name__ == "__main__":
    unittest.main()
