"""LED sequencer (App/Src/led_sequencer.c): command validation, SET/STOP,
sequence timing and repeat, built-in patterns and H7_LED_STATE encoding.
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
        ran = subprocess.run([str(exe)], text=True, capture_output=True, timeout=60)
        test.assertEqual(ran.returncode, 0, ran.stdout + ran.stderr)
        return ran.stdout


PRELUDE = r'''
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "led_sequencer.h"
static size_t hdr(uint8_t *b, uint8_t op, uint16_t mask, uint16_t values, uint8_t pat, uint8_t rep,
                  uint16_t steps, uint16_t period) {
  memset(b, 0, 12 + 4 * steps);
  b[0] = 1; b[1] = op; b[2] = mask; b[3] = mask >> 8; b[4] = values; b[5] = values >> 8;
  b[6] = pat; b[7] = rep; b[8] = steps; b[9] = steps >> 8; b[10] = period; b[11] = period >> 8;
  return 12 + 4u * steps;
}
static void step(uint8_t *b, unsigned i, uint16_t bits, uint16_t dur) {
  uint8_t *p = b + 12 + 4 * i; p[0] = bits; p[1] = bits >> 8; p[2] = dur; p[3] = dur >> 8;
}
static uint32_t rd32(const uint8_t *p){return p[0]|(p[1]<<8)|(p[2]<<16)|((uint32_t)p[3]<<24);}
static uint16_t rd16(const uint8_t *p){return (uint16_t)(p[0]|(p[1]<<8));}
'''

SRC = ['App/Src/led_sequencer.c']


@unittest.skipUnless(CC, 'no host C compiler')
class LedSequencerTests(unittest.TestCase):
    def test_validation(self):
        run_c(self, PRELUDE + r'''
int main(void){
  uint8_t b[12 + 4 * 70]; ledseq_command_t c; size_t n;
  n = hdr(b, LEDSEQ_OP_SET, 0x1FF, 0x5, 0, 0, 0, 0);
  assert(ledseq_decode_command(b, n, &c) == 0 && c.mask == 0x1FF && c.values == 5);
  assert(ledseq_decode_command(b, n - 1, &c) == LEDSEQ_ERR_LENGTH);
  assert(ledseq_decode_command(b, n + 4, &c) == LEDSEQ_ERR_LENGTH);   /* trailing junk */
  assert(ledseq_decode_command(NULL, 12, &c) == LEDSEQ_ERR_LENGTH);
  b[0] = 2; assert(ledseq_decode_command(b, n, &c) == LEDSEQ_ERR_VERSION); b[0] = 1;
  b[1] = 4; assert(ledseq_decode_command(b, n, &c) == LEDSEQ_ERR_RANGE);
  /* Sequence: length must match step_count, 1..64 steps, durations > 0. */
  n = hdr(b, LEDSEQ_OP_PLAY_SEQUENCE, 0, 0, 0, 0, 2, 0); step(b, 0, 1, 10); step(b, 1, 2, 20);
  assert(ledseq_decode_command(b, n, &c) == 0 && c.step_count == 2 && c.steps[1].duration_ms == 20);
  assert(ledseq_decode_command(b, n - 4, &c) == LEDSEQ_ERR_LENGTH);
  step(b, 1, 2, 0); assert(ledseq_decode_command(b, n, &c) == LEDSEQ_ERR_RANGE);
  n = hdr(b, LEDSEQ_OP_PLAY_SEQUENCE, 0, 0, 0, 0, 0, 0);
  assert(ledseq_decode_command(b, n, &c) == LEDSEQ_ERR_RANGE);
  n = hdr(b, LEDSEQ_OP_PLAY_SEQUENCE, 0, 0, 0, 0, 65, 0);
  for (unsigned i = 0; i < 65; i++) step(b, i, 1, 1);
  assert(ledseq_decode_command(b, n, &c) == LEDSEQ_ERR_RANGE);
  n = hdr(b, LEDSEQ_OP_PLAY_SEQUENCE, 0, 0, 0, 0, 64, 0);
  for (unsigned i = 0; i < 64; i++) step(b, i, 0xFFFF, 1);
  assert(ledseq_decode_command(b, n, &c) == 0 && c.steps[63].led_bits == 0x1FF); /* masked to LED1..9 */
  /* Pattern: id 0..4, period 0 -> 200 ms. */
  n = hdr(b, LEDSEQ_OP_PLAY_PATTERN, 0, 0, 4, 0, 0, 0);
  assert(ledseq_decode_command(b, n, &c) == 0 && c.period_ms == 200);
  n = hdr(b, LEDSEQ_OP_PLAY_PATTERN, 0, 0, 5, 0, 0, 0);
  assert(ledseq_decode_command(b, n, &c) == LEDSEQ_ERR_RANGE);
  puts("ok"); return 0;
}''', SRC)

    def test_set_stop_and_state_encoding(self):
        run_c(self, PRELUDE + r'''
int main(void){
  ledseq_t s; ledseq_init(&s); uint8_t b[64]; ledseq_command_t c; uint8_t st[12];
  hdr(b, LEDSEQ_OP_SET, 0x0F, 0x05, 0, 0, 0, 0); assert(!ledseq_decode_command(b, 12, &c));
  ledseq_apply(&s, &c, 0); assert(ledseq_tick(&s, 1) == 0x05);
  /* Only masked LEDs change; bits above LED9 ignored. */
  hdr(b, LEDSEQ_OP_SET, 0xF00C, 0xFFF8, 0, 0, 0, 0); assert(!ledseq_decode_command(b, 12, &c));
  ledseq_apply(&s, &c, 2); assert(ledseq_tick(&s, 3) == 0x09);
  ledseq_encode_state(&s, st);
  assert(st[0] == 1 && st[1] == LEDSEQ_MODE_STATIC && st[2] == 0 && st[3] == 0 && rd16(st + 4) == 0x09);
  /* Pattern then STOP returns to the static state. */
  hdr(b, LEDSEQ_OP_PLAY_PATTERN, 0, 0, LEDSEQ_PATTERN_BLINK_ALL, 0, 0, 100); assert(!ledseq_decode_command(b, 12, &c));
  ledseq_apply(&s, &c, 1000); assert(ledseq_tick(&s, 1000) == 0x1FF);
  ledseq_encode_state(&s, st); assert(st[1] == LEDSEQ_MODE_PATTERN && st[2] == LEDSEQ_PATTERN_BLINK_ALL);
  hdr(b, LEDSEQ_OP_STOP, 0, 0, 0, 0, 0, 0); assert(!ledseq_decode_command(b, 12, &c));
  ledseq_apply(&s, &c, 1010); assert(ledseq_tick(&s, 1010) == 0x09 && s.mode == LEDSEQ_MODE_STATIC);
  /* Application set == SET. */
  ledseq_set(&s, 0x100, 0x100); assert(ledseq_tick(&s, 1020) == 0x109);
  puts("ok"); return 0;
}''', SRC)

    def test_sequence_timing_repeat_and_wrap(self):
        run_c(self, PRELUDE + r'''
int main(void){
  ledseq_t s; ledseq_init(&s); uint8_t b[64]; ledseq_command_t c; uint8_t st[12];
  ledseq_set(&s, 0x1FF, 0x100);
  size_t n = hdr(b, LEDSEQ_OP_PLAY_SEQUENCE, 0, 0, 0, 2, 3, 0);
  step(b, 0, 0x001, 100); step(b, 1, 0x002, 50); step(b, 2, 0x004, 25);
  assert(!ledseq_decode_command(b, n, &c));
  uint32_t t0 = 0xFFFFFF00u; /* uptime wrap inside the run */
  ledseq_apply(&s, &c, t0);
  assert(ledseq_tick(&s, t0) == 0x001 && ledseq_tick(&s, t0 + 99) == 0x001);
  assert(ledseq_tick(&s, t0 + 100) == 0x002 && ledseq_tick(&s, t0 + 149) == 0x002);
  assert(ledseq_tick(&s, t0 + 150) == 0x004);
  ledseq_encode_state(&s, st); assert(rd16(st + 6) == 2 && rd32(st + 8) == 0 && st[1] == LEDSEQ_MODE_SEQUENCE);
  assert(ledseq_tick(&s, t0 + 175) == 0x001 && s.loops_done == 1);
  /* Late service (one step behind) catches up without drift. */
  assert(ledseq_tick(&s, t0 + 175 + 160) == 0x004 && s.step_index == 2);
  /* Second loop ends: repeat=2 reached -> static state again. */
  assert(ledseq_tick(&s, t0 + 350) == 0x100 && s.mode == LEDSEQ_MODE_STATIC);
  ledseq_encode_state(&s, st); assert(rd32(st + 8) == 2 && st[1] == LEDSEQ_MODE_STATIC);
  /* repeat=0 runs forever; a huge gap resynchronises instead of spinning. */
  n = hdr(b, LEDSEQ_OP_PLAY_SEQUENCE, 0, 0, 0, 0, 2, 0); step(b, 0, 1, 10); step(b, 1, 2, 10);
  assert(!ledseq_decode_command(b, n, &c)); ledseq_apply(&s, &c, 0);
  for (uint32_t t = 0; t < 100000; t += 5) ledseq_tick(&s, t);
  assert(s.mode == LEDSEQ_MODE_SEQUENCE && s.loops_done >= 4999);
  ledseq_tick(&s, 2000000000u); assert(s.mode == LEDSEQ_MODE_SEQUENCE && s.step_start_ms == 2000000000u);
  puts("ok"); return 0;
}''', SRC)

    def test_patterns(self):
        run_c(self, PRELUDE + r'''
int main(void){
  /* chase: one LED at a time over 9 steps */
  assert(ledseq_pattern_cycle(0) == 9);
  for (unsigned i = 0; i < 18; i++) assert(ledseq_pattern_frame(0, i) == (1u << (i % 9)));
  assert(ledseq_pattern_cycle(1) == 2 && ledseq_pattern_frame(1, 0) == 0x1FF && ledseq_pattern_frame(1, 1) == 0);
  /* RGB cycle: R = LED1/4/7, G = LED2/5/8, B = LED3/6/9 */
  assert(ledseq_pattern_frame(2, 0) == 0x049 && ledseq_pattern_frame(2, 1) == 0x092 && ledseq_pattern_frame(2, 2) == 0x124);
  assert((ledseq_pattern_frame(2,0) | ledseq_pattern_frame(2,1) | ledseq_pattern_frame(2,2)) == 0x1FF);
  /* heartbeat: two beats then rest */
  assert(ledseq_pattern_cycle(3) == 8 && ledseq_pattern_frame(3, 0) && !ledseq_pattern_frame(3, 1) &&
         ledseq_pattern_frame(3, 2) && !ledseq_pattern_frame(3, 3) && !ledseq_pattern_frame(3, 7));
  /* binary counter over 9 bits */
  assert(ledseq_pattern_cycle(4) == 512 && ledseq_pattern_frame(4, 5) == 5 && ledseq_pattern_frame(4, 512) == 0 &&
         ledseq_pattern_frame(4, 511) == 0x1FF);
  /* Pattern playback: period, repeat counted in full cycles. */
  ledseq_t s; ledseq_init(&s); uint8_t b[16]; ledseq_command_t c;
  hdr(b, LEDSEQ_OP_PLAY_PATTERN, 0, 0, LEDSEQ_PATTERN_RGB_CYCLE, 1, 0, 0);
  assert(!ledseq_decode_command(b, 12, &c)); ledseq_apply(&s, &c, 10);
  assert(ledseq_tick(&s, 10) == 0x049 && ledseq_tick(&s, 209) == 0x049 && ledseq_tick(&s, 210) == 0x092);
  assert(ledseq_tick(&s, 410) == 0x124 && ledseq_tick(&s, 610) == 0 && s.mode == LEDSEQ_MODE_STATIC && s.loops_done == 1);
  puts("ok"); return 0;
}''', SRC)


if __name__ == '__main__':
    unittest.main()
