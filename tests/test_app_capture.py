"""Capture path pure modules: the HyperRAM capture ring (App/Src/capture_ring.c)
and the ADC codecs (App/Src/adc_codec.c): H7_ADC_BLOCK / H7_CAPTURE_STATUS /
H7_CAPTURE_COMMAND layouts, volts conversion, TIM6 planning, DMA sizing and
the SD capture file name/header. Pure C compiled with the host cc."""
import pathlib
import shutil
import subprocess
import tempfile
import unittest

ROOT = pathlib.Path(__file__).resolve().parents[1]
CC = shutil.which('cc') or shutil.which('gcc') or shutil.which('clang')
CFLAGS = ['-std=c11', '-O1', '-Wall', '-Wextra', '-Werror', '-Wno-unused-function']
SAN = ['-fsanitize=address,undefined', '-fno-sanitize-recover=all']


def build(test, d, sources, main_code=None, defines=()):
    srcs = [str(ROOT / s) for s in sources]
    if main_code is not None:
        main = pathlib.Path(d) / 'main_test.c'
        main.write_text(main_code)
        srcs.insert(0, str(main))
    exe = pathlib.Path(d) / 'test-bin'
    base = [CC] + CFLAGS + list(defines) + [f'-I{ROOT / "App" / "Inc"}', f'-I{ROOT / "tests" / "launchcore_stub"}'] + srcs
    built = subprocess.run(base + SAN + ['-lm', '-o', str(exe)], text=True, capture_output=True)
    if built.returncode != 0 and 'sanitize' in built.stderr:
        built = subprocess.run(base + ['-lm', '-o', str(exe)], text=True, capture_output=True)
    test.assertEqual(built.returncode, 0, built.stderr)
    return exe


def run_c(test, code, sources, defines=()):
    with tempfile.TemporaryDirectory() as d:
        exe = build(test, d, sources, code, defines)
        ran = subprocess.run([str(exe)], text=True, capture_output=True, timeout=120)
        test.assertEqual(ran.returncode, 0, ran.stdout + ran.stderr)
        return ran.stdout


RING = ['App/Src/capture_ring.c']
CODEC = ['App/Src/adc_codec.c']

RING_PRELUDE = r'''
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "capture_ring.h"
static uint8_t region[4096];
static void frames(uint8_t *b, uint32_t first, uint32_t n, uint32_t fs){
  for (uint32_t i = 0; i < n; i++) memset(b + i * fs, (int)((first + i) & 0xFF), fs);
}
'''


