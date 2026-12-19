/* sd, can, header, uart, usb. */
#include "board.h"

#include "fdcan.h"
#include "sdmmc.h"
#include "usart.h"
#include "usb_otg.h"

#include <string.h>

/* ------------------------------------------------------------------ micro-SD */

#define SD_BLOCKS 8u

static bool sd_ready(void)
{
    const uint32_t t0 = HAL_GetTick();
    while (HAL_SD_GetCardState(&hsd1) != HAL_SD_CARD_TRANSFER)
        if (HAL_GetTick() - t0 > 1000u) return false;
    return true;
}

static bool sd_read(uint8_t *data, uint32_t block, uint32_t count)
{
    return HAL_SD_ReadBlocks(&hsd1, data, block, count, 1000u) == HAL_OK && sd_ready();
}

static bool sd_write(const uint8_t *data, uint32_t block, uint32_t count)
{
    return HAL_SD_WriteBlocks(&hsd1, data, block, count, 1000u) == HAL_OK && sd_ready();
}

static uint32_t s_sd_card_blocks; /* 0 until the sd test found a card */

/* For the storage benchmark: blocks below the sd test's own (the card's last
 * 4 KiB), which the benchmark saves and puts back. */
uint32_t h7_sd_scratch(uint32_t count)
{
    return s_sd_card_blocks > SD_BLOCKS + count ? s_sd_card_blocks - SD_BLOCKS - count : UINT32_MAX;
}

bool h7_sd_read(uint32_t block, uint8_t *data, uint32_t count)
{
    return sd_read(data, block, count);
}

bool h7_sd_write(uint32_t block, const uint8_t *data, uint32_t count)
{
    return sd_write(data, block, count);
}

static const uint32_t s_sd_khz[] = {5000u, 12500u, 25000u, 50000u};
static const uint32_t s_sd_div[] = {20u, 8u, 4u, 2u};
#define SD_STEPS (sizeof(s_sd_khz) / sizeof(s_sd_khz[0]))
#define SD_MAX_KHZ 50000u

typedef struct {
    uint8_t *data, *back;
    uint32_t block;
    bool failed;
} sd_sweep_t;

static spk_step_t sd_step(void *arg, unsigned s)
{
    sd_sweep_t *c = arg;
    const uint32_t khz = s_sd_khz[s];
    spk_doing(SPK_MHZ_FMT ": reading 1 MiB, writing 4 KiB", SPK_MHZ(khz));
    if (khz > 25000u && HAL_SD_ConfigSpeedBusOperation(&hsd1, SDMMC_SPEED_MODE_HIGH) != HAL_OK) {
        spk_warn("this card has no High Speed mode; the bus stays at 25 MHz");
        return SPK_STEP_STOP;
    }
    /* Flow control: an interrupt may hold up this polled transfer. */
    MODIFY_REG(SDMMC1->CLKCR, SDMMC_CLKCR_CLKDIV, s_sd_div[s] | SDMMC_CLKCR_HWFC_EN);
    bool ok = true;
    const uint32_t t0 = HAL_GetTick();
    for (uint32_t i = 0; ok && i < 256u; ++i) {
        ok = sd_read(c->back, i * SD_BLOCKS, SD_BLOCKS);
        spk_alive();
    }
    const uint32_t ms = HAL_GetTick() - t0;
    for (uint32_t i = 0; i < SD_BLOCKS * 512u; ++i) c->data[i] = (uint8_t)~c->data[i]; /* another pattern each time */
    ok = ok && sd_write(c->data, c->block, SD_BLOCKS) && sd_read(c->back, c->block, SD_BLOCKS) &&
         memcmp(c->data, c->back, SD_BLOCKS * 512u) == 0;
    spk_check(ok, SPK_MHZ_FMT ": read 1 MiB at %lu kB/s, write and verify 4 KiB (HAL error 0x%08lX)", SPK_MHZ(khz),
              (unsigned long)(1048576u / (ms + 1u)), (unsigned long)hsd1.ErrorCode);
    c->failed = !ok;
    return ok ? SPK_STEP_PASS : SPK_STEP_FAIL;
}

