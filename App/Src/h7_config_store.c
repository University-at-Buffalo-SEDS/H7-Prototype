#include "h7_config.h"
#include "h7_storage.h"
#include "tx_api.h"

#include <string.h>

#define MAX_LISTENERS 4u

static h7_config_t s_config;
static h7_config_listener_t s_listeners[MAX_LISTENERS];
static TX_MUTEX s_mutex;
static bool s_mutex_ready;

static void notify(void)
{
    const h7_config_t snapshot = s_config;
    for (unsigned i = 0; i < MAX_LISTENERS; ++i)
        if (s_listeners[i]) s_listeners[i](&snapshot);
}

void h7_config_store_init(void)
{
    if (!s_mutex_ready && tx_mutex_create(&s_mutex, "h7 config", TX_INHERIT) == TX_SUCCESS)
        s_mutex_ready = true;
    h7_config_defaults(&s_config);
    uint8_t wire[H7_CONFIG_WIRE_SIZE];
    size_t size = sizeof(wire);
    h7_config_t loaded;
    if (h7_persist_get(H7_PERSIST_KEY_CONFIG, wire, &size) && size == sizeof(wire) &&
        h7_config_decode(wire, size, &loaded) == H7_CONFIG_OK)
        s_config = loaded;
}

const h7_config_t *h7_config_get(void)
{
    return &s_config;
}

h7_config_status_t h7_config_store_set(const h7_config_t *cfg)
{
    const h7_config_status_t st = h7_config_validate(cfg);
    if (st != H7_CONFIG_OK) return st;
    uint8_t wire[H7_CONFIG_WIRE_SIZE];
    h7_config_encode(cfg, wire);
    if (s_mutex_ready) (void)tx_mutex_get(&s_mutex, TX_WAIT_FOREVER);
    s_config = *cfg;
    if (s_mutex_ready) (void)tx_mutex_put(&s_mutex);
    (void)h7_persist_set(H7_PERSIST_KEY_CONFIG, wire, sizeof(wire));
    notify();
    return H7_CONFIG_OK;
}

void h7_config_store_reset_defaults(void)
{
    h7_config_t d;
    h7_config_defaults(&d);
    (void)h7_config_store_set(&d);
}

bool h7_config_subscribe(h7_config_listener_t listener)
{
    for (unsigned i = 0; i < MAX_LISTENERS; ++i) {
        if (s_listeners[i] == listener) return true;
        if (s_listeners[i] == NULL) {
            s_listeners[i] = listener;
            return true;
        }
    }
    return false;
}
