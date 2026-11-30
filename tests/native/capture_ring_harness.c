/* Randomised model test for App/Src/capture_ring.c (built by
 * tests/test_app_capture.py). One producer writes frames that encode their
 * own capture frame index; a gating cursor (SD model) consumes in chunks and
 * a lossy cursor (stream model) samples. Checks: no gated data is ever
 * overwritten, drops are counted and reflected by the gap log, lossy reads
 * never return torn/stale frames, and 32-bit counter wrap is harmless.
 * Usage: capture_ring_harness <seed> <start_count_hex> <start_frame_hex> */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "capture_ring.h"

#define FS 6u          /* 3 channels */
#define BURST 16u      /* frames per producer write */
#define CHUNK 64u
#define REGION 1000u   /* -> size 960 */

static uint32_t rng_state;
static uint32_t rnd(void)
{
    rng_state = rng_state * 1664525u + 1013904223u;
    return rng_state >> 8;
}

static void enc(uint8_t *f, uint32_t k)
{
    uint16_t s[3] = {(uint16_t)k, (uint16_t)(k >> 16), (uint16_t)~k};
    memcpy(f, s, FS);
}

static uint32_t dec(const uint8_t *f)
{
    uint16_t s[3];
    memcpy(s, f, FS);
    assert(s[2] == (uint16_t)~s[0]);
    return (uint32_t)s[0] | ((uint32_t)s[1] << 16);
}

int main(int argc, char **argv)
{
    rng_state = argc > 1 ? (uint32_t)strtoul(argv[1], NULL, 0) : 1u;
    uint32_t c0 = argc > 2 ? (uint32_t)strtoul(argv[2], NULL, 16) : 0u;
    uint32_t f0 = argc > 3 ? (uint32_t)strtoul(argv[3], NULL, 16) : 0u;

    static uint8_t region[REGION];
    capture_ring_t r;
    assert(capture_ring_init(&r, region, REGION, CHUNK, FS, BURST * FS));
    assert(r.size == 960u);
    /* Start every counter at an arbitrary point (e.g. just before 2^32). */
    r.head_count = c0;
    r.head_frame = f0;
    capture_ring_set_gate(&r, true);
    assert(r.gate_count == c0);

    capture_ring_cursor_t sd = {c0, 0u, f0}, st = {c0, 0u, f0};

    uint32_t next_k = f0;      /* capture index of the next produced frame */
    uint32_t produced = 0, dropped_model = 0;
    uint8_t asm_buf[FS];       /* SD frame reassembly */
    uint32_t asm_len = 0;
    uint32_t sd_frames = 0, st_frames = 0, st_skipped = 0;
    uint32_t sd_expect_ring_frame = f0;
    uint8_t burst[BURST * FS];
    uint8_t rd[64 * FS];

    for (int iter = 0; iter < 200000; ++iter) {
        /* Producer: 1..BURST frames. */
        uint32_t n = 1u + rnd() % BURST;
        for (uint32_t i = 0; i < n; ++i) enc(&burst[i * FS], next_k + i);
        uint32_t used_before = r.head_count - r.gate_count;
        uint32_t stored = capture_ring_write(&r, burst, n);
        uint32_t fit = (r.size - used_before) / FS;
        assert(stored == (n < fit ? n : fit));
        assert(r.head_count - r.gate_count <= r.size);
        dropped_model += n - stored;
        next_k += n;
        produced += n;
        assert(r.dropped == dropped_model);

        /* SD consumer: sometimes stalls (forces drops), reads whole chunks. */
        int phase = (iter / 5000) % 3; /* 0 fast, 1 slow, 2 stalled */
        int reads = phase == 0 ? 3 : (phase == 1 ? (rnd() % 4 == 0) : 0);
        for (int k = 0; k < reads; ++k) {
            if (capture_ring_available(&r, &sd) < CHUNK) break;
            const uint8_t *p;
            uint32_t got = capture_ring_peek(&r, &sd, &p, CHUNK);
            assert(got == CHUNK); /* chunk aligned: never split by the wrap */
            assert(((uintptr_t)(p - region)) % CHUNK == 0u);
            for (uint32_t i = 0; i < got; ++i) {
                asm_buf[asm_len++] = p[i];
                if (asm_len == FS) {
                    uint32_t k2 = dec(asm_buf);
                    assert(k2 == capture_ring_frame_index(&r, sd_expect_ring_frame, NULL));
                    sd_expect_ring_frame++;
                    sd_frames++;
                    asm_len = 0;
                }
            }
            capture_ring_advance(&r, &sd, got, true);
            assert(r.gate_count == sd.count);
        }

        /* Lossy stream consumer: irregular. */
        if (rnd() % 3 == 0) {
            uint32_t skipped = 0;
            uint32_t got = capture_ring_read_lossy(&r, &st, rd, 1u + rnd() % 64u, 40u, &skipped);
            st_skipped += skipped;
            uint32_t contig = 0;
            for (uint32_t i = 0; i < got; ++i) {
                uint32_t idx = capture_ring_frame_index(&r, st.frame + i, i == 0 ? &contig : NULL);
                assert(dec(&rd[i * FS]) == idx);
            }
            if (got) capture_ring_advance(&r, &st, got * FS, false);
            st_frames += got;
        }
    }
    /* Drain SD; everything stored must come out exactly once. */
    while (capture_ring_available(&r, &sd) > 0u) {
        const uint8_t *p;
        uint32_t got = capture_ring_peek(&r, &sd, &p, CHUNK);
        assert(got > 0u);
        for (uint32_t i = 0; i < got; ++i) {
            asm_buf[asm_len++] = p[i];
            if (asm_len == FS) {
                assert(dec(asm_buf) == capture_ring_frame_index(&r, sd_expect_ring_frame, NULL));
                sd_expect_ring_frame++;
                sd_frames++;
                asm_len = 0;
            }
        }
        capture_ring_advance(&r, &sd, got, true);
    }
    assert(asm_len == 0u);
    assert(sd_frames + dropped_model == produced);
    assert(r.head_frame - f0 == sd_frames);
    assert(dropped_model > 0u && st_frames > 0u);
    printf("produced=%u sd=%u dropped=%u stream=%u stream_skipped=%u gaps=%u\n", produced, sd_frames, dropped_model,
           st_frames, st_skipped, r.gap_seq);
    return 0;
}