void test_sd_run(void)
{
    if (HAL_GPIO_ReadPin(SD_CARD_DET_GPIO_Port, SD_CARD_DET_Pin) != GPIO_PIN_RESET) {
        spk_skip("card detect (PG2) is high: no card in J7");
        return;
    }
    spk_check(true, "card detected");
    if (!h7_clock_ok()) {
        spk_check(false, "needs the 25 MHz oscillator (SDMMC clock comes from PLL2)");
        return;
    }
    spk_doing("initialising the card");
    MX_SDMMC1_SD_Init();
    HAL_SD_CardInfoTypeDef info = {0};
    if (!spk_check(h7_mx_ok() && sd_ready() && HAL_SD_GetCardInfo(&hsd1, &info) == HAL_OK,
                   "card initialises on the 4-bit bus (HAL error 0x%08lX)", (unsigned long)hsd1.ErrorCode))
        return;
    spk_info("%lu MiB", (unsigned long)(info.LogBlockNbr / 2048u));
    s_sd_card_blocks = info.LogBlockNbr;
    const uint32_t block = info.LogBlockNbr - SD_BLOCKS; /* the last 4 KiB, put back afterwards */

    static uint8_t saved[SD_BLOCKS * 512u] __attribute__((aligned(32)));
    static uint8_t data[SD_BLOCKS * 512u] __attribute__((aligned(32)));
    static uint8_t back[SD_BLOCKS * 512u] __attribute__((aligned(32)));
    if (!spk_check(sd_read(saved, block, SD_BLOCKS), "save the last 4 KiB")) return;
    for (uint32_t i = 0; i < sizeof(data); i += 4u) {
        const uint32_t v = spk_pattern(i);
        memcpy(&data[i], &v, 4u);
    }
    /* SDMMC clock = PLL2R (200 MHz) / (2 x div). 50 MHz (High Speed) is the most
     * without 1.8 V signalling, which this board does not have. */
    sd_sweep_t ctx = {.data = data, .back = back, .block = block, .failed = false};
    const spk_sweep_t sweep = {.what = "SD bus", .rates = s_sd_khz, .count = SD_STEPS, .max_rate = SD_MAX_KHZ,
                               .must_pass = SD_STEPS, .khz = true, .step = sd_step, .ctx = &ctx};
    (void)spk_sweep(&sweep);
    if (ctx.failed) MODIFY_REG(SDMMC1->CLKCR, SDMMC_CLKCR_CLKDIV, s_sd_div[0]);
    spk_doing("putting the original data back");
    const bool restored = sd_write(saved, block, SD_BLOCKS) && sd_read(back, block, SD_BLOCKS);
    spk_check(restored && memcmp(saved, back, sizeof(saved)) == 0, "put the original data back");
}

/* ------------------------------------------------------------------ CAN */

/* Data phase rates from the 25 MHz FDCAN clock. 5 Mbit/s is the most the
 * transceiver (U10, TCAN332G) supports; the arbitration phase stays at 1 Mbit/s. */
static const struct {
    uint32_t kbit, prescaler, seg1, seg2;
} s_can_steps[] = {{500u, 2u, 19u, 5u}, {1000u, 1u, 19u, 5u}, {2500u, 1u, 7u, 2u}, {5000u, 1u, 3u, 1u}};
#define CAN_STEPS (sizeof(s_can_steps) / sizeof(s_can_steps[0]))
#define CAN_MAX_KBIT 5000u /* TCAN332G */

static bool can_start(uint32_t mode, unsigned step)
{
    if (hfdcan1.State == HAL_FDCAN_STATE_BUSY) (void)HAL_FDCAN_Stop(&hfdcan1);
    hfdcan1.Init.Mode = mode;
    hfdcan1.Init.AutoRetransmission = DISABLE;
    hfdcan1.Init.FrameFormat = FDCAN_FRAME_FD_BRS;
    hfdcan1.Init.DataPrescaler = s_can_steps[step].prescaler;
    hfdcan1.Init.DataTimeSeg1 = s_can_steps[step].seg1;
    hfdcan1.Init.DataTimeSeg2 = s_can_steps[step].seg2;
    hfdcan1.Init.DataSyncJumpWidth = hfdcan1.Init.DataTimeSeg2;
    /* Above 1 Mbit/s a bit comes back through the transceiver after its sample
     * point: compare it later, by the measured delay. */
    const bool late = s_can_steps[step].kbit > 1000u;
    return HAL_FDCAN_Init(&hfdcan1) == HAL_OK &&
           (!late || (HAL_FDCAN_ConfigTxDelayCompensation(&hfdcan1, s_can_steps[step].seg1 + 1u, 0u) == HAL_OK &&
                      HAL_FDCAN_EnableTxDelayCompensation(&hfdcan1) == HAL_OK)) &&
           HAL_FDCAN_ConfigGlobalFilter(&hfdcan1, FDCAN_ACCEPT_IN_RX_FIFO0, FDCAN_ACCEPT_IN_RX_FIFO0, FDCAN_REJECT_REMOTE,
                                        FDCAN_REJECT_REMOTE) == HAL_OK &&
           HAL_FDCAN_Start(&hfdcan1) == HAL_OK;
}

