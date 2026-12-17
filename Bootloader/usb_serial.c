#include "usb_serial.h"

#include "usb_otg.h"

#include <string.h>

#define EP_DATA_OUT 0x01u
#define EP_DATA_IN 0x81u
#define EP_NOTIFY 0x82u
#define PACKET 64u

#define LO(x) ((uint8_t)((x) & 0xFFu))
#define HI(x) ((uint8_t)((x) >> 8))

static const uint8_t s_device[18] = {18, 1, 0x00, 0x02, 2, 0, 0, PACKET, LO(USB_SERIAL_VID), HI(USB_SERIAL_VID),
                                     LO(USB_SERIAL_PID), HI(USB_SERIAL_PID), 0x00, 0x01, 1, 2, 0, 1};
#define CONFIG_SIZE 67u
static const uint8_t s_config[CONFIG_SIZE] = {
    9, 2, CONFIG_SIZE, 0, 2, 1, 0, 0x80, 50,      /* two interfaces, 100 mA */
    9, 4, 0, 0, 1, 2, 2, 0, 0,                    /* CDC control, ACM */
    5, 0x24, 0, 0x10, 0x01,                       /* header */
    5, 0x24, 1, 0, 1,                             /* call management: none */
    4, 0x24, 2, 2,                                /* line coding and state */
    5, 0x24, 6, 0, 1,                             /* union of both interfaces */
    7, 5, EP_NOTIFY, 3, 8, 0, 255,
    9, 4, 1, 0, 2, 0x0A, 0, 0, 0,                 /* CDC data */
    7, 5, EP_DATA_OUT, 2, PACKET, 0, 0,
    7, 5, EP_DATA_IN, 2, PACKET, 0, 0,
};
static const char *const s_strings[] = {"SEDS", "H7 Prototype recovery"};

static bool s_started, s_configured, s_tx_busy;
static uint8_t s_ep0[PACKET] __attribute__((aligned(4)));
static uint8_t s_rx[PACKET] __attribute__((aligned(4)));
static uint8_t s_tx[PACKET] __attribute__((aligned(4)));
static uint32_t s_rx_len, s_rx_pos;
static const uint8_t *s_reply; /* what is left of an answer longer than one packet */
static uint32_t s_reply_left;
static uint8_t s_line_coding[7] = {0x00, 0xC2, 0x01, 0x00, 0, 0, 8}; /* 115200 8N1; kept, not used */

static void ep0_next(PCD_HandleTypeDef *h)
{
    const uint32_t n = s_reply_left < PACKET ? s_reply_left : PACKET;
    memcpy(s_ep0, s_reply, n);
    s_reply += n;
    s_reply_left -= n;
    (void)HAL_PCD_EP_Transmit(h, 0x80u, s_ep0, n);
}

static void ep0_reply(PCD_HandleTypeDef *h, const uint8_t *data, uint32_t size, uint32_t wanted)
{
    s_reply = data;
    s_reply_left = size < wanted ? size : wanted;
    ep0_next(h);
}

static void ep0_done(PCD_HandleTypeDef *h)
{
    (void)HAL_PCD_EP_Transmit(h, 0x80u, NULL, 0u);
}

static void receive(PCD_HandleTypeDef *h)
{
    s_rx_len = 0u;
    s_rx_pos = 0u;
    (void)HAL_PCD_EP_Receive(h, EP_DATA_OUT, s_rx, PACKET);
}

void HAL_PCD_ResetCallback(PCD_HandleTypeDef *h)
{
    s_configured = false;
    s_tx_busy = false;
    s_reply_left = 0u;
    s_rx_len = 0u;
    s_rx_pos = 0u;
    (void)HAL_PCD_EP_Open(h, 0x00u, PACKET, EP_TYPE_CTRL);
    (void)HAL_PCD_EP_Open(h, 0x80u, PACKET, EP_TYPE_CTRL);
}

static bool get_descriptor(PCD_HandleTypeDef *h, uint32_t value, uint32_t wanted)
{
    static uint8_t text[PACKET];
    const uint32_t index = value & 0xFFu;
    switch (value >> 8) {
    case 1u: ep0_reply(h, s_device, sizeof(s_device), wanted); return true;
    case 2u: ep0_reply(h, s_config, sizeof(s_config), wanted); return true;
    case 3u: break;
    default: return false;
    }
    if (index > sizeof(s_strings) / sizeof(s_strings[0])) return false;
    uint32_t n = 2u;
    if (index == 0u) {
        text[n++] = 0x09u; /* English */
        text[n++] = 0x04u;
    } else {
        for (const char *c = s_strings[index - 1u]; *c != '\0'; ++c) {
            text[n++] = (uint8_t)*c;
            text[n++] = 0u;
        }
    }
    text[0] = (uint8_t)n;
    text[1] = 3u;
    ep0_reply(h, text, n, wanted);
    return true;
}

