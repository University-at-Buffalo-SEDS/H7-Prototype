#pragma once
/* USB CDC byte-stream framing (docs/protocol.md section 1). Pure C, host tested.
 *   [A5 5A len_lo len_hi][SEDSnet frame, last 4 bytes = CRC32-LE of the rest]
 *   [A7 7A len_lo len_hi][ASCII text]
 * The deframer resynchronises after noise by scanning for a header and, for
 * SEDSnet frames, accepting a candidate only when its trailing CRC32 matches. */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define LINK_MAGIC_DATA0 0xA5u
#define LINK_MAGIC_DATA1 0x5Au
#define LINK_MAGIC_TEXT0 0xA7u
#define LINK_MAGIC_TEXT1 0x7Au
#define LINK_HEADER_SIZE 4u
#define LINK_MAX_PAYLOAD 2048u

typedef enum { LINK_FRAME_DATA = 0, LINK_FRAME_TEXT = 1 } link_frame_kind_t;

typedef void (*link_frame_cb_t)(link_frame_kind_t kind, const uint8_t *payload, size_t len, void *user);

typedef struct {
    uint8_t buf[LINK_HEADER_SIZE + LINK_MAX_PAYLOAD];
    size_t used;
    uint32_t frames;
    uint32_t crc_errors;
    uint32_t resync_bytes;
} link_deframer_t;

uint32_t link_crc32(const uint8_t *data, size_t len);
void link_header(uint8_t out[LINK_HEADER_SIZE], link_frame_kind_t kind, uint16_t len);
void link_deframer_init(link_deframer_t *d);
void link_deframer_push(link_deframer_t *d, const uint8_t *data, size_t len, link_frame_cb_t cb, void *user);
