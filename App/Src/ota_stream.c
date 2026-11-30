/*
 * OTA over a SEDSnet P2P stream (port 4510), docs/protocol.md section 4.
 *
 *   kind 0: full LaunchCore application image linked for the INACTIVE slot
 *           (A/B in HyperFlash; written while executing from the active slot)
 *   kind 1: LaunchCore bundle carrying a signed bootloader (staged in internal
 *           flash, applied by the bootloader on the next reset)
 *
 * Runs in the telemetry thread with the router lock held (P2P callbacks and
 * ota_stream_poll). Storage access is serialised with h7_storage_lock.
 */
#include "ota_stream.h"

#include "board_config.h"
#include "board_platform.h"
#include "h7_app.h"
#include "h7_storage.h"
#include "h7_telemetry.h"
#include "launchcore/image.h"
#include "launchcore/metadata.h"
#include "launchcore/update.h"
#include "stm32h7xx_hal.h"

#include <string.h>

enum {
    OP_BEGIN = 0x01,
    OP_CHUNK = 0x02,
    OP_FINISH = 0x03,
    OP_ABORT = 0x04,
    OP_STATUS = 0x05,
    OP_RESPONSE = 0x80,
};
enum {
    ST_OK = 0,
    ST_BAD_MESSAGE = 1,
    ST_BAD_STATE = 2,
    ST_BAD_OFFSET = 3,
    ST_NO_SPACE = 4,
    ST_STORAGE = 5,
    ST_BAD_IMAGE = 6,
    ST_INTERNAL = 7,
    ST_WRONG_SLOT = 8,
};
enum { KIND_APP = 0, KIND_BUNDLE = 1, KIND_NONE = 0xFF };

static SedsRouter *s_router;
static uint32_t s_stream;
static bool s_stream_open;
static uint8_t s_kind = KIND_NONE;
static bool s_lc_active;   /* launchcore_*_begin succeeded */
static uint32_t s_total;
static uint32_t s_expected;
static uint32_t s_reset_at_ms;
static launchcore_slot_id_t s_target_slot = LAUNCHCORE_SLOT_NONE;

static void put_u32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}

static uint32_t get_u32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static launchcore_slot_id_t running_slot(void)
{
    return h7_active_slot() ? LAUNCHCORE_SLOT_B : LAUNCHCORE_SLOT_A;
}

/* The slot launchcore_update_begin() will write (mirrors update_begin.c). */
static launchcore_slot_id_t launchcore_target(const launchcore_metadata_t *md)
{
    const launchcore_slot_id_t active = launchcore_slot_id_is_valid((launchcore_slot_id_t)md->active_slot)
                                            ? (launchcore_slot_id_t)md->active_slot
                                            : (launchcore_slot_id_t)md->confirmed_slot;
    return active == LAUNCHCORE_SLOT_A ? LAUNCHCORE_SLOT_B : LAUNCHCORE_SLOT_A;
}

static uint32_t slot_base(launchcore_slot_id_t s)
{
    return s == LAUNCHCORE_SLOT_B ? BOARD_SLOT_B_BASE : BOARD_SLOT_A_BASE;
}

static launchcore_slot_id_t safe_target(void)
{
    launchcore_metadata_t md;
    (void)launchcore_metadata_read_latest(&md);
    launchcore_slot_id_t t = launchcore_target(&md);
    if (t == running_slot() && md.pending_slot == (uint8_t)running_slot()) {
        /* Running a still-pending image (e.g. straight after recovery): it is
         * evidently healthy, so confirm it before targeting the other slot. */
        (void)launchcore_confirm_boot();
        (void)launchcore_metadata_read_latest(&md);
        t = launchcore_target(&md);
    }
    return t == running_slot() ? LAUNCHCORE_SLOT_NONE : t;
}

