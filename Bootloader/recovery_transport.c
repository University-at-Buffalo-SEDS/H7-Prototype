/*
 * LaunchCore recovery over USART2 (PD5 TX / PD6 RX, AF7) -> ST-Link V3 VCP on
 * the P5/P6 debug header.  Wire protocol = ActuatorBoard26 "LCRP" (see
 * docs/protocol.md section 5); host tool: tools/launchcore_recover.py.
 *
 * Replaces LaunchCore's bootloader/src/recovery.c.
 */
#include "board_config.h"
#include "board_platform.h"
#include "launchcore/image.h"
#include "launchcore/metadata.h"
#include "launchcore/platform.h"
#include "launchcore/recovery.h"
#include "launchcore/storage.h"
#include "stm32h7xx_hal.h"

#include <stddef.h>
#include <string.h>

#define RECOVERY_MAGIC 0x5052434Cu /* "LCRP" */
#define RECOVERY_VERSION 1u
#define RECOVERY_MAX_CHUNK 256u
#define RECOVERY_BAUD 115200u
#define RECOVERY_ALIGN 16u

enum {
    RECOVERY_OP_INFO = 1u,
    RECOVERY_OP_BEGIN = 2u,
    RECOVERY_OP_DATA = 3u,
    RECOVERY_OP_FINISH = 4u,
    RECOVERY_OP_ABORT = 5u,
    RECOVERY_OP_RESET = 6u,
    RECOVERY_RESPONSE = 0x80u,
};

typedef struct __attribute__((packed)) {
    uint32_t magic;
    uint8_t version;
    uint8_t opcode;
    uint16_t length;
    uint32_t offset;
    uint32_t crc32;
} recovery_frame_t;

static uint32_t expected_offset;
static uint32_t declared_size;
static bool install_active;
static bool uart_ready;
static uint8_t s_payload[RECOVERY_MAX_CHUNK];
static bool s_pending_frame;
static recovery_frame_t s_pending;

static void uart_init(void)
{
    if (uart_ready) return;
    __HAL_RCC_GPIOD_CLK_ENABLE();
    __HAL_RCC_USART2_CLK_ENABLE();
    GPIO_InitTypeDef g = {0};
    g.Pin = GPIO_PIN_5 | GPIO_PIN_6;
    g.Mode = GPIO_MODE_AF_PP;
    g.Pull = GPIO_PULLUP;
    g.Speed = GPIO_SPEED_FREQ_LOW;
    g.Alternate = GPIO_AF7_USART2;
    HAL_GPIO_Init(GPIOD, &g);
    const uint32_t pclk = HAL_RCC_GetPCLK1Freq();
    USART2->CR1 = 0u;
    USART2->BRR = (pclk + RECOVERY_BAUD / 2u) / RECOVERY_BAUD;
    USART2->CR1 = USART_CR1_UE | USART_CR1_TE | USART_CR1_RE;
    uart_ready = true;
}

void board_recovery_uart_deinit(void)
{
    if (!uart_ready) return;
    USART2->CR1 = 0u;
    __HAL_RCC_USART2_FORCE_RESET();
    __HAL_RCC_USART2_RELEASE_RESET();
    __HAL_RCC_USART2_CLK_DISABLE();
    HAL_GPIO_DeInit(GPIOD, GPIO_PIN_5 | GPIO_PIN_6);
    uart_ready = false;
}

static bool uart_read_timeout(uint8_t *out, uint32_t deadline_ms, bool use_deadline)
{
    for (;;) {
        const uint32_t isr = USART2->ISR;
        if ((isr & (USART_ISR_ORE | USART_ISR_FE | USART_ISR_NE)) != 0u)
            USART2->ICR = USART_ICR_ORECF | USART_ICR_FECF | USART_ICR_NECF;
        if ((isr & USART_ISR_RXNE_RXFNE) != 0u) {
            *out = (uint8_t)USART2->RDR;
            return true;
        }
        platform_feed_watchdog();
        if (use_deadline && (int32_t)(HAL_GetTick() - deadline_ms) >= 0) return false;
    }
}

