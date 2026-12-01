#include "boot_confirm.h"

#include <stddef.h>

static bool link_up(const boot_confirm_inputs_t *in)
{
    return in->host_packets > 0u && in->host_connected &&
           in->heartbeat_age_ms <= BOOT_CONFIRM_HEARTBEAT_MAX_AGE_MS &&
           in->uptime_ms >= BOOT_CONFIRM_LINK_MIN_MS;
}

boot_confirm_reason_t boot_confirm_decide(const boot_confirm_inputs_t *in)
{
    if (in == NULL) return BOOT_CONFIRM_WAIT;
    if (in->requested) return BOOT_CONFIRM_REQUESTED;
    if (link_up(in)) return BOOT_CONFIRM_LINK_UP;
    if (in->uptime_ms >= BOOT_CONFIRM_FALLBACK_MS) return BOOT_CONFIRM_FALLBACK;
    return BOOT_CONFIRM_WAIT;
}

const char *boot_confirm_reason_name(boot_confirm_reason_t reason)
{
    switch (reason) {
    case BOOT_CONFIRM_REQUESTED: return "host request";
    case BOOT_CONFIRM_LINK_UP: return "ground link up";
    case BOOT_CONFIRM_FALLBACK: return "10 s healthy";
    default: return "waiting";
    }
}