static void respond(uint8_t op, uint8_t status)
{
    uint8_t r[32];
    memset(r, 0, sizeof(r));
    r[0] = (uint8_t)(op | OP_RESPONSE);
    r[1] = status;
    put_u32(r + 4, s_expected);
    put_u32(r + 8, OTA_STREAM_MAX_CHUNK);
    r[12] = h7_active_slot();
    launchcore_slot_id_t t = s_target_slot;
    if (t == LAUNCHCORE_SLOT_NONE) {
        h7_storage_lock();
        t = safe_target();
        h7_storage_unlock();
    }
    r[13] = t == LAUNCHCORE_SLOT_A ? 0u : t == LAUNCHCORE_SLOT_B ? 1u : 0xFFu;
    put_u32(r + 16, t == LAUNCHCORE_SLOT_NONE ? 0u : slot_base(t));
    put_u32(r + 20, h7_app_version_packed());
    const board_boot_mailbox_t *mb = BOARD_BOOT_MAILBOX;
    put_u32(r + 24, mb->magic == BOARD_BOOT_MAILBOX_MAGIC ? mb->bootloader_version : 0u);
    if (s_stream_open) (void)seds_router_send_p2p_stream(s_router, s_stream, r, sizeof(r));
}

static void abort_transfer(void)
{
    if (s_lc_active) {
        if (s_kind == KIND_APP) (void)launchcore_update_abort();
        else if (s_kind == KIND_BUNDLE) (void)launchcore_bundle_update_abort();
    }
    s_lc_active = false;
    s_kind = KIND_NONE;
    s_total = 0;
    s_expected = 0;
    s_target_slot = LAUNCHCORE_SLOT_NONE;
}

static uint8_t lc_status(launchcore_status_t st)
{
    switch (st) {
    case LAUNCHCORE_OK: return ST_OK;
    case LAUNCHCORE_ERR_NO_SPACE: return ST_NO_SPACE;
    case LAUNCHCORE_ERR_BAD_STATE: return ST_BAD_STATE;
    case LAUNCHCORE_ERR_BAD_IMAGE:
    case LAUNCHCORE_ERR_VERIFY: return ST_BAD_IMAGE;
    case LAUNCHCORE_ERR_FLASH:
    case LAUNCHCORE_ERR_METADATA: return ST_STORAGE;
    default: return ST_INTERNAL;
    }
}

static uint8_t handle_begin(const uint8_t *p, size_t n)
{
    if (n != 6u || (p[5] != KIND_APP && p[5] != KIND_BUNDLE)) return ST_BAD_MESSAGE;
    abort_transfer();
    const uint32_t total = get_u32(p + 1);
    if (total == 0u) return ST_BAD_MESSAGE;
    if (p[5] == KIND_APP) {
        if (total > BOARD_SLOT_A_SIZE) return ST_NO_SPACE;
        h7_storage_lock();
        s_target_slot = safe_target();
        h7_storage_unlock();
        if (s_target_slot == LAUNCHCORE_SLOT_NONE) return ST_BAD_STATE;
        /* launchcore_update_begin happens on the first chunk, once the image
         * header proves the image was linked for the target slot. */
    } else {
        if (total > BOARD_BOOTLOADER_STAGING_SIZE) return ST_NO_SPACE;
        h7_storage_lock();
        const launchcore_status_t st = launchcore_bundle_update_begin(total);
        h7_storage_unlock();
        if (st != LAUNCHCORE_OK) return lc_status(st);
        s_lc_active = true;
    }
    s_kind = p[5];
    s_total = total;
    s_expected = 0;
    h7_log("ota: begin %s, %lu bytes", s_kind == KIND_APP ? "application" : "bootloader bundle",
           (unsigned long)total);
    return ST_OK;
}

