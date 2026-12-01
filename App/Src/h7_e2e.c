#include "h7_e2e.h"

#include "launchcore/provision.h"
#include "sedsnet_hw_crypto.h"

#include <stddef.h>
#include <string.h>

#if H7_E2E_DEV_FALLBACK
#include "h7_e2e_key.h"
#endif

volatile uint32_t g_h7_e2e_key_source;
volatile uint32_t g_h7_e2e_provision_status;

static uint32_t provisioned_key_id(void)
{
    uint8_t raw[4];
    size_t len = 0u;
    if (launchcore_provision_get(LAUNCHCORE_PROVISION_TAG_E2E_KEY_ID, raw, sizeof(raw), &len) ==
            LAUNCHCORE_PROVISION_OK &&
        len == sizeof(raw)) {
        return (uint32_t)raw[0] | ((uint32_t)raw[1] << 8) | ((uint32_t)raw[2] << 16) | ((uint32_t)raw[3] << 24);
    }
    return H7_E2E_KEY_ID;
}

h7_e2e_key_source_t h7_e2e_load_key(uint8_t key[32], uint32_t *key_id)
{
    size_t len = 0u;
    const launchcore_provision_status_t st =
        launchcore_provision_get(LAUNCHCORE_PROVISION_TAG_E2E_KEY, key, 32u, &len);
    g_h7_e2e_provision_status = (uint32_t)st;
    h7_e2e_key_source_t source = H7_E2E_KEY_NONE;
    if (st == LAUNCHCORE_PROVISION_OK && len == 32u) {
        *key_id = provisioned_key_id();
        source = H7_E2E_KEY_PROVISIONED;
    } else {
#if H7_E2E_DEV_FALLBACK
        memcpy(key, g_h7_e2e_key, 32u);
        *key_id = H7_E2E_KEY_ID;
        source = H7_E2E_KEY_DEV_FALLBACK;
#endif
    }
    if (source == H7_E2E_KEY_NONE) {
        memset(key, 0, 32u);
        *key_id = 0u;
    }
    g_h7_e2e_key_source = (uint32_t)source;
    return source;
}