static void uart_write(const void *data, uint32_t length)
{
    const uint8_t *bytes = data;
    while (length-- != 0u) {
        while ((USART2->ISR & USART_ISR_TXE_TXFNF) == 0u) platform_feed_watchdog();
        USART2->TDR = *bytes++;
    }
}

static bool read_exact(void *data, uint32_t length, uint32_t deadline, bool use_deadline)
{
    uint8_t *bytes = data;
    while (length-- != 0u)
        if (!uart_read_timeout(bytes++, deadline, use_deadline)) return false;
    return true;
}

/* Read one CRC-valid frame. Returns false on deadline. */
static bool read_frame(recovery_frame_t *frame, uint32_t deadline, bool use_deadline)
{
    for (;;) {
        uint32_t magic = 0u;
        do {
            uint8_t b;
            if (!uart_read_timeout(&b, deadline, use_deadline)) return false;
            magic = (magic >> 8u) | ((uint32_t)b << 24u);
        } while (magic != RECOVERY_MAGIC);
        frame->magic = magic;
        if (!read_exact(&frame->version, sizeof(*frame) - sizeof(frame->magic), deadline, use_deadline))
            return false;
        if (frame->length > sizeof(s_payload)) continue;
        if (!read_exact(s_payload, frame->length, deadline, use_deadline)) return false;
        uint32_t crc = launchcore_crc32(frame, offsetof(recovery_frame_t, crc32));
        crc = launchcore_crc32_update(crc, s_payload, frame->length);
        if (frame->version == RECOVERY_VERSION && frame->crc32 == crc) return true;
    }
}

bool board_recovery_uart_window(uint32_t window_ms)
{
    uart_init();
    const uint32_t deadline = HAL_GetTick() + window_ms;
    recovery_frame_t frame;
    if (read_frame(&frame, deadline, true) && frame.opcode == RECOVERY_OP_INFO) {
        s_pending = frame;
        s_pending_frame = true;
        return true;
    }
    return false;
}

static void send_response(uint8_t opcode, launchcore_recovery_status_t status)
{
    uint32_t payload[2] = {expected_offset, BOARD_SLOT_A_SIZE};
    recovery_frame_t frame = {
        .magic = RECOVERY_MAGIC,
        .version = RECOVERY_VERSION,
        .opcode = (uint8_t)(opcode | RECOVERY_RESPONSE),
        .length = sizeof(payload),
        .offset = (uint32_t)status,
    };
    frame.crc32 = launchcore_crc32(&frame, offsetof(recovery_frame_t, crc32));
    frame.crc32 = launchcore_crc32_update(frame.crc32, payload, sizeof(payload));
    uart_write(&frame, sizeof(frame));
    uart_write(payload, sizeof(payload));
    while ((USART2->ISR & USART_ISR_TC) == 0u) platform_feed_watchdog();
}

static launchcore_recovery_status_t clear_recovery_request(void)
{
    launchcore_metadata_t metadata;
    (void)launchcore_metadata_read_latest(&metadata);
    if ((metadata.flags & LAUNCHCORE_METADATA_FLAG_RECOVERY_REQUESTED) == 0u)
        return LAUNCHCORE_RECOVERY_OK;
    metadata.flags &= ~LAUNCHCORE_METADATA_FLAG_RECOVERY_REQUESTED;
    return launchcore_metadata_commit(&metadata) == LAUNCHCORE_METADATA_OK
               ? LAUNCHCORE_RECOVERY_OK
               : LAUNCHCORE_RECOVERY_ERR_STORAGE;
}

