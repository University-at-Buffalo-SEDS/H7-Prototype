/* Capture ring (see capture_ring.h). Pure C, no HAL/RTOS. */
#include "capture_ring.h"

#include <string.h>

#include "launchcore/fast.h"

/* Data must be visible before the count that publishes it (and a consumer's
 * reads must be complete before it releases space). DMB on Cortex-M7. */
#define RING_BARRIER() __sync_synchronize()

/* Both are part of capture_ring_write(), which runs in the ADC interrupt. */
LAUNCHCORE_FAST_INLINE uint32_t pos_add(const capture_ring_t *r, uint32_t pos, uint32_t n)
{
    /* n may exceed size (lapped lossy cursor); pos < size. */
    uint64_t p = (uint64_t)pos + (uint64_t)(n % r->size);
    if (p >= r->size) p -= r->size;
    return (uint32_t)p;
}

LAUNCHCORE_FAST_INLINE void copy_in(capture_ring_t *r, uint32_t pos, const uint8_t *src, uint32_t n)
{
    uint32_t first = r->size - pos;
    if (first > n) first = n;
    memcpy(r->base + pos, src, first);
    if (n > first) memcpy(r->base, src + first, n - first);
}

static void copy_out(const capture_ring_t *r, uint32_t pos, uint8_t *dst, uint32_t n)
{
    uint32_t first = r->size - pos;
    if (first > n) first = n;
    memcpy(dst, r->base + pos, first);
    if (n > first) memcpy(dst + first, r->base, n - first);
}

bool capture_ring_init(capture_ring_t *r, uint8_t *base, uint32_t region_bytes, uint32_t align_bytes,
                       uint32_t frame_size, uint32_t max_burst)
{
    memset(r, 0, sizeof(*r));
    if (base == NULL || frame_size == 0u || align_bytes == 0u) return false;
    if (region_bytes > 0x7FFFFFFFu) region_bytes = 0x7FFFFFFFu;
    uint32_t size = region_bytes - (region_bytes % align_bytes);
    /* Need room for at least two producer bursts so lossy readers can work. */
    if (size < frame_size || size < 2u * max_burst) return false;
    r->base = base;
    r->size = size;
    r->frame_size = frame_size;
    r->max_burst = max_burst;
    return true;
}

LAUNCHCORE_FAST uint32_t capture_ring_write(capture_ring_t *r, const void *src, uint32_t n_frames)
{
    if (r->size == 0u || n_frames == 0u) return 0u;
    uint32_t want = n_frames;
    if (r->gate_enabled) {
        uint32_t used = r->head_count - r->gate_count;
        uint32_t free_bytes = (used >= r->size) ? 0u : (r->size - used);
        uint32_t fit = free_bytes / r->frame_size;
        if (fit < want) want = fit;
    }
    uint32_t bytes = want * r->frame_size;
    if (want > 0u) {
        copy_in(r, r->head_pos, (const uint8_t *)src, bytes);
        r->head_pos = pos_add(r, r->head_pos, bytes);
    }
    uint32_t lost = n_frames - want;
    if (lost > 0u) {
        uint32_t frame_after = r->head_frame + want;
        uint32_t total = r->dropped + lost;
        uint32_t seq = r->gap_seq;
        capture_ring_gap_t *last = (seq > 0u) ? &r->gaps[(seq - 1u) % CAPTURE_RING_GAP_LOG_LEN] : NULL;
        if (last != NULL && last->ring_frame == frame_after) {
            /* Still full at the same point: extend the existing gap. */
            last->dropped_total = total;
        } else {
            capture_ring_gap_t *g = &r->gaps[seq % CAPTURE_RING_GAP_LOG_LEN];
            g->ring_frame = frame_after;
            g->dropped_total = total;
            RING_BARRIER();
            r->gap_seq = seq + 1u;
        }
        r->dropped = total;
    }
    RING_BARRIER();
    r->head_frame += want;
    r->head_count += bytes;
    return want;
}

uint32_t capture_ring_gate_backlog(const capture_ring_t *r)
{
    if (!r->gate_enabled) return 0u;
    return r->head_count - r->gate_count;
}

void capture_ring_set_gate(capture_ring_t *r, bool enabled)
{
    r->gate_count = r->head_count;
    RING_BARRIER();
    r->gate_enabled = enabled;
}

void capture_ring_cursor_reset(const capture_ring_t *r, capture_ring_cursor_t *c)
{
    (void)r;
    c->count = 0u;
    c->pos = 0u;
    c->frame = 0u;
}

void capture_ring_cursor_at_head(const capture_ring_t *r, capture_ring_cursor_t *c)
{
    /* head_frame/head_count are updated together only by the producer; a
     * reader in thread context may see a newer count than frame. Read the
     * frame first and derive the count from the cursor at frame 0. */
    uint32_t frame = r->head_frame;
    uint32_t delta_frames = frame - c->frame;
    uint32_t delta_bytes = delta_frames * r->frame_size;
    c->pos = pos_add(r, c->pos, delta_bytes % r->size);
    c->count += delta_bytes;
    c->frame = frame;
}