static bool can_send(uint8_t data[64], bool fast)
{
    FDCAN_TxHeaderTypeDef h = {0};
    h.Identifier = 0x7F0u; /* lowest practical priority on a shared bus */
    h.IdType = FDCAN_STANDARD_ID;
    h.TxFrameType = FDCAN_DATA_FRAME;
    h.DataLength = FDCAN_DLC_BYTES_64;
    h.ErrorStateIndicator = FDCAN_ESI_ACTIVE;
    h.BitRateSwitch = fast ? FDCAN_BRS_ON : FDCAN_BRS_OFF;
    h.FDFormat = FDCAN_FD_CAN;
    h.TxEventFifoControl = FDCAN_NO_TX_EVENTS;
    return HAL_FDCAN_AddMessageToTxFifoQ(&hfdcan1, &h, data) == HAL_OK;
}

/* One frame through the transceiver, all at 1 Mbit/s as the boards use it, or
 * with a faster data phase. */
static bool can_on_bus(uint8_t tx[64], unsigned step, bool fast, bool *acked)
{
    const unsigned long kbit = fast ? s_can_steps[step].kbit : 1000u;
    spk_doing("%lu kbit/s: 64-byte frame on the bus", kbit);
    FDCAN_ProtocolStatusTypeDef ps = {0};
    bool ok = can_start(FDCAN_MODE_NORMAL, step);
    HAL_Delay(2u);
    (void)HAL_FDCAN_GetProtocolStatus(&hfdcan1, &ps); /* clears the last error */
    ok = ok && can_send(tx, fast);
    HAL_Delay(10u);
    ok = ok && HAL_FDCAN_GetProtocolStatus(&hfdcan1, &ps) == HAL_OK;
    *acked = (FDCAN1->TXBTO & 1u) != 0u;
    /* After a fast data phase the controller reports the missing acknowledge in
     * the data phase's error code. */
    const uint32_t codes[2] = {ps.LastErrorCode, ps.DataLastErrorCode};
    bool no_ack = false;
    for (unsigned i = 0; i < 2u; ++i) {
        no_ack = no_ack || codes[i] == FDCAN_PROTOCOL_ERROR_ACK;
        ok = ok && (codes[i] == FDCAN_PROTOCOL_ERROR_ACK || codes[i] == FDCAN_PROTOCOL_ERROR_NONE ||
                    codes[i] == FDCAN_PROTOCOL_ERROR_NO_CHANGE);
    }
    ok = ok && (*acked || no_ack);
    return spk_check(ok, "%s at %lu kbit/s on the bus: %s (error codes %lu, %lu)", fast ? "data phase" : "whole frame", kbit,
                     !ok ? "corrupted" : *acked ? "acknowledged by another node" : "correct, nobody there to acknowledge",
                     (unsigned long)ps.LastErrorCode, (unsigned long)ps.DataLastErrorCode);
}

typedef struct {
    uint8_t *tx;
} can_frame_t;

static spk_step_t can_fast_step(void *arg, unsigned s)
{
    bool acked = false;
    return can_on_bus(((can_frame_t *)arg)->tx, s, true, &acked) ? SPK_STEP_PASS : SPK_STEP_FAIL;
}

static void can_tx(bool high)
{
    HAL_GPIO_WritePin(FDCAN1_TX_GPIO_Port, FDCAN1_TX_Pin, high ? GPIO_PIN_SET : GPIO_PIN_RESET);
}

static bool can_rx(void)
{
    return HAL_GPIO_ReadPin(FDCAN1_RX_GPIO_Port, FDCAN1_RX_Pin) == GPIO_PIN_SET;
}

