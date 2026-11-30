"""tools/venv_bootstrap.py: uv when installed, else python -m venv + pip; install only on change."""
import os
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
import venv_bootstrap as vb  # noqa: E402


class VenvBootstrap(unittest.TestCase):
    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp())
        self.venv = self.tmp / ".venv"
        self.req = self.tmp / "requirements.txt"
        self.req.write_text("pyserial>=3.5\n")
        self.calls = []

        def fake_run(cmd, check):
            self.calls.append(cmd)
            if "venv" in cmd:  # creation: materialise the interpreter path
                py = vb.venv_python(self.venv)
                py.parent.mkdir(parents=True, exist_ok=True)
                py.write_text("")
        self.patch = mock.patch.object(vb.subprocess, "run", side_effect=fake_run)
        self.patch.start()
        self.quiet = mock.patch.object(vb, "_log")
        self.quiet.start()

    def tearDown(self):
        self.patch.stop()
        self.quiet.stop()

    def test_uses_system_uv_when_available(self):
        vb.ensure_venv(self.venv, self.req, uv="/usr/local/bin/uv")
        self.assertEqual(self.calls[0][:2], ["/usr/local/bin/uv", "venv"])
        self.assertEqual(self.calls[1][:3], ["/usr/local/bin/uv", "pip", "install"])

    def test_falls_back_to_venv_and_pip(self):
        vb.ensure_venv(self.venv, self.req, uv="")
        self.assertEqual(self.calls[0], [sys.executable, "-m", "venv", str(self.venv)])
        self.assertEqual(self.calls[1][:4], [str(vb.venv_python(self.venv)), "-m", "pip", "install"])

    def test_reuses_environment_until_requirements_change(self):
        vb.ensure_venv(self.venv, self.req, uv="uv")
        self.calls.clear()
        vb.ensure_venv(self.venv, self.req, uv="uv")
        self.assertEqual(self.calls, [], "second run must not reinstall")
        self.req.write_text("pyserial>=3.5\nexample>=1\n")
        vb.ensure_venv(self.venv, self.req, uv="uv")
        self.assertEqual(len(self.calls), 1)
        self.assertIn("install", self.calls[0])

    def test_opt_outs(self):
        self.assertFalse(vb.wants_venv(["build", "--no-venv"]))
        self.assertFalse(vb.wants_venv(["clean", "--venv"]))
        with mock.patch.dict(os.environ, {"H7_NO_VENV": "1"}):
            self.assertFalse(vb.wants_venv(["build"]))
        with mock.patch.dict(os.environ, {}, clear=True):
            self.assertTrue(vb.wants_venv(["flash"]))


if __name__ == "__main__":
    unittest.main()