uint32_t capture_ring_available(const capture_ring_t *r, const capture_ring_cursor_t *c)
{
    uint32_t head = r->head_count;
    RING_BARRIER();
    return head - c->count;
}

uint32_t capture_ring_peek(const capture_ring_t *r, const capture_ring_cursor_t *c, const uint8_t **ptr,
                           uint32_t max_bytes)
{
    uint32_t avail = capture_ring_available(r, c);
    if (avail > r->size) avail = r->size;
    uint32_t contiguous = r->size - c->pos;
    uint32_t n = avail;
    if (n > contiguous) n = contiguous;
    if (n > max_bytes) n = max_bytes;
    *ptr = r->base + c->pos;
    return n;
}

void capture_ring_advance(capture_ring_t *r, capture_ring_cursor_t *c, uint32_t n_bytes, bool is_gate)
{
    c->pos = pos_add(r, c->pos, n_bytes);
    c->count += n_bytes;
    c->frame += n_bytes / r->frame_size;
    if (is_gate) {
        RING_BARRIER(); /* reads of the released bytes are complete */
        r->gate_count = c->count;
    }
}

static void lossy_resync(capture_ring_t *r, capture_ring_cursor_t *c, uint32_t keep_frames, uint32_t *skipped)
{
    /* Keep at most keep_frames, and never closer to the wrap guard. */
    uint32_t head_frame = r->head_frame;
    uint32_t max_keep = (r->size > 2u * r->max_burst ? r->size - 2u * r->max_burst : 0u) / r->frame_size;
    if (keep_frames > max_keep) keep_frames = max_keep;
    uint32_t target = head_frame - keep_frames;
    uint32_t delta = target - c->frame;
    if ((int32_t)delta <= 0) {
        if (skipped) *skipped = 0u;
        return;
    }
    capture_ring_cursor_t moved = *c;
    uint32_t bytes = delta * r->frame_size; /* exact mod 2^32 */
    moved.pos = pos_add(r, c->pos, bytes % r->size);
    moved.count = c->count + bytes;
    moved.frame = target;
    *c = moved;
    if (skipped) *skipped = delta;
}

uint32_t capture_ring_read_lossy(capture_ring_t *r, capture_ring_cursor_t *c, void *dst, uint32_t max_frames,
                                 uint32_t keep_frames, uint32_t *skipped)
{
    if (skipped) *skipped = 0u;
    if (r->size == 0u) return 0u;
    uint32_t head_frame = r->head_frame;
    RING_BARRIER();
    uint32_t avail_frames = head_frame - c->frame;
    uint64_t avail_bytes = (uint64_t)avail_frames * r->frame_size;
    if (avail_bytes + r->max_burst > r->size) {
        lossy_resync(r, c, keep_frames, skipped);
        return 0u;
    }
    if (avail_frames == 0u) return 0u;
    uint32_t n = avail_frames < max_frames ? avail_frames : max_frames;
    copy_out(r, c->pos, (uint8_t *)dst, n * r->frame_size);
    RING_BARRIER();
    /* Validate: the producer may have advanced while we copied. Data at our
     * start index is intact while head + burst - start <= size. */
    uint32_t head_now = r->head_frame;
    uint64_t lag = (uint64_t)(uint32_t)(head_now - c->frame) * r->frame_size;
    if (lag + r->max_burst > r->size) {
        lossy_resync(r, c, keep_frames, skipped);
        return 0u;
    }
    return n;
}

uint32_t capture_ring_frame_index(const capture_ring_t *r, uint32_t ring_frame, uint32_t *contiguous)
{
    uint32_t seq = r->gap_seq;
    RING_BARRIER();
    uint32_t n = seq < CAPTURE_RING_GAP_LOG_LEN ? seq : CAPTURE_RING_GAP_LOG_LEN;
    uint32_t dropped_before = 0u;
    uint32_t next_gap = UINT32_MAX;
    bool found = false;
    /* Newest to oldest; ring_frame values increase with seq (mod 2^32). */
    for (uint32_t i = 0; i < n; ++i) {
        const capture_ring_gap_t *g = &r->gaps[(seq - 1u - i) % CAPTURE_RING_GAP_LOG_LEN];
        int32_t d = (int32_t)(ring_frame - g->ring_frame);
        if (d >= 0) {
            dropped_before = g->dropped_total;
            found = true;
            break;
        }
        next_gap = g->ring_frame - ring_frame;
    }
    if (!found && n > 0u && seq > CAPTURE_RING_GAP_LOG_LEN) {
        /* Older than the log: best effort, assume no drops after the oldest
         * evicted entry beyond what the oldest kept entry implies. */
        const capture_ring_gap_t *oldest = &r->gaps[(seq - n) % CAPTURE_RING_GAP_LOG_LEN];
        dropped_before = oldest->dropped_total;
    }
    if (contiguous) *contiguous = next_gap;
    return ring_frame + dropped_before;
}
