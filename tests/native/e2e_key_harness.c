/* Host harness for App/Src/h7_e2e.c. Reads one scenario per line:
 *   <status> <key_len> <has_id> <id_hex>
 * status: launchcore_provision_status_t returned for the E2E key lookup.
 * Prints: <source> <key_id_hex> <first key byte hex> <last key byte hex>. */
#include "h7_e2e.h"
#include "launchcore/provision.h"

#include <stdio.h>
#include <string.h>

static int s_status, s_key_len, s_has_id;
static unsigned s_id;

launchcore_provision_status_t launchcore_provision_get(uint16_t tag, void *out, size_t out_size, size_t *out_len)
{
    if (tag == LAUNCHCORE_PROVISION_TAG_E2E_KEY) {
        if (s_status != LAUNCHCORE_PROVISION_OK) return (launchcore_provision_status_t)s_status;
        *out_len = (size_t)s_key_len;
        if ((size_t)s_key_len > out_size) return LAUNCHCORE_PROVISION_ERR_TOO_SMALL;
        for (int i = 0; i < s_key_len; i++) ((uint8_t *)out)[i] = (uint8_t)(0x10 + i);
        return LAUNCHCORE_PROVISION_OK;
    }
    if (tag == LAUNCHCORE_PROVISION_TAG_E2E_KEY_ID && s_has_id) {
        if (out_size < 4u) return LAUNCHCORE_PROVISION_ERR_TOO_SMALL;
        uint8_t *b = out;
        b[0] = (uint8_t)s_id; b[1] = (uint8_t)(s_id >> 8); b[2] = (uint8_t)(s_id >> 16); b[3] = (uint8_t)(s_id >> 24);
        *out_len = 4u;
        return LAUNCHCORE_PROVISION_OK;
    }
    return LAUNCHCORE_PROVISION_ERR_NOT_FOUND;
}

int main(void)
{
    while (scanf("%d %d %d %x", &s_status, &s_key_len, &s_has_id, &s_id) == 4) {
        uint8_t key[32];
        memset(key, 0xAA, sizeof(key));
        uint32_t id = 0xFFFFFFFFu;
        const h7_e2e_key_source_t source = h7_e2e_load_key(key, &id);
        if ((uint32_t)source != g_h7_e2e_key_source) return 2;
        printf("%d %08x %02x %02x\n", (int)source, (unsigned)id, key[0], key[31]);
    }
    return 0;
}
