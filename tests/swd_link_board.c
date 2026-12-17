/* Host stand-in for the board in tests/test_swd_link.py: boots, listens for the
 * recovery host and serves LCRP with the real swd_link.c and, when LaunchCore is
 * there, the real recovery_lcrp.c. */
#include "swd_link.h"
#include <setjmp.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

extern swd_link_t g_swd_link_test;
volatile int g_reset, g_stop, g_app_runs, g_boots;

void *board_memory(void) { return &g_swd_link_test; }
uint32_t board_memory_size(void) { return sizeof(g_swd_link_test); }

static uint32_t now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint32_t)(t.tv_sec * 1000 + t.tv_nsec / 1000000);
}

/* As write_text() in HwTest/Src/main.c. Returns the bytes that did not fit. */
uint32_t board_print(const uint8_t *data, uint32_t len)
{
    const uint32_t start = now_ms();
    uint32_t sent = 0;
    while (sent < len && now_ms() - start < 500u) sent += (uint32_t)swd_link_write(data + sent, len - sent, now_ms());
    return len - sent;
}

#ifdef WITH_LCRP
#include "launchcore/image.h"
#include "launchcore/metadata.h"
#include "launchcore/recovery_lcrp.h"
#include "launchcore/signing.h"
#include "launchcore/storage.h"

static jmp_buf s_boot;
uint8_t g_image[4u << 20];
volatile uint32_t g_image_size;

static void check_reset(void)
{
    if (g_reset || g_stop) longjmp(s_boot, 1);
}
static bool read_byte(uint8_t *byte, uint32_t timeout_ms)
{
    const uint32_t start = now_ms();
    do {
        check_reset();
        if (swd_link_read(byte)) return true;
    } while (now_ms() - start < timeout_ms);
    return false;
}
static void write_all(const uint8_t *data, size_t len) { (void)board_print(data, (uint32_t)len); }
static void system_reset(void) { longjmp(s_boot, 1); }
static const launchcore_lcrp_port_t s_port = {.read_byte = read_byte, .write = write_all, .now_ms = now_ms,
                                              .system_reset = system_reset};

launchcore_recovery_status_t launchcore_recovery_install_begin(uint32_t size)
{
    g_image_size = 0;
    return size <= sizeof(g_image) ? LAUNCHCORE_RECOVERY_OK : LAUNCHCORE_RECOVERY_ERR_NO_SPACE;
}
launchcore_recovery_status_t launchcore_recovery_install_write(const void *data, size_t len)
{
    memcpy(g_image + g_image_size, data, len);
    g_image_size += (uint32_t)len;
    return LAUNCHCORE_RECOVERY_OK;
}
launchcore_recovery_status_t launchcore_recovery_install_finish(void) { return LAUNCHCORE_RECOVERY_OK; }
launchcore_recovery_status_t launchcore_recovery_install_abort(void) { return LAUNCHCORE_RECOVERY_OK; }

uint32_t launchcore_crc32_update(uint32_t crc, const void *data, size_t len)
{
    const uint8_t *p = data;
    for (crc = ~crc; len != 0u; --len) {
        crc ^= *p++;
        for (int i = 0; i < 8; ++i) crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
    }
    return ~crc;
}
uint32_t launchcore_crc32(const void *data, size_t len) { return launchcore_crc32_update(0u, data, len); }
launchcore_metadata_status_t launchcore_metadata_read_latest(launchcore_metadata_t *out)
{
    memset(out, 0, sizeof(*out));
    return (launchcore_metadata_status_t)1; /* none stored */
}
launchcore_metadata_status_t launchcore_metadata_commit(const launchcore_metadata_t *next)
{
    (void)next;
    return (launchcore_metadata_status_t)0;
}
static const launchcore_storage_layout_t *layout(void)
{
    static const launchcore_storage_layout_t l = {.slot_a_base = 0x90040000u, .slot_a_size = 0x01000000u};
    return &l;
}
const launchcore_storage_driver_t *launchcore_storage_driver(void)
{
    static const launchcore_storage_driver_t driver = {.layout = layout};
    return &driver;
}
uint32_t launchcore_slot_base(launchcore_slot_id_t slot) { return (void)slot, 0x90040000u; }
uint32_t launchcore_slot_size(launchcore_slot_id_t slot) { return (void)slot, 0x01000000u; }
bool launchcore_platform_device_uid(uint8_t uid[LAUNCHCORE_PROVISION_UID_SIZE]) { return (void)uid, false; }
uint8_t launchcore_signing_mode(void) { return LAUNCHCORE_SIGNING_MODE_NONE; }
size_t launchcore_signing_key_ids(uint32_t *ids, size_t max) { return (void)ids, (void)max, 0u; }

void board_run(void)
{
    while (!g_stop) {
        if (setjmp(s_boot) != 0) continue;
        g_reset = 0;
        g_boots++;
        swd_link_init(false);
        launchcore_lcrp_t lcrp;
        launchcore_lcrp_init(&lcrp, &s_port);
        if (launchcore_lcrp_listen(&lcrp, 300u)) launchcore_lcrp_serve(&lcrp);
        swd_link_close();
        /* The application: its stack is where the rings were. */
        memset(&g_swd_link_test, 0xA5, sizeof(g_swd_link_test));
        g_app_runs = 1;
        while (!g_reset && !g_stop) {
        }
        g_app_runs = 0;
    }
}
#endif