static uint8_t handle_chunk(const uint8_t *p, size_t n)
{
    if (s_kind == KIND_NONE) return ST_BAD_STATE;
    if (n < 6u) return ST_BAD_MESSAGE;
    const uint32_t offset = get_u32(p + 1);
    const uint8_t *data = p + 5;
    const uint32_t len = (uint32_t)(n - 5u);
    if (len > OTA_STREAM_MAX_CHUNK) return ST_BAD_MESSAGE;
    if (offset != s_expected || len > s_total - offset) return ST_BAD_OFFSET;
    const bool last = offset + len == s_total;
    if ((offset % BOARD_FLASH_WRITE_ALIGNMENT) != 0u || (!last && (len % BOARD_FLASH_WRITE_ALIGNMENT) != 0u))
        return ST_BAD_OFFSET;

    launchcore_status_t st;
    h7_storage_lock();
    if (s_kind == KIND_APP && !s_lc_active) {
        if (offset != 0u || len < sizeof(launchcore_image_header_t)) {
            h7_storage_unlock();
            return ST_BAD_MESSAGE;
        }
        launchcore_image_header_t h;
        memcpy(&h, data, sizeof(h));
        if (launchcore_image_validate_header(&h) != LAUNCHCORE_IMAGE_OK) {
            h7_storage_unlock();
            return ST_BAD_IMAGE;
        }
        if (h.slot_base_addr != slot_base(s_target_slot)) {
            h7_storage_unlock();
            return ST_WRONG_SLOT;
        }
        launchcore_update_info_t info;
        memset(&info, 0, sizeof(info));
        info.image_size = s_total;
        info.version_major = h.version_major;
        info.version_minor = h.version_minor;
        info.version_patch = h.version_patch;
        info.version_build = h.version_build;
        st = launchcore_update_begin(&info);
        if (st != LAUNCHCORE_OK) {
            h7_storage_unlock();
            return lc_status(st);
        }
        s_lc_active = true;
    }
    st = s_kind == KIND_APP ? launchcore_update_write(data, len) : launchcore_bundle_update_write(data, len);
    h7_storage_unlock();
    if (st != LAUNCHCORE_OK) return lc_status(st);
    s_expected += len;
    return ST_OK;
}

static uint8_t handle_finish(void)
{
    if (s_kind == KIND_NONE || !s_lc_active) return ST_BAD_STATE;
    if (s_expected != s_total) return ST_BAD_OFFSET;
    h7_storage_lock();
    const launchcore_status_t st =
        s_kind == KIND_APP ? launchcore_update_finish() : launchcore_bundle_update_finish();
    h7_storage_unlock();
    if (st != LAUNCHCORE_OK) {
        h7_log("ota: finish failed (%d)", (int)st);
        abort_transfer();
        return lc_status(st);
    }
    h7_log("ota: %s staged; rebooting", s_kind == KIND_APP ? "image" : "bootloader");
    s_lc_active = false;
    s_kind = KIND_NONE;
    s_reset_at_ms = h7_uptime_ms() + 500u;
    if (s_reset_at_ms == 0u) s_reset_at_ms = 1u;
    return ST_OK;
}

static SedsResult on_stream(const SedsP2pStreamEventView *ev, void *user)
{
    (void)user;
    switch (ev->kind) {
    case SEDS_P2P_STREAM_ACCEPTED:
        if (s_stream_open && s_stream != ev->stream_id) abort_transfer();
        s_stream = ev->stream_id;
        s_stream_open = true;
        break;
    case SEDS_P2P_STREAM_DATA: {
        if (!s_stream_open || ev->stream_id != s_stream || ev->payload_len == 0u) break;
        const uint8_t op = ev->payload[0];
        uint8_t st = ST_BAD_MESSAGE;
        switch (op) {
        case OP_BEGIN: st = handle_begin(ev->payload, ev->payload_len); break;
        case OP_CHUNK: st = handle_chunk(ev->payload, ev->payload_len); break;
        case OP_FINISH: st = ev->payload_len == 1u ? handle_finish() : ST_BAD_MESSAGE; break;
        case OP_ABORT: abort_transfer(); st = ST_OK; break;
        case OP_STATUS: st = ST_OK; break;
        default: break;
        }
        respond(op, st);
        break;
    }
    case SEDS_P2P_STREAM_CLOSED:
    case SEDS_P2P_STREAM_RESET:
        if (ev->stream_id == s_stream) {
            if (s_reset_at_ms == 0u) abort_transfer();
            s_stream_open = false;
        }
        break;
    default:
        break;
    }
    return SEDS_OK;
}

void ota_stream_init(SedsRouter *router)
{
    s_router = router;
    (void)seds_router_bind_p2p_stream_port(router, OTA_STREAM_PORT, on_stream, NULL);
}

void ota_stream_poll(void)
{
    if (s_reset_at_ms != 0u && (int32_t)(h7_uptime_ms() - s_reset_at_ms) >= 0) {
        HAL_Delay(20);
        NVIC_SystemReset();
    }
}

bool ota_stream_busy(void)
{
    return s_kind != KIND_NONE;
}
