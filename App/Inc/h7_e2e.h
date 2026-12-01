#pragma once
/*
 * SEDSnet end-to-end key for this vehicle.
 *
 * The key comes from the LaunchCore provisioning record (entries e2e-key and,
 * optionally, e2e-key-id), which the bootloader stores in internal flash at
 * flash time (build.py flash --provision-e2e). Images carry no key.
 *
 * Non-flight builds (H7_E2E_DEV_FALLBACK=1) fall back to the compiled-in
 * development key (config/dev_e2e.key) when the board has no provisioned key.
 * Flight builds have no fallback: an unprovisioned board keeps SEDSnet off.
 */
#include <stdint.h>

typedef enum {
    H7_E2E_KEY_NONE = 0,         /* no key: SEDSnet stays off when encryption is on */
    H7_E2E_KEY_PROVISIONED = 1,  /* from the provisioning record */
    H7_E2E_KEY_DEV_FALLBACK = 2, /* compiled-in development key (non-flight builds) */
} h7_e2e_key_source_t;

/* Last result of h7_e2e_load_key(), for the debugger and status reports. */
extern volatile uint32_t g_h7_e2e_key_source;
/* launchcore_provision_status_t of the last E2E key lookup. */
extern volatile uint32_t g_h7_e2e_provision_status;

/* Fills key/key_id and returns where they came from. On H7_E2E_KEY_NONE the
 * outputs are zeroed. Wipe key after registering it. */
h7_e2e_key_source_t h7_e2e_load_key(uint8_t key[32], uint32_t *key_id);