void test_can_run(void)
{
    /* The transceiver (U10, TCAN332G) returns what it drives onto the bus, so
     * RXD must follow TXD. Short pulses: it times out a long dominant level. */
    GPIO_InitTypeDef g = {0};
    HAL_GPIO_WritePin(FDCAN1_TX_GPIO_Port, FDCAN1_TX_Pin, GPIO_PIN_SET);
    g.Pin = FDCAN1_TX_Pin;
    g.Mode = GPIO_MODE_OUTPUT_PP;
    g.Speed = GPIO_SPEED_FREQ_LOW;
    HAL_GPIO_Init(FDCAN1_TX_GPIO_Port, &g);
    g.Pin = FDCAN1_RX_Pin;
    g.Mode = GPIO_MODE_INPUT;
    HAL_GPIO_Init(FDCAN1_RX_GPIO_Port, &g);
    HAL_Delay(1u);
    static const spk_echo_t echo = {.drive = can_tx, .sense = can_rx, .pulses = 20u, .low_us = 5u, .gap_us = 100u};
    const spk_echo_result_t e = spk_echo(&echo);
    const unsigned recessive = e.recessive_ok, dominant = e.dominant_ok;
    spk_check(recessive == 20u, "bus idles recessive (%u/20; stuck low = shorted bus or no transceiver power)", recessive);
    spk_check(dominant == 20u, "transceiver U10 echoes dominant bits (%u/20)", dominant);

    if (!h7_clock_ok()) {
        spk_check(false, "needs the 25 MHz oscillator (FDCAN clock)");
        return;
    }
    uint8_t tx[64], rx[64] = {0};
    for (unsigned i = 0; i < 64u; ++i) tx[i] = (uint8_t)(i * 37u + 5u);
    MX_FDCAN1_Init();
    bool ok = h7_mx_ok() && can_start(FDCAN_MODE_INTERNAL_LOOPBACK, CAN_STEPS - 1u) && can_send(tx, true);
    const uint32_t t0 = HAL_GetTick();
    while (ok && HAL_FDCAN_GetRxFifoFillLevel(&hfdcan1, FDCAN_RX_FIFO0) == 0u)
        if (HAL_GetTick() - t0 > 50u) ok = false;
    FDCAN_RxHeaderTypeDef h;
    ok = ok && HAL_FDCAN_GetRxMessage(&hfdcan1, FDCAN_RX_FIFO0, &h, rx) == HAL_OK && memcmp(tx, rx, sizeof(tx)) == 0;
    spk_check(ok, "controller loopback, 64-byte CAN FD frame at 5 Mbit/s");

    /* On the real bus. Alone, the only possible error is a missing acknowledge;
     * anything else means our own bits did not come back. */
    bool acked = false;
    if (can_on_bus(tx, 1u, false, &acked) && acked) {
        spk_warn("other nodes are on the bus: the faster data rates are not tried, they would disturb them");
    } else {
        uint32_t kbit[CAN_STEPS];
        for (unsigned s = 0; s < CAN_STEPS; ++s) kbit[s] = s_can_steps[s].kbit;
        can_frame_t frame = {.tx = tx};
        const spk_sweep_t sweep = {.what = "CAN data phase", .rates = kbit, .count = CAN_STEPS, .max_rate = CAN_MAX_KBIT,
                                   .must_pass = CAN_STEPS, .khz = false, .step = can_fast_step, .ctx = &frame};
        (void)spk_sweep(&sweep);
    }
    (void)HAL_FDCAN_Stop(&hfdcan1);
    (void)HAL_FDCAN_DeInit(&hfdcan1);
}

/* ------------------------------------------------------------------ P3 header */

/* The 25 pins of P3 that nothing else on the board uses (as in H7-Prototype's
 * HwTest). Label: header position and pin name. */
#define HP(port, bit, pos) {(void *)GPIO##port, bit, "P3-" #pos " (P" #port #bit ")"}
static const spk_pin_t s_header[] = {
    HP(E, 13, 1),  HP(E, 15, 2),  HP(E, 12, 3),  HP(H, 8, 4),   HP(B, 10, 5),  HP(H, 11, 6),  HP(E, 14, 9),
    HP(D, 10, 10), HP(D, 9, 11),  HP(D, 11, 12), HP(D, 12, 13), HP(G, 3, 14),  HP(D, 14, 17), HP(G, 8, 18),
    HP(G, 7, 19),  HP(G, 4, 20),  HP(G, 5, 21),  HP(G, 6, 22),  HP(C, 6, 25),  HP(C, 7, 26),  HP(A, 9, 27),
    HP(H, 15, 28), HP(A, 10, 29), HP(H, 13, 30), HP(A, 8, 33),
};
#define HEADER_PINS (sizeof(s_header) / sizeof(s_header[0]))

