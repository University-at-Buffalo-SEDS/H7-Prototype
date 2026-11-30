"""DAC waveform maths (App/Src/dac_waveform.c): command validation, volts/code
clamping, table shapes, table-length + timer planning (actual frequency) for
both the 32-bit TIM2 and 16-bit TIM4, and H7_DAC_STATUS encoding.
Pure C compiled with the host cc."""
import pathlib
import shutil
import subprocess
import tempfile
import unittest

ROOT = pathlib.Path(__file__).resolve().parents[1]
CC = shutil.which('cc') or shutil.which('gcc') or shutil.which('clang')
CFLAGS = ['-std=c11', '-O1', '-Wall', '-Wextra', '-Werror', '-Wno-unused-function']
SAN = ['-fsanitize=address,undefined', '-fno-sanitize-recover=all']


def run_c(test, code, sources):
    with tempfile.TemporaryDirectory() as d:
        main = pathlib.Path(d) / 'main_test.c'
        main.write_text(code)
        exe = pathlib.Path(d) / 'test-bin'
        base = [CC] + CFLAGS + [f'-I{ROOT / "App" / "Inc"}', str(main)] + [str(ROOT / s) for s in sources]
        built = subprocess.run(base + SAN + ['-lm', '-o', str(exe)], text=True, capture_output=True)
        if built.returncode != 0 and 'sanitize' in built.stderr:
            built = subprocess.run(base + ['-lm', '-o', str(exe)], text=True, capture_output=True)
        test.assertEqual(built.returncode, 0, built.stderr)
        ran = subprocess.run([str(exe)], text=True, capture_output=True, timeout=120)
        test.assertEqual(ran.returncode, 0, ran.stdout + ran.stderr)
        return ran.stdout


PRELUDE = r'''
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include "dac_waveform.h"
#define CLK 260000000u
#define LSB (3.0f / 4095.0f)
static void wf(uint8_t *p, float f){uint32_t w; memcpy(&w,&f,4); p[0]=w; p[1]=w>>8; p[2]=w>>16; p[3]=w>>24;}
static float rf(const uint8_t *p){uint32_t w=p[0]|(p[1]<<8)|(p[2]<<16)|((uint32_t)p[3]<<24); float f; memcpy(&f,&w,4); return f;}
static void cmd(uint8_t *b, uint8_t ch, uint8_t wave, float amp, float off, float freq, float duty){
  memset(b, 0, 32); b[0] = 1; b[1] = ch; b[2] = wave; wf(b+4, amp); wf(b+8, off); wf(b+12, freq); wf(b+16, duty);
}
static int near(float a, float b, float tol){ return fabsf(a - b) <= tol; }
static float v(uint16_t c){ return dacwf_code_to_volts(c); }
'''

SRC = ['App/Src/dac_waveform.c']