void HAL_PCD_SetupStageCallback(PCD_HandleTypeDef *h)
{
    static const uint8_t zero[2] = {0, 0};
    static const uint8_t configured = 1u;
    uint8_t s[8];
    memcpy(s, h->Setup, sizeof(s));
    const uint32_t value = s[2] | ((uint32_t)s[3] << 8), wanted = s[6] | ((uint32_t)s[7] << 8);
    s_reply_left = 0u;
    switch (((uint32_t)s[0] << 8) | s[1]) {
    case 0x8006u: /* GET_DESCRIPTOR */
        if (get_descriptor(h, value, wanted)) return;
        break;
    case 0x8000u: /* GET_STATUS of the device, an interface, an endpoint */
    case 0x8100u:
    case 0x8200u: ep0_reply(h, zero, 2u, wanted); return;
    case 0x8008u: ep0_reply(h, s_configured ? &configured : zero, 1u, wanted); return; /* GET_CONFIGURATION */
    case 0x810Au: ep0_reply(h, zero, 1u, wanted); return;                              /* GET_INTERFACE */
    case 0x0005u: /* SET_ADDRESS */
        (void)HAL_PCD_SetAddress(h, (uint8_t)(value & 0x7Fu));
        ep0_done(h);
        return;
    case 0x0009u: /* SET_CONFIGURATION */
        s_configured = value != 0u;
        s_tx_busy = false;
        if (s_configured) {
            (void)HAL_PCD_EP_Open(h, EP_DATA_IN, PACKET, EP_TYPE_BULK);
            (void)HAL_PCD_EP_Open(h, EP_DATA_OUT, PACKET, EP_TYPE_BULK);
            (void)HAL_PCD_EP_Open(h, EP_NOTIFY, 8u, EP_TYPE_INTR);
            receive(h);
        }
        ep0_done(h);
        return;
    case 0x0201u: /* CLEAR_FEATURE: endpoint halt */
        (void)HAL_PCD_EP_ClrStall(h, s[4]);
        ep0_done(h);
        return;
    case 0x010Bu: /* SET_INTERFACE */
    case 0x2122u: /* SET_CONTROL_LINE_STATE */
    case 0x2123u: /* SEND_BREAK */ ep0_done(h); return;
    case 0x2120u: /* SET_LINE_CODING: seven bytes follow */
        if (wanted != sizeof(s_line_coding)) break;
        (void)HAL_PCD_EP_Receive(h, 0x00u, s_ep0, wanted);
        return;
    case 0xA121u: ep0_reply(h, s_line_coding, sizeof(s_line_coding), wanted); return; /* GET_LINE_CODING */
    default: break;
    }
    (void)HAL_PCD_EP_SetStall(h, 0x80u);
    (void)HAL_PCD_EP_SetStall(h, 0x00u);
}

void HAL_PCD_DataOutStageCallback(PCD_HandleTypeDef *h, uint8_t ep)
{
    if (ep == (EP_DATA_OUT & 0x7Fu)) {
        s_rx_len = HAL_PCD_EP_GetRxCount(h, EP_DATA_OUT);
        s_rx_pos = 0u;
        if (s_rx_len == 0u) receive(h);
    } else if (ep == 0u && ((const uint8_t *)h->Setup)[0] == 0x21u && ((const uint8_t *)h->Setup)[1] == 0x20u) {
        memcpy(s_line_coding, s_ep0, sizeof(s_line_coding));
        ep0_done(h);
    }
}

void HAL_PCD_DataInStageCallback(PCD_HandleTypeDef *h, uint8_t ep)
{
    if (ep == (EP_DATA_IN & 0x7Fu)) {
        s_tx_busy = false;
    } else if (ep == 0u && (((const uint8_t *)h->Setup)[0] & 0x80u) != 0u) {
        if (s_reply_left != 0u) ep0_next(h);
        else (void)HAL_PCD_EP_Receive(h, 0x00u, NULL, 0u); /* the host's empty status packet */
    }
}

bool usb_serial_start(void)
{
    if (s_started) return true;
    s_configured = false;
    s_tx_busy = false;
    s_rx_len = 0u;
    s_rx_pos = 0u;
    hpcd_USB_OTG_HS.State = HAL_PCD_STATE_RESET;
    /* The generated init enables the interrupt; this bootloader has no handler for it. */
    const uint32_t primask = __get_PRIMASK();
    __disable_irq();
    MX_USB_OTG_HS_PCD_Init();
    HAL_NVIC_DisableIRQ(OTG_HS_IRQn);
    HAL_NVIC_ClearPendingIRQ(OTG_HS_IRQn);
    __set_PRIMASK(primask);
    s_started = hpcd_USB_OTG_HS.State == HAL_PCD_STATE_READY && HAL_PCD_Start(&hpcd_USB_OTG_HS) == HAL_OK;
    HAL_NVIC_DisableIRQ(OTG_HS_IRQn);
    return s_started;
}

void usb_serial_stop(void)
{
    if (!s_started) return;
    (void)HAL_PCD_Stop(&hpcd_USB_OTG_HS);
    (void)HAL_PCD_DeInit(&hpcd_USB_OTG_HS);
    s_started = false;
    s_configured = false;
}

static void poll(void)
{
    if (s_started) HAL_PCD_IRQHandler(&hpcd_USB_OTG_HS);
}

bool usb_serial_read(uint8_t *byte)
{
    poll();
    if (!s_configured || s_rx_pos >= s_rx_len) return false;
    *byte = s_rx[s_rx_pos++];
    if (s_rx_pos == s_rx_len) receive(&hpcd_USB_OTG_HS); /* until then the host waits */
    return true;
}

size_t usb_serial_write(const uint8_t *data, size_t len)
{
    poll();
    if (!s_configured || s_tx_busy || len == 0u) return 0u;
    /* Never a full packet: a short one ends the host's transfer at once. */
    if (len > PACKET - 1u) len = PACKET - 1u;
    memcpy(s_tx, data, len);
    s_tx_busy = true;
    (void)HAL_PCD_EP_Transmit(&hpcd_USB_OTG_HS, EP_DATA_IN, s_tx, (uint32_t)len);
    return len;
}

bool usb_serial_idle(void)
{
    poll();
    return !s_configured || !s_tx_busy;
}