static void header_mode(const spk_pin_t *pin, spk_pin_mode_t mode)
{
    GPIO_TypeDef *const port = pin->port;
    GPIO_InitTypeDef g = {0};
    g.Pin = 1u << pin->bit;
    g.Speed = GPIO_SPEED_FREQ_LOW;
    switch (mode) {
    case SPK_PIN_PULL_UP: g.Mode = GPIO_MODE_INPUT; g.Pull = GPIO_PULLUP; break;
    case SPK_PIN_PULL_DOWN: g.Mode = GPIO_MODE_INPUT; g.Pull = GPIO_PULLDOWN; break;
    case SPK_PIN_OPEN_DRAIN_LOW:
        port->BSRR = 1u << (pin->bit + 16u);
        g.Mode = GPIO_MODE_OUTPUT_OD;
        g.Pull = GPIO_PULLUP;
        break;
    default: g.Mode = GPIO_MODE_ANALOG; g.Pull = GPIO_NOPULL; break;
    }
    HAL_GPIO_Init(port, &g);
}

static bool header_high(const spk_pin_t *pin)
{
    return (((GPIO_TypeDef *)pin->port)->IDR & (1u << pin->bit)) != 0u;
}

void test_header_run(void)
{
    static const spk_pin_ops_t ops = {.mode = header_mode, .high = header_high};
    spk_info("nothing may be plugged into P3; pins are only pulled weakly or driven low");
    (void)spk_pins_shorts(&ops, s_header, HEADER_PINS);
    spk_info("an open solder joint cannot be seen this way; probe a pin with a meter if in doubt");
}

/* ------------------------------------------------------------------ UART4 */

/* The last one is the most the UART can do: its 130 MHz clock / 8. */
static const uint32_t s_bauds[] = {115200u, 460800u, 921600u, 2000000u, 4000000u, 8000000u, 12500000u, 16250000u};
#define UART_MAX_BAUD 16250000u

static bool uart_setup(uint32_t baud)
{
    huart4.Init.BaudRate = baud;
    huart4.Init.OverSampling = baud > 2000000u ? UART_OVERSAMPLING_8 : UART_OVERSAMPLING_16;
    return HAL_UART_Init(&huart4) == HAL_OK && HAL_UARTEx_EnableFifoMode(&huart4) == HAL_OK;
}

static void uart_flush(void)
{
    uint8_t flush;
    while (HAL_UART_Receive(&huart4, &flush, 1u, 2u) == HAL_OK) {
    }
}

static void uart_transfer8(const uint8_t out[8], uint8_t in[8])
{
    (void)HAL_UART_Transmit(&huart4, out, 8u, 10u);
    (void)HAL_UART_Receive(&huart4, in, 8u, 10u);
}

void test_uart_run(void)
{
    spk_info("put a jumper across J10 pins 1 and 2 (UART4 RX and TX)");
    MX_UART4_Init();
    if (!spk_check(h7_mx_ok(), "UART4 initialises")) return;
    GPIO_InitTypeDef pins = {.Pin = UART4_TX_Pin, .Mode = GPIO_MODE_AF_PP, .Speed = GPIO_SPEED_FREQ_VERY_HIGH,
                             .Alternate = GPIO_AF8_UART4};
    HAL_GPIO_Init(UART4_TX_GPIO_Port, &pins);
    static const spk_uart_loop_t loop = {.name = "UART4", .bauds = s_bauds, .count = sizeof(s_bauds) / sizeof(s_bauds[0]),
                                         .max_baud = UART_MAX_BAUD, .setup = uart_setup, .flush = uart_flush,
                                         .transfer8 = uart_transfer8};
    (void)spk_uart_loop(&loop);
    (void)HAL_UART_DeInit(&huart4);
}

/* ------------------------------------------------------------------ USB */

/* Just enough of a device to enumerate: no class, no endpoints but 0.
 * 1209:0001 is pid.codes' ID for private testing. */
