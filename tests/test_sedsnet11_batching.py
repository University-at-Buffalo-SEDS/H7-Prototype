"""SEDSnet 11.0.0: delta batching stays off on the H7 board.

SEDSnet 11 added router-owned delta batching (feature `batch-delta`, runtime
`batch_max_delay_ms`) and grew the C `SedsRuntimeTuningConfig` by four fields.
The firmware neither builds batching nor enables it at run time, so data
frames leave at once, as with SEDSnet 10.0.x, and the link capability bits are
unchanged (no `honest-codec-caps`). Configure refuses a pre-11 SDK source.
"""
from pathlib import Path
import re
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


def _function(source: str, signature: str) -> str:
    start = source.index(signature)
    return source[start:source.index('\n}\n', start) + 3]


class SedsnetBatchingOffTests(unittest.TestCase):
    def test_runtime_tuning_turns_batching_off_before_router_creation(self):
        source = (ROOT / 'App/Src/h7_telemetry.c').read_text()
        create = _function(source, 'static bool router_create(void)')
        get = create.find('seds_get_runtime_tuning_config(&tuning)')
        off = re.search(r'tuning\.batch_max_delay_ms\s*=\s*0U?\s*;', create)
        set_ = create.find('seds_set_runtime_tuning_config(&tuning)')
        router = create.find('seds_router_new')
        self.assertIsNotNone(off, 'batch_max_delay_ms must be set to 0 (off) explicitly')
        self.assertGreaterEqual(get, 0, 'tuning must start from the SDK defaults (the struct grew in 11.0.0)')
        self.assertTrue(get < off.start() < set_ < router)

    def test_tuning_struct_is_never_initialised_positionally(self):
        for path in (ROOT / 'App').rglob('*.c'):
            source = path.read_text(errors='replace')
            self.assertNotRegex(source, r'SedsRuntimeTuningConfig\s+\w+\s*=\s*\{', str(path))
            self.assertNotIn('sizeof(SedsRuntimeTuningConfig)', source, str(path))

    def test_batching_features_are_not_built(self):
        fetch = (ROOT / 'cmake/sedsnet_fetch.cmake').read_text()
        for option in ('SEDSNET_BATCH_DELTA', 'SEDSNET_BATCH_ZSTD', 'SEDSNET_ZSTD_WORKSPACE'):
            self.assertIn(f'set({option} OFF CACHE BOOL "" FORCE)', fetch)
        self.assertLess(fetch.index('SEDSNET_BATCH_DELTA OFF'),
                        fetch.index('include("${CMAKE_SOURCE_DIR}/cmake/sedsnet_source.cmake")'))

    def test_firmware_builds_sedsnet_main(self):
        self.assertIn('set(SEDSNET_GIT_REF "main" CACHE STRING',
                      (ROOT / 'cmake/sedsnet_source.cmake').read_text())


class PrepareSedsnetVersionGateTests(unittest.TestCase):
    API = ('int seds_endpoint_identity(const char *, unsigned, unsigned *);\n'
           'int seds_dtype_identity(const char *, unsigned, unsigned *);\n'
           'int seds_router_sender_matches_hostname();\n')

    def prepare(self, header):
        with tempfile.TemporaryDirectory() as directory:
            source = Path(directory) / 'sdk'
            (source / 'C-Headers').mkdir(parents=True)
            (source / 'C-Headers/sedsnet.h').write_text(header)
            (source / 'Cargo.toml').write_text(
                '[dependencies]\ncrc32fast = { version = "1.5.2", default-features = false }\n')
            result = subprocess.run(['cmake', f'-DSEDSNET_SOURCE_DIR={source}',
                f"-DSEDSNET_SCHEMA_FILE={ROOT / 'config/sedsnet.json'}",
                f"-DSEDSNET_CRC32_DIR={ROOT / 'third_party/embedded-crc32fast'}",
                '-P', str(ROOT / 'cmake/prepare_sedsnet.cmake')],
                text=True, capture_output=True)
            return result, (source / 'telemetry_config.json').exists()

    def test_sedsnet_10_source_is_rejected_before_schema_mutation(self):
        result, copied = self.prepare(self.API)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn('predates 11.0.0', result.stderr)
        self.assertFalse(copied)

    def test_sedsnet_11_source_is_prepared(self):
        result, copied = self.prepare(
            self.API + 'typedef struct SedsRuntimeTuningConfig { unsigned batch_max_delay_ms; } '
                       'SedsRuntimeTuningConfig;\n')
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertTrue(copied)


if __name__ == '__main__':
    unittest.main()
