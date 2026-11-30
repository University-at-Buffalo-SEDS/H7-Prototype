#pragma once
/* SEDSnet cryptography provider using the STM32H735 HASH accelerator.
 * Same HMAC-SHA256 stream + 16-byte tag scheme as SEDSnet's software
 * fallback (src/crypto.rs), so a host using a software key interoperates.
 * Copied from DAQ-Board/Core/Src/sedsnet_hardware_crypto.c. */
#include "sedsnet.h"
#include <stddef.h>
#include <stdint.h>

#define H7_E2E_KEY_ID 0x48370001u

SedsResult sedsnet_hardware_crypto_init(void);
SedsResult sedsnet_hardware_crypto_register_key(uint32_t key_id, const uint8_t key[32]);
void sedsnet_hardware_crypto_clear_keys(void);