static const uint8_t s_dev_desc[18] = {18, 1, 0x00, 0x02, 0xFF, 0, 0, 64, 0x09, 0x12, 0x01, 0x00, 0x00, 0x01, 1, 2, 0, 1};
static const uint8_t s_cfg_desc[18] = {9, 2, 18, 0, 1, 1, 0, 0x80, 50, 9, 4, 0, 0, 0, 0xFF, 0, 0, 0};
static const uint8_t s_str0[4] = {4, 3, 0x09, 0x04};
static const uint8_t s_str1[10] = {10, 3, 'S', 0, 'E', 0, 'D', 0, 'S', 0};
static const uint8_t s_str2[34] = {34, 3,
    'H', 0, '7', 0, ' ', 0, 'h', 0, 'a', 0, 'r', 0, 'd', 0, 'w', 0,
    'a', 0, 'r', 0, 'e', 0, ' ', 0, 't', 0, 'e', 0, 's', 0, 't', 0};
static uint8_t s_ep0_tx[64] __attribute__((aligned(4)));
static volatile uint32_t s_usb_resets, s_usb_setups, s_usb_address;
static volatile bool s_usb_described, s_usb_configured;

void OTG_HS_IRQHandler(void)
{
    HAL_PCD_IRQHandler(&hpcd_USB_OTG_HS);
}

void HAL_PCD_ResetCallback(PCD_HandleTypeDef *h)
{
    s_usb_resets++;
    s_usb_address = 0u;
    (void)HAL_PCD_EP_Open(h, 0x00u, 64u, EP_TYPE_CTRL);
    (void)HAL_PCD_EP_Open(h, 0x80u, 64u, EP_TYPE_CTRL);
}

static void ep0_reply(PCD_HandleTypeDef *h, const uint8_t *data, uint32_t size, uint32_t wanted)
{
    const uint32_t n = size < wanted ? size : wanted;
    memcpy(s_ep0_tx, data, n);
    (void)HAL_PCD_EP_Transmit(h, 0x80u, s_ep0_tx, n);
}

void HAL_PCD_SetupStageCallback(PCD_HandleTypeDef *h)
{
    static const uint8_t zero[2] = {0, 0};
    const uint8_t *const s = (const uint8_t *)h->Setup;
    const uint32_t request = ((uint32_t)s[0] << 8) | s[1];
    const uint32_t value = (uint32_t)s[2] | ((uint32_t)s[3] << 8);
    const uint32_t length = (uint32_t)s[6] | ((uint32_t)s[7] << 8);
    s_usb_setups++;
    switch (request) {
    case 0x8006u: /* GET_DESCRIPTOR */
        if (value == 0x0100u) {
            if (s_usb_address != 0u) s_usb_described = true; /* read at its own address: both directions work */
            ep0_reply(h, s_dev_desc, sizeof(s_dev_desc), length);
            return;
        }
        if (value == 0x0200u) { ep0_reply(h, s_cfg_desc, sizeof(s_cfg_desc), length); return; }
        if (value == 0x0300u) { ep0_reply(h, s_str0, sizeof(s_str0), length); return; }
        if (value == 0x0301u) { ep0_reply(h, s_str1, sizeof(s_str1), length); return; }
        if (value == 0x0302u) { ep0_reply(h, s_str2, sizeof(s_str2), length); return; }
        break;
    case 0x8000u: /* GET_STATUS (device) */
    case 0x8100u: ep0_reply(h, zero, 2u, length); return;
    case 0x0005u: /* SET_ADDRESS */
        s_usb_address = value & 0x7Fu;
        (void)HAL_PCD_SetAddress(h, (uint8_t)s_usb_address);
        (void)HAL_PCD_EP_Transmit(h, 0x80u, NULL, 0u);
        return;
    case 0x0009u: /* SET_CONFIGURATION */
        s_usb_configured = value != 0u;
        (void)HAL_PCD_EP_Transmit(h, 0x80u, NULL, 0u);
        return;
    default: break;
    }
    (void)HAL_PCD_EP_SetStall(h, 0x80u);
    (void)HAL_PCD_EP_SetStall(h, 0x00u);
}