@unittest.skipUnless(CC, 'no host C compiler')
class CaptureRingTests(unittest.TestCase):
    def test_init_sizes(self):
        run_c(self, RING_PRELUDE + r'''
int main(void){
  capture_ring_t r;
  assert(capture_ring_init(&r, region, 4000, 512, 6, 96) && r.size == 3584 && r.head_count == 0 && !r.gate_enabled);
  assert(!capture_ring_init(&r, region, 100, 512, 6, 96));   /* smaller than one chunk */
  assert(!capture_ring_init(&r, NULL, 4096, 512, 6, 96));
  assert(!capture_ring_init(&r, region, 4096, 512, 0, 96));
  assert(!capture_ring_init(&r, region, 1024, 512, 8, 600)); /* < 2 bursts */
  puts("ok"); return 0;
}''', RING)

    def test_gated_wrap_overflow_and_gap_index(self):
        run_c(self, RING_PRELUDE + r'''
int main(void){
  capture_ring_t r; uint8_t b[1024]; const uint8_t *p;
  assert(capture_ring_init(&r, region, 256, 64, 8, 64));   /* 32 frames of 8 B */
  capture_ring_set_gate(&r, true);
  capture_ring_cursor_t sd; capture_ring_cursor_reset(&r, &sd);
  frames(b, 0, 20, 8); assert(capture_ring_write(&r, b, 20) == 20);
  assert(capture_ring_gate_backlog(&r) == 160);
  /* Only 12 more frames fit: the rest is dropped, never overwriting. */
  frames(b, 20, 20, 8); assert(capture_ring_write(&r, b, 20) == 12);
  assert(r.dropped == 8 && r.head_frame == 32 && capture_ring_gate_backlog(&r) == 256);
  frames(b, 40, 5, 8); assert(capture_ring_write(&r, b, 5) == 0 && r.dropped == 13);
  assert(r.gap_seq == 1 && r.gaps[0].ring_frame == 32 && r.gaps[0].dropped_total == 13); /* coalesced */
  /* Gate consumes one chunk (8 frames), contiguous, data intact. */
  assert(capture_ring_peek(&r, &sd, &p, 64) == 64 && p == region && p[0] == 0 && p[63] == 7);
  capture_ring_advance(&r, &sd, 64, true);
  assert(r.gate_count == 64 && capture_ring_gate_backlog(&r) == 192);
  /* Producer wraps into the freed space; next frames are capture index 45.. */
  frames(b, 45, 8, 8); assert(capture_ring_write(&r, b, 8) == 8);
  assert(region[0] == 45 && region[63] == 52);
  uint32_t contig;
  assert(capture_ring_frame_index(&r, 31, &contig) == 31 && contig == 1);
  assert(capture_ring_frame_index(&r, 32, &contig) == 45 && contig == UINT32_MAX);
  assert(capture_ring_frame_index(&r, 39, NULL) == 52);
  /* Peek stops at the region end (wrap) */
  capture_ring_advance(&r, &sd, 192, true);
  assert(capture_ring_peek(&r, &sd, &p, 1000) == 64 && p == region);
  /* Without gate the producer overwrites (lossy mode): nothing dropped. */
  capture_ring_set_gate(&r, false);
  frames(b, 0, 100, 8); assert(capture_ring_write(&r, b, 100) == 100 && r.dropped == 13);
  assert(capture_ring_gate_backlog(&r) == 0);
  puts("ok"); return 0;
}''', RING)

    def test_counter_wrap_and_frames_straddling_wrap(self):
        run_c(self, RING_PRELUDE + r'''
int main(void){
  capture_ring_t r; uint8_t b[64 * 6]; uint8_t out[128 * 6]; const uint8_t *p;
  assert(capture_ring_init(&r, region, 700, 100, 6, 60) && r.size == 700); /* not a multiple of the frame */
  /* Counters just before 2^32: only differences matter. */
  r.head_count = 0xFFFFFFF0u; r.head_frame = 0xFFFFFFFEu;
  capture_ring_set_gate(&r, true);
  capture_ring_cursor_t sd = {0xFFFFFFF0u, 0, 0xFFFFFFFEu};
  capture_ring_cursor_t st = sd;
  frames(b, 0, 40, 6); assert(capture_ring_write(&r, b, 40) == 40);
  assert(r.head_count == 0xE0u && r.head_frame == 38u && capture_ring_available(&r, &sd) == 240);
  uint32_t skipped = 1;
  assert(capture_ring_read_lossy(&r, &st, out, 64, 10, &skipped) == 40 && skipped == 0);
  for (unsigned i = 0; i < 40; i++) assert(out[i * 6] == i && out[i * 6 + 5] == i);
  capture_ring_advance(&r, &st, 240, false); assert(st.frame == 38u && st.count == r.head_count);
  /* Gate frees 200 bytes; producer refills, a frame straddles the region end, rest dropped. */
  assert(capture_ring_peek(&r, &sd, &p, 100) == 100); capture_ring_advance(&r, &sd, 100, true);
  assert(capture_ring_peek(&r, &sd, &p, 100) == 100); capture_ring_advance(&r, &sd, 100, true);
  frames(b, 40, 64, 6); assert(capture_ring_write(&r, b, 64) == 64);
  frames(b, 104, 64, 6); assert(capture_ring_write(&r, b, 64) == 46);
  assert(r.dropped == 18 && capture_ring_gate_backlog(&r) == 700 && r.head_frame == 38u + 110u);
  /* Gate reads everything back across the wrap (byte-wise peeks), frames intact. */
  assert(capture_ring_peek(&r, &sd, &p, 40) == 40); capture_ring_advance(&r, &sd, 40, true); /* to a frame edge */
  uint8_t all[700]; uint32_t got = 0;
  while (capture_ring_available(&r, &sd)) {
    uint32_t n = capture_ring_peek(&r, &sd, &p, 1000); assert(n > 0);
    memcpy(all + got, p, n); got += n; capture_ring_advance(&r, &sd, n, true);
  }
  assert(got == 660 && got % 6 == 0);
  for (unsigned f = 0; f < 110; f++) for (unsigned k = 0; k < 6; k++) assert(all[f * 6 + k] == ((40 + f) & 0xFF));
  assert(capture_ring_frame_index(&r, 38u + 110u, NULL) == 38u + 110u + 18u);
  assert(capture_ring_frame_index(&r, 38u + 109u, NULL) == 38u + 109u);
  puts("ok"); return 0;
}''', RING)

    def test_lossy_cursor_resync(self):
        run_c(self, RING_PRELUDE + r'''
int main(void){
  capture_ring_t r; uint8_t b[64 * 4]; uint8_t out[64 * 4];
  assert(capture_ring_init(&r, region, 1024, 256, 4, 64)); /* 256 frames, burst 16 */
  capture_ring_cursor_t st; capture_ring_cursor_reset(&r, &st);
  uint32_t skipped = 0, k = 0;
  for (int i = 0; i < 40; i++) { frames(b, k, 16, 4); capture_ring_write(&r, b, 16); k += 16; } /* 640 frames, lapped */
  assert(capture_ring_read_lossy(&r, &st, out, 64, 100, &skipped) == 0);
  assert(skipped == 540 && st.frame == 540); /* keep 100 most recent */
  uint32_t n = capture_ring_read_lossy(&r, &st, out, 64, 100, &skipped);
  assert(n == 64 && skipped == 0);
  for (uint32_t i = 0; i < n; i++) assert(out[i * 4] == ((540 + i) & 0xFF));
  capture_ring_advance(&r, &st, n * 4, false);
  /* keep larger than the safe window is clamped (size - 2 bursts) */
  for (int i = 0; i < 40; i++) { frames(b, k, 16, 4); capture_ring_write(&r, b, 16); k += 16; }
  assert(capture_ring_read_lossy(&r, &st, out, 64, 100000, &skipped) == 0 && r.head_frame - st.frame == 224);
  /* cursor_at_head starts with no history */
  capture_ring_cursor_at_head(&r, &st); assert(st.frame == r.head_frame && capture_ring_available(&r, &st) == 0);
  puts("ok"); return 0;
}''', RING)

    def test_randomised_model(self):
        with tempfile.TemporaryDirectory() as d:
            exe = build(self, d, RING + ['tests/native/capture_ring_harness.c'])
            for seed, c0, f0 in ((1, '0', '0'), (7, 'fffff000', 'fffffe00'), (12345, '7ffffff0', '0'),
                                 (99, 'ffffffff', 'ffffffff')):
                ran = subprocess.run([str(exe), str(seed), c0, f0], text=True, capture_output=True, timeout=300)
                self.assertEqual(ran.returncode, 0, ran.stdout + ran.stderr)
                self.assertIn('dropped=', ran.stdout)


