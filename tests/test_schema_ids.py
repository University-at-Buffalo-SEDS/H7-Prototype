"""App/Inc/sedsnet_ids.h must match config/sedsnet.json (and SEDSnet's identity rule)."""
import importlib.util
import json
import os
import subprocess
import sys
import unittest

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SEDSNET_IDENTITY = os.path.join(os.path.dirname(ROOT), "SEDSnet", "schema_identity.py")


class SchemaIds(unittest.TestCase):
    def test_header_is_fresh(self):
        r = subprocess.run([sys.executable, os.path.join(ROOT, "tools/gen_sedsnet_ids.py"), "--check"],
                           capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stderr)

    @unittest.skipUnless(os.path.exists(SEDSNET_IDENTITY), "SEDSnet checkout not beside this repo")
    def test_ids_match_sedsnet_rule(self):
        spec = importlib.util.spec_from_file_location("schema_identity", SEDSNET_IDENTITY)
        mod = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(mod)
        sys.path.insert(0, os.path.join(ROOT, "tools"))
        import gen_sedsnet_ids
        schema = json.load(open(os.path.join(ROOT, "config/sedsnet.json")))
        for ep in schema["endpoints"]:
            self.assertEqual(gen_sedsnet_ids.resolve_id(ep["name"], ep.get("id"), True),
                             mod.resolve_id(ep["name"], ep.get("id"), endpoint=True))
        for ty in schema["types"]:
            self.assertEqual(gen_sedsnet_ids.resolve_id(ty["name"], ty.get("id")),
                             mod.resolve_id(ty["name"], ty.get("id")))

    def test_h7_types_route_correctly(self):
        schema = json.load(open(os.path.join(ROOT, "config/sedsnet.json")))
        types = {t["name"]: t for t in schema["types"]}
        for cmd in ("H7_LED_COMMAND", "H7_DAC_COMMAND", "H7_CAPTURE_COMMAND", "H7_CONFIG_SET", "H7_SYSTEM_COMMAND"):
            self.assertEqual(types[cmd]["endpoints"], ["H7Prototype"])
        for data in ("H7_STATUS", "H7_ADC_SAMPLES", "H7_ADC_BLOCK", "H7_CAPTURE_STATUS", "H7_CONFIG", "H7_SENSORS"):
            self.assertIn("H7HostUi", types[data]["endpoints"])


if __name__ == "__main__":
    unittest.main()