@unittest.skipUnless(CC, 'no host C compiler')
class DacWaveformTests(unittest.TestCase):
    def test_command_validation(self):
        run_c(self, PRELUDE + r'''
int main(void){
  uint8_t b[33]; dacwf_command_t c;
  cmd(b, 1, DACWF_SINE, 1.0f, 1.5f, 1000.0f, 0.5f);
  assert(dacwf_decode_command(b, 32, &c) == 0 && c.channel == 1 && c.waveform == DACWF_SINE &&
         c.amplitude_v == 1.0f && c.offset_v == 1.5f && c.frequency_hz == 1000.0f);
  assert(dacwf_decode_command(b, 31, &c) == DACWF_ERR_LENGTH && dacwf_decode_command(b, 33, &c) == DACWF_ERR_LENGTH);
  b[0] = 0; assert(dacwf_decode_command(b, 32, &c) == DACWF_ERR_VERSION); b[0] = 1;
  b[1] = 0; assert(dacwf_decode_command(b, 32, &c) == DACWF_ERR_RANGE);
  b[1] = 3; assert(dacwf_decode_command(b, 32, &c) == DACWF_ERR_RANGE); b[1] = 2;
  b[2] = 6; assert(dacwf_decode_command(b, 32, &c) == DACWF_ERR_RANGE); b[2] = DACWF_SINE;
  wf(b + 12, 0.05f); assert(dacwf_decode_command(b, 32, &c) == DACWF_ERR_RANGE);
  wf(b + 12, 0.1f); assert(dacwf_decode_command(b, 32, &c) == 0);
  wf(b + 12, 20000.0f); assert(dacwf_decode_command(b, 32, &c) == 0);
  wf(b + 12, 20001.0f); assert(dacwf_decode_command(b, 32, &c) == DACWF_ERR_RANGE);
  wf(b + 12, NAN); assert(dacwf_decode_command(b, 32, &c) == DACWF_ERR_RANGE);
  /* DC / OFF ignore frequency */
  cmd(b, 2, DACWF_DC, 0.0f, 1.2f, 0.0f, 0.0f); assert(dacwf_decode_command(b, 32, &c) == 0 && c.channel == 2);
  cmd(b, 2, DACWF_OFF, 0.0f, 0.0f, -5.0f, 0.0f); assert(dacwf_decode_command(b, 32, &c) == 0);
  cmd(b, 1, DACWF_SINE, -0.1f, 1.0f, 10.0f, 0.5f); assert(dacwf_decode_command(b, 32, &c) == DACWF_ERR_RANGE);
  cmd(b, 1, DACWF_SQUARE, 1.0f, 1.0f, 10.0f, 1.5f); assert(dacwf_decode_command(b, 32, &c) == DACWF_ERR_RANGE);
  cmd(b, 1, DACWF_SQUARE, 1.0f, 1.0f, 10.0f, 1.0f); assert(dacwf_decode_command(b, 32, &c) == 0);
  cmd(b, 1, DACWF_SINE, INFINITY, 1.0f, 10.0f, 0.5f); assert(dacwf_decode_command(b, 32, &c) == DACWF_ERR_RANGE);
  puts("ok"); return 0;
}''', SRC)

    def test_codes_and_clamping(self):
        run_c(self, PRELUDE + r'''
int main(void){
  assert(dacwf_volts_to_code(0.0f) == 0 && dacwf_volts_to_code(-1.0f) == 0 && dacwf_volts_to_code(NAN) == 0);
  assert(dacwf_volts_to_code(3.0f) == 4095 && dacwf_volts_to_code(7.0f) == 4095 && dacwf_volts_to_code(INFINITY) == 4095);
  assert(dacwf_volts_to_code(1.5f) == 2048); /* 2047.5 rounds up */
  for (uint16_t c = 0; c <= 4095; c++) assert(dacwf_volts_to_code(dacwf_code_to_volts(c)) == c);
  /* A sine that exceeds the rails is clipped, never wraps. */
  dacwf_command_t k = {1, DACWF_SINE, 2.0f, 1.5f, 100.0f, 0.5f}; uint16_t t[400];
  dacwf_fill(&k, t, 400);
  for (unsigned i = 0; i < 400; i++) assert(t[i] <= 4095);
  assert(t[100] == 4095 && t[300] == 0 && near(v(t[0]), 1.5f, LSB));
  /* Clipped square / sawtooth */
  k.waveform = DACWF_SQUARE; k.amplitude_v = 5.0f; k.offset_v = 0.0f; dacwf_fill(&k, t, 10);
  for (unsigned i = 0; i < 10; i++) assert(t[i] == (i < 5 ? 4095 : 0));
  /* DC uses the offset; OFF is 0 V */
  k.waveform = DACWF_DC; k.offset_v = 1.2f; dacwf_fill(&k, t, 1); assert(near(v(t[0]), 1.2f, LSB));
  k.offset_v = 4.0f; dacwf_fill(&k, t, 1); assert(t[0] == 4095);
  k.waveform = DACWF_OFF; k.offset_v = 2.0f; dacwf_fill(&k, t, 3); assert(t[0] == 0 && t[2] == 0);
  puts("ok"); return 0;
}''', SRC)

    def test_table_shapes(self):
        run_c(self, PRELUDE + r'''
int main(void){
  uint16_t t[64];
  dacwf_command_t k = {1, DACWF_SINE, 1.0f, 1.5f, 1.0f, 0.5f};
  dacwf_fill(&k, t, 64);
  for (unsigned i = 0; i < 64; i++) assert(near(v(t[i]), 1.5f + sinf(6.2831853f * i / 64.0f), LSB));
  assert(near(v(t[16]), 2.5f, LSB) && near(v(t[48]), 0.5f, LSB));
  k.waveform = DACWF_SQUARE; k.duty = 0.25f; dacwf_fill(&k, t, 64);
  for (unsigned i = 0; i < 64; i++) assert(near(v(t[i]), i < 16 ? 2.5f : 0.5f, LSB));
  k.duty = 0.0f; dacwf_fill(&k, t, 64); assert(near(v(t[0]), 0.5f, LSB));
  k.duty = 1.0f; dacwf_fill(&k, t, 64); assert(near(v(t[63]), 2.5f, LSB));
  k.waveform = DACWF_TRIANGLE; dacwf_fill(&k, t, 64);
  assert(near(v(t[0]), 0.5f, LSB) && near(v(t[32]), 2.5f, LSB) && near(v(t[16]), 1.5f, LSB) && near(v(t[48]), 1.5f, LSB));
  for (unsigned i = 1; i <= 32; i++) assert(t[i] >= t[i - 1]);
  for (unsigned i = 33; i < 64; i++) assert(t[i] <= t[i - 1]);
  k.waveform = DACWF_SAWTOOTH; dacwf_fill(&k, t, 64);
  assert(near(v(t[0]), 0.5f, LSB) && near(v(t[63]), 2.5f, LSB));
  for (unsigned i = 1; i < 64; i++) assert(t[i] > t[i - 1]);
  puts("ok"); return 0;
}''', SRC)

    def test_frequency_plan(self):
        run_c(self, PRELUDE + r'''
static void check(float f, uint32_t arr_max){
  dacwf_plan_t p;
  assert(dacwf_plan(f, CLK, arr_max, DACWF_MAX_TABLE, DACWF_MAX_SAMPLE_RATE_HZ, &p));
  assert(p.table_len >= DACWF_MIN_TABLE && p.table_len <= DACWF_MAX_TABLE);
  assert(p.psc <= 0xFFFF && p.arr <= arr_max);
  double rate = (double)CLK / ((double)(p.psc + 1) * (double)(p.arr + 1));
  assert(rate <= DACWF_MAX_SAMPLE_RATE_HZ * 1.0001);
  double actual = rate / p.table_len;
  /* reported value is the real achieved frequency */
  assert(fabs(actual - p.actual_frequency_hz) <= actual * 1e-6);
  assert(fabs(p.sample_rate_hz - rate) <= rate * 1e-6);
  /* accuracy: 0.1 % across the range (much better below 1 kHz) */
  double tol = f < 1000.0f ? f * 1e-4 : f * 1e-3;
  if (fabs(actual - f) > tol) { printf("f=%g actual=%g len=%u psc=%u arr=%u\n", f, actual, p.table_len, p.psc, p.arr); assert(0); }
}
int main(void){
  float fs[] = {0.1f, 0.37f, 1.0f, 7.0f, 50.0f, 123.4f, 999.0f, 1000.0f, 4321.0f, 10000.0f, 17300.0f, 20000.0f};
  for (unsigned i = 0; i < sizeof fs / sizeof fs[0]; i++) { check(fs[i], 0xFFFFFFFFu); check(fs[i], 0xFFFFu); }
  dacwf_plan_t p;
  /* Low frequencies use the full 2048-sample table; 16-bit TIM4 needs a prescaler. */
  assert(dacwf_plan(0.1f, CLK, 0xFFFFu, 2048, DACWF_MAX_SAMPLE_RATE_HZ, &p) && p.table_len >= 1024 && p.psc > 0);
  assert(dacwf_plan(1.0f, CLK, 0xFFFFFFFFu, 2048, DACWF_MAX_SAMPLE_RATE_HZ, &p) && p.psc == 0);
  /* Exact cases: 1 kHz from 260 MHz with 2048..1024 samples has a zero-error divider. */
  assert(dacwf_plan(1000.0f, CLK, 0xFFFFFFFFu, 2048, DACWF_MAX_SAMPLE_RATE_HZ, &p) && p.actual_frequency_hz == 1000.0f);
  /* 20 kHz is limited by the 1 MS/s update ceiling: <= 50 samples. */
  assert(dacwf_plan(20000.0f, CLK, 0xFFFFu, 2048, DACWF_MAX_SAMPLE_RATE_HZ, &p) && p.table_len <= 50 && p.table_len >= 25);
  /* Impossible requests fail cleanly. */
  assert(!dacwf_plan(0.0f, CLK, 0xFFFFu, 2048, DACWF_MAX_SAMPLE_RATE_HZ, &p));
  assert(!dacwf_plan(500000.0f, CLK, 0xFFFFu, 2048, DACWF_MAX_SAMPLE_RATE_HZ, &p));
  assert(!dacwf_plan(0.001f, CLK, 0xFFFFu, 4, DACWF_MAX_SAMPLE_RATE_HZ, &p)); /* divider > 2^32 */
  puts("ok"); return 0;
}''', SRC)

    def test_status_encoding(self):
        run_c(self, PRELUDE + r'''
int main(void){
  dacwf_channel_status_t ch[2] = {{DACWF_SINE, 1, 2048, 1.0f, 1.5f, 999.5f, 0.5f},
                                  {DACWF_DC, 1, 1, 0.0f, 2.0f, 0.0f, 0.0f}};
  uint8_t o[48]; memset(o, 0xAA, sizeof o);
  dacwf_encode_status(ch, o);
  assert(o[0] == 1 && o[1] == 0 && o[2] == 0 && o[3] == 0);
  assert(o[4] == DACWF_SINE && o[5] == 1 && (o[6] | (o[7] << 8)) == 2048);
  assert(rf(o + 8) == 1.0f && rf(o + 12) == 1.5f && rf(o + 16) == 999.5f && rf(o + 20) == 0.5f);
  assert(o[24] == DACWF_DC && o[25] == 1 && o[26] == 1 && o[27] == 0 && rf(o + 32) == 2.0f);
  assert(o[44] == 0 && o[45] == 0 && o[46] == 0 && o[47] == 0);
  puts("ok"); return 0;
}''', SRC)


if __name__ == '__main__':
    unittest.main()