CODEC_PRELUDE = r'''
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include "adc_codec.h"
static uint32_t rd32(const uint8_t *p){return p[0]|(p[1]<<8)|(p[2]<<16)|((uint32_t)p[3]<<24);}
static uint16_t rd16(const uint8_t *p){return (uint16_t)(p[0]|(p[1]<<8));}
static float rdf(const uint8_t *p){uint32_t w=rd32(p); float f; memcpy(&f,&w,4); return f;}
static void w32(uint8_t *p, uint32_t v){p[0]=v;p[1]=v>>8;p[2]=v>>16;p[3]=v>>24;}
'''


@unittest.skipUnless(CC, 'no host C compiler')
class AdcCodecTests(unittest.TestCase):
    def test_volts(self):
        run_c(self, CODEC_PRELUDE + r'''
int main(void){
  assert(adc_codec_code_to_volts(0, 1.0f, 0.0f) == 0.0f);
  assert(fabsf(adc_codec_code_to_volts(65535, 1.0f, 0.0f) - 3.0f) < 1e-6f);
  assert(fabsf(adc_codec_code_to_volts(32768, 1.0f, 0.0f) - 1.500023f) < 1e-5f);
  /* gain then offset */
  assert(fabsf(adc_codec_code_to_volts(65535, 2.0f, -0.5f) - 5.5f) < 1e-5f);
  assert(adc_codec_popcount4(0x0F) == 4 && adc_codec_popcount4(0x05) == 2 && adc_codec_popcount4(0xF0) == 0);
  assert(adc_codec_block_max_frames(0x01) == 240 && adc_codec_block_max_frames(0x03) == 120 &&
         adc_codec_block_max_frames(0x07) == 80 && adc_codec_block_max_frames(0x0F) == 60 && adc_codec_block_max_frames(0) == 0);
  puts("ok"); return 0;
}''', CODEC)

    def test_block(self):
        run_c(self, CODEC_PRELUDE + r'''
int main(void){
  uint16_t s[240]; for (unsigned i = 0; i < 240; i++) s[i] = (uint16_t)(0x1234 + i * 257);
  uint8_t o[600];
  size_t n = adc_codec_encode_block(o, sizeof o, 0x0B, 0xDEADBEEF, 50000, 77, s, 80); /* 3 ch x 80 */
  assert(n == 496 && o[0] == 1 && o[1] == 0x0B && rd16(o + 2) == 80 && rd32(o + 4) == 0xDEADBEEF &&
         rd32(o + 8) == 50000 && rd32(o + 12) == 77);
  for (unsigned i = 0; i < 240; i++) assert(rd16(o + 16 + 2 * i) == s[i]);
  assert(adc_codec_encode_block(o, sizeof o, 0x0F, 0, 1, 1, s, 61) == 0);   /* 504 B > 496 */
  assert(adc_codec_encode_block(o, sizeof o, 0x0F, 0, 1, 1, s, 60) == 496);
  assert(adc_codec_encode_block(o, 100, 0x01, 0, 1, 1, s, 60) == 0);        /* caller buffer too small */
  assert(adc_codec_encode_block(o, sizeof o, 0x00, 0, 1, 1, s, 1) == 0);
  assert(adc_codec_encode_block(o, sizeof o, 0x01, 0, 1, 1, s, 0) == 0);
  assert(adc_codec_encode_block(o, sizeof o, 0x01, 5, 1, 1, s, 1) == 18);
  puts("ok"); return 0;
}''', CODEC)

    def test_status(self):
        run_c(self, CODEC_PRELUDE + r'''
int main(void){
  adc_capture_status_t st = {ADC_CAP_STATE_RUNNING, 0x05, 0x03, 42, 20000, 1000001, 17, 3000, 49152, 123456,
                             999, 2, 3, 65000};
  uint8_t o[48]; memset(o, 0xEE, sizeof o);
  adc_codec_encode_status(&st, o);
  assert(o[0] == 1 && o[1] == 1 && o[2] == 5 && o[3] == 3);
  assert(rd32(o+4) == 42 && rd32(o+8) == 20000 && rd32(o+12) == 1000001 && rd32(o+16) == 17 && rd32(o+20) == 3000 &&
         rd32(o+24) == 49152 && rd32(o+28) == 123456 && rd32(o+32) == 999 && rd32(o+36) == 2 && rd32(o+40) == 3 &&
         rd32(o+44) == 65000);
  puts("ok"); return 0;
}''', CODEC)

    def test_command_decode_and_resolve(self):
        run_c(self, CODEC_PRELUDE + r'''
int main(void){
  uint8_t b[33]; adc_capture_command_t c; adc_capture_params_t p;
  memset(b, 0, sizeof b); b[0] = 1; b[1] = 1; b[2] = 0x06; b[3] = 0x03; w32(b+4, 25000); w32(b+8, 1500); w32(b+12, 4);
  memcpy(b + 16, "run-17", 6);
  assert(adc_codec_decode_command(b, 32, &c) == 0 && c.op == 1 && c.channel_mask == 6 && c.flags == 3 &&
         c.sample_rate_hz == 25000 && c.duration_ms == 1500 && c.stream_decimation == 4 && !strcmp(c.label, "run-17"));
  assert(adc_codec_resolve_start(&c, 0x0F, 0x00, 1000, &p) == 0 && p.channel_mask == 6 && p.flags == 3 &&
         p.sample_rate_hz == 25000 && p.stream_decimation == 4 && p.duration_ms == 1500);
  /* label without NUL is truncated safely */
  memset(b + 16, 'x', 16); assert(adc_codec_decode_command(b, 32, &c) == 0 && strlen(c.label) == 16);
  assert(adc_codec_decode_command(b, 31, &c) == ADC_CODEC_ERR_LENGTH);
  b[0] = 2; assert(adc_codec_decode_command(b, 32, &c) == ADC_CODEC_ERR_VERSION); b[0] = 1;
  b[1] = 0; assert(adc_codec_decode_command(b, 32, &c) == ADC_CODEC_ERR_RANGE);
  b[1] = 4; assert(adc_codec_decode_command(b, 32, &c) == ADC_CODEC_ERR_RANGE); b[1] = 1;
  b[2] = 0x10; assert(adc_codec_decode_command(b, 32, &c) == ADC_CODEC_ERR_RANGE); b[2] = 0;
  b[3] = 0x04; assert(adc_codec_decode_command(b, 32, &c) == ADC_CODEC_ERR_RANGE); b[3] = 0x80;
  w32(b+4, 50001); assert(adc_codec_decode_command(b, 32, &c) == ADC_CODEC_ERR_RANGE);
  /* Defaults: mask 0, rate 0, decimation 0, b7 -> config flags (b2 SD, b3 stream) */
  w32(b+4, 0); w32(b+12, 0);
  assert(adc_codec_decode_command(b, 32, &c) == 0);
  assert(adc_codec_resolve_start(&c, 0x09, 0x0C, 2000, &p) == 0 && p.channel_mask == 9 &&
         p.flags == (ADC_CAP_FLAG_SD | ADC_CAP_FLAG_STREAM) && p.sample_rate_hz == 2000 && p.stream_decimation == 1);
  assert(adc_codec_resolve_start(&c, 0x09, 0x04, 2000, &p) == 0 && p.flags == ADC_CAP_FLAG_SD);
  assert(adc_codec_resolve_start(&c, 0x00, 0x04, 2000, &p) == ADC_CODEC_ERR_RANGE); /* no channel */
  assert(adc_codec_resolve_start(&c, 0x01, 0x04, 0, &p) == ADC_CODEC_ERR_RANGE);    /* no rate */
  /* stop / status need no parameters */
  memset(b, 0, 32); b[0] = 1; b[1] = 2; assert(adc_codec_decode_command(b, 32, &c) == 0 && c.op == 2);
  b[1] = 3; b[2] = 0xFF; assert(adc_codec_decode_command(b, 32, &c) == 0);
  puts("ok"); return 0;
}''', CODEC)

    def test_timer_plan_and_dma_sizing(self):
        run_c(self, CODEC_PRELUDE + r'''
int main(void){
  uint32_t psc, arr; float a;
  /* default CubeMX TIM6: 260 MHz / 260 / 1000 = 1 kHz */
  assert(adc_codec_timer_plan(260000000u, 50000, 0xFFFF, &psc, &arr, &a) && (psc+1)*(arr+1) == 5200 && a == 50000.0f);
  for (uint32_t r = 1; r <= 50000; r = r < 100 ? r + 1 : r * 3 / 2) {
    assert(adc_codec_timer_plan(260000000u, r, 0xFFFF, &psc, &arr, &a));
    assert(psc <= 0xFFFF && arr <= 0xFFFF);
    double act = 260000000.0 / ((double)(psc + 1) * (arr + 1));
    assert(fabs(act - r) <= r * 1e-4 && fabs(act - a) <= act * 1e-6);
  }
  assert(!adc_codec_timer_plan(260000000u, 0, 0xFFFF, &psc, &arr, &a));
  assert(!adc_codec_timer_plan(1000u, 1000u, 0xFFFF, &psc, &arr, &a)); /* divider < 2 */
  assert(adc_codec_dma_frames_per_half(50000, 200, 512) == 250);
  assert(adc_codec_dma_frames_per_half(200000, 200, 512) == 512);
  assert(adc_codec_dma_frames_per_half(100, 200, 512) == 1 && adc_codec_dma_frames_per_half(1, 200, 512) == 1);
  puts("ok"); return 0;
}''', CODEC)

    def test_file_name_header_and_split(self):
        run_c(self, CODEC_PRELUDE + r'''
int main(void){
  char n[ADC_FILE_NAME_LEN]; uint32_t id, ix;
  adc_codec_file_name(n, 42, 1); assert(!strcmp(n, "C0004201.BIN"));
  adc_codec_file_name(n, 123456, 7); assert(!strcmp(n, "C2345607.BIN"));    /* id mod 1e5 */
  adc_codec_file_name(n, 99999, 199); assert(!strcmp(n, "C9999999.BIN"));   /* index mod 100 */
  assert(adc_codec_parse_file_name("C0004201.BIN", &id, &ix) && id == 42 && ix == 1);
  assert(adc_codec_parse_file_name("c0004201.bin", &id, &ix) && id == 42);
  assert(!adc_codec_parse_file_name("C000420.BIN", &id, &ix) && !adc_codec_parse_file_name("D0004201.BIN", &id, &ix) &&
         !adc_codec_parse_file_name("C00042X1.BIN", &id, &ix) && !adc_codec_parse_file_name("C0004201.TXT", &id, &ix));
  /* header size realigns the data after a split */
  assert(adc_codec_file_header_size(0) == 512);
  for (uint32_t lead = 0; lead < 300000; lead += 37) {
    uint32_t h = adc_codec_file_header_size(lead);
    assert(h >= 512 && h <= 1023 && (h + lead) % 512 == 0);
  }
  adc_file_header_t h; memset(&h, 0, sizeof h);
  h.header_bytes = 700; h.channel_mask = 0x0B; h.frame_bytes = 6; h.file_index = 3; h.capture_id = 42;
  h.sample_rate_hz = 20000; h.actual_rate_hz = 19999.5f; h.start_uptime_ms = 123456; h.first_frame_index = 99;
  for (int i = 0; i < 4; i++) { h.gain[i] = 1.0f + i; h.offset_v[i] = -0.25f * i; }
  memcpy(h.label, "label", 5); h.flags = 1;
  uint8_t o[1024]; memset(o, 0xCC, sizeof o);
  assert(adc_codec_encode_file_header(&h, o, sizeof o) == 700);
  assert(!memcmp(o, "H7CP", 4) && rd16(o+4) == 1 && rd16(o+6) == 700 && o[8] == 0x0B && o[9] == 6 && rd16(o+10) == 3 &&
         rd32(o+12) == 42 && rd32(o+16) == 20000 && rdf(o+20) == 19999.5f && rd32(o+24) == 123456 && rd32(o+28) == 99);
  for (int i = 0; i < 4; i++) assert(rdf(o+32+4*i) == 1.0f + i && rdf(o+48+4*i) == -0.25f * i);
  assert(!memcmp(o + 64, "label", 5) && o[69] == 0 && rd32(o + 80) == 1);
  for (int i = 84; i < 700; i++) assert(o[i] == 0);
  assert(o[700] == 0xCC);
  assert(adc_codec_encode_file_header(&h, o, 699) == 0);
  h.header_bytes = 100; assert(adc_codec_encode_file_header(&h, o, sizeof o) == 0);
  /* data limit: whole frames, file stays below 4 GiB */
  uint64_t lim = adc_codec_file_data_limit(512, 6, 0xFFF00000ull);
  assert(lim % 6 == 0 && lim + 512 <= 0xFFF00000ull && lim + 512 + 6 > 0xFFF00000ull);
  assert(adc_codec_file_data_limit(512, 0, 1000) == 0 && adc_codec_file_data_limit(1024, 2, 1000) == 0);
  puts("ok"); return 0;
}''', CODEC)


if __name__ == '__main__':
    unittest.main()
