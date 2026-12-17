#pragma once
/* A USB serial port (CDC-ACM) on J12 for the bootloader's recovery link.
 * Polled: no interrupts, the calls below do all the work. */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* pid.codes' range for private testing; tools/flash_usb.py looks for it. Not
 * the application's ID, so h7-ui does not take the bootloader for the board. */
#define USB_SERIAL_VID 0x1209u
#define USB_SERIAL_PID 0x0002u

/* Connects to the host; false if the controller does not start. */
bool usb_serial_start(void);
void usb_serial_stop(void);
/* One received byte, if there is one. */
bool usb_serial_read(uint8_t *byte);
/* Queues the start of data; returns how much, 0 while the last part is on its way. */
size_t usb_serial_write(const uint8_t *data, size_t len);
/* Everything queued has been fetched by the host (or the host is gone). */
bool usb_serial_idle(void);
