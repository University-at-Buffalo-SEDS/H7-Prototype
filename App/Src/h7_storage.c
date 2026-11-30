#include "h7_storage.h"

#include "launchcore/persist.h"
#include "launchcore/storage.h"
#include "tx_api.h"

extern const launchcore_storage_driver_t launchcore_board_storage_driver;

static TX_MUTEX s_storage_mutex;
static TX_MUTEX s_sha_mutex;
static bool s_ready;

void h7_storage_init(void)
{
    if (s_ready) return;
    (void)tx_mutex_create(&s_storage_mutex, "h7 storage", TX_INHERIT);
    (void)tx_mutex_create(&s_sha_mutex, "h7 sha256", TX_INHERIT);
    launchcore_storage_set_driver(&launchcore_board_storage_driver);
    (void)launchcore_storage_init();
    s_ready = true;
}

static bool in_thread(void)
{
    return s_ready && tx_thread_identify() != TX_NULL;
}

void h7_storage_lock(void)
{
    if (in_thread()) (void)tx_mutex_get(&s_storage_mutex, TX_WAIT_FOREVER);
}

void h7_storage_unlock(void)
{
    if (in_thread()) (void)tx_mutex_put(&s_storage_mutex);
}

/* Overrides of the weak hooks in Bootloader/sha256_hardware.c. */
void board_sha256_lock(void)
{
    if (in_thread()) (void)tx_mutex_get(&s_sha_mutex, TX_WAIT_FOREVER);
}

void board_sha256_unlock(void)
{
    if (in_thread()) (void)tx_mutex_put(&s_sha_mutex);
}

bool h7_persist_get(uint32_t key, void *value, size_t *size)
{
    launchcore_persist_strict_info_t info = {0};
    h7_storage_lock();
    const launchcore_persist_status_t st = launchcore_persist_get_strict(key, value, size, &info);
    h7_storage_unlock();
    return st == LAUNCHCORE_PERSIST_OK;
}

bool h7_persist_set(uint32_t key, const void *value, size_t size)
{
    launchcore_persist_strict_info_t info = {0};
    h7_storage_lock();
    launchcore_persist_status_t st = launchcore_persist_set_strict(key, value, size, &info);
    if (st != LAUNCHCORE_PERSIST_OK && info.health == LAUNCHCORE_PERSIST_HEALTH_VIRGIN)
        st = launchcore_persist_provision_virgin_strict(key, value, size, &info);
    h7_storage_unlock();
    return st == LAUNCHCORE_PERSIST_OK;
}

bool h7_persist_delete(uint32_t key)
{
    launchcore_persist_strict_info_t info = {0};
    h7_storage_lock();
    const launchcore_persist_status_t st = launchcore_persist_delete_strict(key, &info);
    h7_storage_unlock();
    return st == LAUNCHCORE_PERSIST_OK || st == LAUNCHCORE_PERSIST_NOT_FOUND;
}
