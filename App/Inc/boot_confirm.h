#pragma once
/*
 * When the running image confirms itself to LaunchCore (ends its trial).
 * Pure C: no HAL/RTOS dependencies, unit tested on the host
 * (tests/native/boot_confirm_harness.c).
 *
 * A freshly installed image boots as an unconfirmed trial. Until it confirms,
 * the bootloader counts its boots (three unconfirmed boots roll back) and OTA
 * refuses to write the other slot, because that slot holds the confirmed
 * fallback. The image confirms on the first of:
 *
 *   requested  the host sent system op 7 (operator decision).
 *   link up    the ground link is up, defined as all of:
 *                - at least one SEDSnet packet from the host was decoded and
 *                  dispatched to the H7 endpoint (USB framing CRC, SEDSnet
 *                  decode and, with encryption on, the router's E2E policy all
 *                  passed: the full receive path works);
 *                - the host holds the USB CDC port open (DTR asserted) now;
 *                - the telemetry thread made progress in the last
 *                  BOOT_CONFIRM_HEARTBEAT_MAX_AGE_MS (the same progress that
 *                  feeds IWDG1);
 *                - uptime >= BOOT_CONFIRM_LINK_MIN_MS, longer than the IWDG1
 *                  period (4 s), so start-up crashes and hangs in any thread
 *                  reset the board before it can confirm.
 *   fallback   uptime >= BOOT_CONFIRM_FALLBACK_MS with no link (unchanged
 *              behaviour: a healthy image on a board without a host).
 *
 * An image that crashes resets before any of these, so it is never confirmed;
 * the bootloader rolls back after max_boot_attempts unconfirmed boots.
 */
#include <stdbool.h>
#include <stdint.h>

#define BOOT_CONFIRM_FALLBACK_MS 10000u
#define BOOT_CONFIRM_LINK_MIN_MS 5000u
#define BOOT_CONFIRM_HEARTBEAT_MAX_AGE_MS 1000u
/* After a failed confirm (metadata write error), wait this long before retrying. */
#define BOOT_CONFIRM_RETRY_MS 1000u

typedef enum {
    BOOT_CONFIRM_WAIT = 0,
    BOOT_CONFIRM_REQUESTED = 1,
    BOOT_CONFIRM_LINK_UP = 2,
    BOOT_CONFIRM_FALLBACK = 3,
} boot_confirm_reason_t;

typedef struct {
    uint32_t uptime_ms;
    uint32_t host_packets;     /* packets dispatched to the H7 endpoint since boot */
    uint32_t heartbeat_age_ms; /* since the telemetry thread last made progress */
    bool host_connected;       /* USB CDC DTR asserted */
    bool requested;            /* system op 7 pending */
} boot_confirm_inputs_t;

boot_confirm_reason_t boot_confirm_decide(const boot_confirm_inputs_t *in);
const char *boot_confirm_reason_name(boot_confirm_reason_t reason);