void HAL_PCD_DataInStageCallback(PCD_HandleTypeDef *h, uint8_t epnum)
{
    /* After an IN data stage, accept the host's empty status packet. */
    if (epnum == 0u && (((const uint8_t *)h->Setup)[0] & 0x80u) != 0u) (void)HAL_PCD_EP_Receive(h, 0x00u, NULL, 0u);
}

/* With USB off: level of D- (PA11) and D+ (PA12) against a weak pull. A host
 * holds both low with 15 k, which beats the MCU's ~40 k pull-up. */
static void usb_lines(uint32_t pull, bool *dm, bool *dp)
{
    GPIO_InitTypeDef g = {.Pin = GPIO_PIN_11 | GPIO_PIN_12, .Mode = GPIO_MODE_INPUT, .Pull = pull};
    HAL_GPIO_Init(GPIOA, &g);
    HAL_Delay(2u);
    *dm = HAL_GPIO_ReadPin(GPIOA, GPIO_PIN_11) == GPIO_PIN_SET;
    *dp = HAL_GPIO_ReadPin(GPIOA, GPIO_PIN_12) == GPIO_PIN_SET;
}

static void usb_check_lines(void)
{
    bool dm_up, dp_up, dm_down, dp_down;
    usb_lines(GPIO_PULLUP, &dm_up, &dp_up);
    usb_lines(GPIO_PULLDOWN, &dm_down, &dp_down);
    HAL_GPIO_DeInit(GPIOA, GPIO_PIN_11 | GPIO_PIN_12); /* analog: the USB PHY's */
    spk_info("before USB starts, pulled up: D- %u, D+ %u; pulled down: D- %u, D+ %u", dm_up, dp_up, dm_down, dp_down);
    if (dm_down || dp_down) spk_info("something holds %s high", dm_down && dp_down ? "D- and D+" : dm_down ? "D-" : "D+");
    if (dm_up && dp_up) spk_info("no computer felt on D- or D+: cable, port, or the connection up to J12");
    else if (dm_up != dp_up) spk_info("only one line reaches something: suspect %s open", dm_up ? "D- (PA11)" : "D+ (PA12)");
    else spk_info("both held low, as by a computer (or a short to GND)");
}

void test_usb_run(void)
{
    if (!h7_clock_ok()) {
        spk_check(false, "needs the 25 MHz oscillator (USB clock)");
        return;
    }
    spk_info("connect J12 to a computer with a data cable");
    usb_check_lines();
    MX_USB_OTG_HS_PCD_Init();
    if (!spk_check(h7_mx_ok() && HAL_PCD_Start(&hpcd_USB_OTG_HS) == HAL_OK, "USB controller starts")) return;
    spk_doing("waiting up to 20 s for the computer");
    const uint32_t t0 = HAL_GetTick();
    while (!s_usb_configured && HAL_GetTick() - t0 < 20000u) {
        if (s_usb_described && HAL_GetTick() - t0 > 5000u) break; /* some hosts never configure an unknown device */
        spk_alive();
    }
    spk_info("controller: GOTGCTL 0x%08lX, GCCFG 0x%08lX, DCTL 0x%08lX, DSTS 0x%08lX, PWR_CR3 0x%08lX",
             (unsigned long)USB_OTG_HS->GOTGCTL, (unsigned long)USB_OTG_HS->GCCFG,
             (unsigned long)((USB_OTG_DeviceTypeDef *)(USB_OTG_HS_PERIPH_BASE + USB_OTG_DEVICE_BASE))->DCTL,
             (unsigned long)((USB_OTG_DeviceTypeDef *)(USB_OTG_HS_PERIPH_BASE + USB_OTG_DEVICE_BASE))->DSTS,
             (unsigned long)PWR->CR3);
    spk_check(s_usb_resets != 0u, "host seen (%lu bus resets; none = no cable, charge-only cable or D+/D- open)",
              (unsigned long)s_usb_resets);
    spk_check(s_usb_setups != 0u, "requests received (%lu)", (unsigned long)s_usb_setups);
    spk_check(s_usb_address != 0u && s_usb_described, "enumerated at address %lu%s", (unsigned long)s_usb_address,
              s_usb_configured ? ", configured" : "");
    spk_info("the host lists it as 'H7 hardware test' (1209:0001). Flip the plug and press r to test the other side");
    (void)HAL_PCD_Stop(&hpcd_USB_OTG_HS);
    (void)HAL_PCD_DeInit(&hpcd_USB_OTG_HS);
}
