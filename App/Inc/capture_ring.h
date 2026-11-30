#pragma once
/* Capture ring: single producer (the ADC DMA interrupt) writing whole frames
 * into a byte region, with independent consumer cursors.
 *
 * Pure C (no HAL/RTOS); unit tested on the host (tests/test_app_capture.py).
 *
 * Indices: every party keeps a monotonically increasing 32-bit byte count
 * plus its own position inside the region. Differences of counts are taken
 * modulo 2^32, so the counters may wrap freely (the region must be < 2 GiB).
 * Positions never need to be shared between contexts: only the producer's
 * head count and the gating cursor's count cross the ISR/thread boundary and
 * each is a single aligned 32-bit word (atomic on Cortex-M7).
 *
 * Gating: one cursor (the SD logger) may be registered as the gate. While the
 * gate is enabled the producer never overwrites bytes the gate has not
 * consumed: frames that do not fit are dropped and counted, and the drop is
 * recorded in a small gap log so consumers can recover the true capture
 * frame index (ring frame number + frames dropped before it).
 * Without a gate the producer overwrites the oldest data (lossy).
 *
 * Non-gating cursors (the host stream) are lossy readers: they copy data out
 * and validate afterwards that the producer has not lapped them.
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifndef CAPTURE_RING_GAP_LOG_LEN
#define CAPTURE_RING_GAP_LOG_LEN 512u /* >= ring chunks so SD-visible gaps stay indexed */
#endif

typedef struct {
    uint32_t ring_frame;    /* first ring frame stored after the gap */
    uint32_t dropped_total; /* cumulative frames dropped before ring_frame */
} capture_ring_gap_t;

typedef struct {
    uint32_t count; /* bytes consumed (mod 2^32) */
    uint32_t pos;   /* byte offset in the region */
    uint32_t frame; /* ring frames consumed (mod 2^32) */
} capture_ring_cursor_t;

typedef struct capture_ring {
    uint8_t *base;
    uint32_t size;       /* bytes in use (multiple of frame_size) */
    uint32_t frame_size; /* bytes per frame (> 0) */
    uint32_t max_burst;  /* largest single producer write in bytes (lossy-reader guard) */

    /* Producer state. head_count/head_frame/dropped are published to readers. */
    volatile uint32_t head_count;
    volatile uint32_t head_frame;
    volatile uint32_t dropped;
    uint32_t head_pos;

    /* Gate (SD cursor count, written by its consumer). */
    volatile uint32_t gate_count;
    volatile bool gate_enabled;

    /* Gap log written by the producer; gap_seq counts entries ever written. */
    capture_ring_gap_t gaps[CAPTURE_RING_GAP_LOG_LEN];
    volatile uint32_t gap_seq;
} capture_ring_t;

/* Initialise over [base, base+region_bytes). The used size is region_bytes
 * rounded down to a multiple of align_bytes (the SD chunk, so a gate cursor
 * that always advances in align_bytes steps reads contiguous chunks). Frames
 * are written byte-wise and may straddle the wrap. max_burst is the largest
 * single producer write in bytes (guard for lossy readers). Resets all
 * counters to 0, gate disabled. Returns false when the region is too small. */
bool capture_ring_init(capture_ring_t *r, uint8_t *base, uint32_t region_bytes, uint32_t align_bytes,
                       uint32_t frame_size, uint32_t max_burst);

/* Producer: append n frames from src (n*frame_size bytes). Returns frames
 * stored; the remainder is dropped and counted (only possible while gated). */
uint32_t capture_ring_write(capture_ring_t *r, const void *src, uint32_t n_frames);

/* Bytes not yet consumed by the gate (0 when the gate is disabled). */
uint32_t capture_ring_gate_backlog(const capture_ring_t *r);

/* Enable/disable the gate; enabling attaches it at the current head (or at
 * cursor->count if given). Call while the producer is quiescent or with the
 * producer interrupt masked. */
void capture_ring_set_gate(capture_ring_t *r, bool enabled);

/* Cursor helpers. A cursor created with capture_ring_cursor_at_head starts at
 * the producer's current head (no history). */
void capture_ring_cursor_reset(const capture_ring_t *r, capture_ring_cursor_t *c);
void capture_ring_cursor_at_head(const capture_ring_t *r, capture_ring_cursor_t *c);

/* Bytes available to the cursor (head - cursor). May exceed size for a
 * lapped lossy cursor. */
uint32_t capture_ring_available(const capture_ring_t *r, const capture_ring_cursor_t *c);

/* Contiguous readable bytes from the cursor position (bounded by the wrap,
 * by availability and by max_bytes). *ptr receives the address. */
uint32_t capture_ring_peek(const capture_ring_t *r, const capture_ring_cursor_t *c, const uint8_t **ptr,
                           uint32_t max_bytes);

/* Advance a cursor by n bytes (n must be a multiple of frame_size unless the
 * caller tracks frames itself; frame is advanced by n / frame_size). If the
 * cursor is the gate, the gate count is published. */
void capture_ring_advance(capture_ring_t *r, capture_ring_cursor_t *c, uint32_t n_bytes, bool is_gate);

/* Lossy read: copy up to max_frames whole frames at the cursor into dst
 * without advancing. Returns frames copied, or 0 if nothing is available.
 * If the producer lapped the cursor (before or during the copy) the cursor is
 * moved forward to keep_frames frames behind the head, *skipped receives the
 * number of ring frames skipped, and 0 is returned (call again). */
uint32_t capture_ring_read_lossy(capture_ring_t *r, capture_ring_cursor_t *c, void *dst, uint32_t max_frames,
                                 uint32_t keep_frames, uint32_t *skipped);

/* Capture frame index of ring frame f (ring frame + frames dropped before
 * it) and, optionally, the number of ring frames from f that are contiguous
 * (no drop between them; UINT32_MAX if no later gap is known). */
uint32_t capture_ring_frame_index(const capture_ring_t *r, uint32_t ring_frame, uint32_t *contiguous);
