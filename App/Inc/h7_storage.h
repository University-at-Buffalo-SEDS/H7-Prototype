#pragma once
/* Serialises LaunchCore storage/metadata/persist access between threads and
 * wraps the persistent key/value store. */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define H7_PERSIST_KEY_CONFIG 0x48374346u /* "H7CF" */

/* Register LaunchCore's routed storage driver (App/Src/h7_storage_driver.c). */
bool h7_storage_driver_register(void);
/* Arm HyperFlash writes from the bootloader's probe results; false when the
 * bootloader did not report a working HyperFlash (OTA then fails cleanly). */
bool h7_storage_flash_init(void);
void h7_storage_init(void);
void h7_storage_lock(void);
void h7_storage_unlock(void);
bool h7_persist_get(uint32_t key, void *value, size_t *size);
bool h7_persist_set(uint32_t key, const void *value, size_t size);
bool h7_persist_delete(uint32_t key);