launchcore_recovery_status_t launchcore_recovery_handle_command(const char *command,
                                                                char *response,
                                                                size_t response_len)
{
    static const char hello[] = "OK LAUNCHCORE H7 USART2";
    if (command == NULL || response == NULL || response_len == 0u)
        return LAUNCHCORE_RECOVERY_ERR_ARG;
    if (strncmp(command, "HELLO", 5u) != 0) return LAUNCHCORE_RECOVERY_ERR_COMMAND;
    size_t count = sizeof(hello);
    if (count > response_len) count = response_len;
    memcpy(response, hello, count);
    response[response_len - 1u] = '\0';
    return LAUNCHCORE_RECOVERY_OK;
}

void launchcore_recovery_run(void)
{
    uart_init();
    for (;;) {
        recovery_frame_t frame;
        if (s_pending_frame) {
            frame = s_pending;
            s_pending_frame = false;
        } else {
            (void)read_frame(&frame, 0u, false);
        }

        launchcore_recovery_status_t status = LAUNCHCORE_RECOVERY_ERR_COMMAND;
        bool reset = false;
        switch (frame.opcode) {
        case RECOVERY_OP_INFO:
            status = frame.length == 0u ? LAUNCHCORE_RECOVERY_OK : LAUNCHCORE_RECOVERY_ERR_ARG;
            break;
        case RECOVERY_OP_BEGIN:
            if (frame.length != 0u) {
                status = LAUNCHCORE_RECOVERY_ERR_ARG;
                break;
            }
            if (install_active) (void)launchcore_recovery_install_abort();
            install_active = false;
            status = launchcore_recovery_install_begin(frame.offset);
            if (status == LAUNCHCORE_RECOVERY_OK) {
                expected_offset = 0u;
                declared_size = frame.offset;
                install_active = true;
            }
            break;
        case RECOVERY_OP_DATA:
            if (!install_active || frame.offset != expected_offset || frame.length == 0u ||
                (frame.offset % RECOVERY_ALIGN) != 0u || frame.offset > declared_size ||
                frame.length > declared_size - frame.offset ||
                (frame.offset + frame.length < declared_size && (frame.length % RECOVERY_ALIGN) != 0u)) {
                status = LAUNCHCORE_RECOVERY_ERR_BAD_STATE;
                break;
            }
            if (frame.offset == 0u && frame.length >= sizeof(launchcore_image_header_t)) {
                const launchcore_image_header_t *h = (const launchcore_image_header_t *)s_payload;
                if (h->slot_base_addr != BOARD_SLOT_A_BASE) {
                    status = LAUNCHCORE_RECOVERY_ERR_ARG; /* slot B image sent to recovery */
                    break;
                }
            }
            status = launchcore_recovery_install_write(s_payload, frame.length);
            if (status == LAUNCHCORE_RECOVERY_OK) expected_offset += frame.length;
            break;
        case RECOVERY_OP_FINISH:
            status = frame.length == 0u ? launchcore_recovery_install_finish()
                                        : LAUNCHCORE_RECOVERY_ERR_ARG;
            if (status == LAUNCHCORE_RECOVERY_OK) {
                install_active = false;
                status = clear_recovery_request();
                reset = status == LAUNCHCORE_RECOVERY_OK;
            }
            break;
        case RECOVERY_OP_ABORT:
            status = frame.length == 0u && install_active ? launchcore_recovery_install_abort()
                                                          : LAUNCHCORE_RECOVERY_ERR_BAD_STATE;
            if (status == LAUNCHCORE_RECOVERY_OK) install_active = false;
            break;
        case RECOVERY_OP_RESET:
            status = frame.length == 0u ? LAUNCHCORE_RECOVERY_OK : LAUNCHCORE_RECOVERY_ERR_ARG;
            reset = status == LAUNCHCORE_RECOVERY_OK;
            break;
        default:
            break;
        }
        send_response(frame.opcode, status);
        if (reset) {
            HAL_Delay(20);
            platform_system_reset();
        }
    }
}
