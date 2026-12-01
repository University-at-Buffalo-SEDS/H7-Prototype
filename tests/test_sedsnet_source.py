"""cmake/sedsnet_source.py: branch selection must survive an interrupted fetch."""
import importlib.util
from pathlib import Path
import subprocess
import tempfile
import unittest

REPO_ROOT = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location("sedsnet_source", REPO_ROOT / "cmake" / "sedsnet_source.py")
sedsnet_source = importlib.util.module_from_spec(spec)
spec.loader.exec_module(sedsnet_source)


def run(*args, cwd=None):
    subprocess.run(["git", *map(str, args)], cwd=cwd, check=True, capture_output=True)


class SelectSourceTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        root = Path(self.tmp.name)
        self.remote = root / "remote"
        self.remote.mkdir()
        run("init", "-q", "-b", "main", cwd=self.remote)
        for name in ("CMakeLists.txt", "Cargo.toml", "build.rs"):
            (self.remote / name).write_text("x\n")
        run("add", ".", cwd=self.remote)
        run("-c", "user.name=t", "-c", "user.email=t@example.invalid", "commit", "-q", "-m", "init",
            cwd=self.remote)
        self.cache = root / "cache"

    def tearDown(self):
        self.tmp.cleanup()

    def select(self):
        return sedsnet_source.select_source(self.cache, self.remote.as_uri(), [], ref="main")

    def test_fetches_branch(self):
        source = self.select()
        self.assertTrue(sedsnet_source.usable(source))

    def test_recovers_from_lock_left_by_killed_fetch(self):
        upstream = self.cache / "upstream.git"
        self.cache.mkdir()
        run("init", "-q", "--bare", upstream)
        (upstream / "shallow.lock").write_text("")
        (upstream / "refs" / "heads" / "main.lock").write_text("")
        source = self.select()
        self.assertTrue(sedsnet_source.usable(source))
        self.assertEqual(list(upstream.rglob("*.lock")), [])


if __name__ == "__main__":
    unittest.main()
