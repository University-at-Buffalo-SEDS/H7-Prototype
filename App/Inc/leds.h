#pragma once
/* LED1..LED9 (three RGB LEDs D2/D11/D12 via 2N7002, active high) and the
 * sequencer. Wire layouts: docs/protocol.md H7_LED_COMMAND / H7_LED_STATE. */
#include <stddef.h>
#include <stdint.h>

#define LEDS_COUNT 9u
#define LEDS_STATE_WIRE_SIZE 12u

void leds_init(void);
/* Thread safe; validates and queues. Returns 0 on success, negative on reject. */
int leds_submit_command(const uint8_t *payload, size_t len);
/* Called every ~5 ms from the service thread; advances sequences/patterns. */
void leds_service(uint32_t now_ms);
void leds_encode_state(uint8_t out[LEDS_STATE_WIRE_SIZE]);
/* Immediate set used by the application itself (e.g. fault indication). */
void leds_set(uint16_t mask, uint16_t values);
