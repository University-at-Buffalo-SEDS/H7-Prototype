#!/usr/bin/env python3
"""Install the board's hooks into CubeMX USER CODE blocks.

CubeMX preserves USER CODE blocks across regeneration, so this normally only
needs to run once. It is idempotent and safe to re-run after regenerating
(e.g. if a block was renamed by a CubeMX upgrade). `--check` exits non-zero
when any hook is missing; tests/test_regeneration_safety.py uses it.
"""
import pathlib
import re
import sys

ROOT = pathlib.Path(__file__).resolve().parents[1]

# (file, USER CODE block name, body). Bodies replace the block's contents.
HOOKS = [
    ("Core/Src/main.c", "Includes", '#include "h7_app.h"'),
    ("Core/Src/main.c", "2", "  h7_app_early_init();"),
    ("Core/Src/main.c", "Error_Handler_Debug", "  h7_error_handler();"),
    ("Core/Src/app_threadx.c", "Includes", '#include "h7_app.h"'),
    ("Core/Src/app_threadx.c", "App_ThreadX_Init", "  ret = h7_app_threadx_init((TX_BYTE_POOL *)memory_ptr);"),
    ("FileX/App/app_filex.c", "Includes", '#include "capture.h"'),
    ("FileX/App/app_filex.c", "fx_app_thread_entry 0",
     "  /* The board's SD logger owns the card (mount/retry/remount); never returns. */\n"
     "  sd_logger_thread_body();"),
    ("USBX/App/ux_device_cdc_acm.c", "Includes", '#include "usb_link.h"'),
    ("USBX/App/ux_device_cdc_acm.c", "USBD_CDC_ACM_Activate", "  usb_link_on_activate(cdc_acm_instance);"),
    ("USBX/App/ux_device_cdc_acm.c", "USBD_CDC_ACM_Deactivate", "  usb_link_on_deactivate(cdc_acm_instance);"),
    ("USBX/App/ux_device_cdc_acm.c", "USBD_CDC_ACM_ParameterChange",
     "  usb_link_on_line_state_change(cdc_acm_instance);"),
    ("Core/Src/usb_otg.c", "USB_OTG_HS_PCD_Init 2",
     "  /* FIFOs in 32-bit words (4 KiB total): RX, EP0, CDC data IN (EP1), CDC notify IN (EP2). */\n"
     "  HAL_PCDEx_SetRxFiFo(&hpcd_USB_OTG_HS, 0x200);\n"
     "  HAL_PCDEx_SetTxFiFo(&hpcd_USB_OTG_HS, 0, 0x10);\n"
     "  HAL_PCDEx_SetTxFiFo(&hpcd_USB_OTG_HS, 1, 0x80);\n"
     "  HAL_PCDEx_SetTxFiFo(&hpcd_USB_OTG_HS, 2, 0x10);"),
    ("USBX/App/app_usbx_device.c", "app_ux_device_thread_entry 1",
     "  /* Connect to the host once the device stack and CDC class are registered. */\n"
     "  HAL_PCD_Start(&hpcd_USB_OTG_HS);"),
    ("USBX/App/app_usbx_device.c", "Includes", '#include "usb_otg.h"'),
    # ST's SD driver polls card status for up to 10 s with this clock; make the
    # poll yield so a removed card cannot starve lower-priority threads.
    ("FileX/Target/fx_stm32_sd_driver.h", "FX_STM32_SD_CURRENT_TIME_TX",
     "#undef FX_STM32_SD_CURRENT_TIME\n#define FX_STM32_SD_CURRENT_TIME() (tx_thread_sleep(1), tx_time_get())"),
]


def block_re(name):
    esc = re.escape(name)
    return re.compile(r"(/\* USER CODE BEGIN " + esc + r"\s*\*/)(.*?)([ \t]*/\* USER CODE END " + esc + r"\s*\*/)",
                      re.S)


def apply(check_only=False):
    missing = []
    changed = set()
    for rel, name, body in HOOKS:
        path = ROOT / rel
        text = path.read_text()
        m = block_re(name).search(text)
        if not m:
            missing.append(f"{rel}: no USER CODE block '{name}'")
            continue
        if body.strip() in m.group(2):
            continue
        if check_only:
            missing.append(f"{rel}: hook missing in block '{name}'")
            continue
        new = m.group(1) + "\n" + body + "\n" + m.group(3)
        text = text[: m.start()] + new + text[m.end():]
        path.write_text(text)
        changed.add(rel)
    return missing, changed


def main():
    check = "--check" in sys.argv
    missing, changed = apply(check)
    for c in sorted(changed):
        print(f"updated {c}")
    for m in missing:
        print(m, file=sys.stderr)
    return 1 if missing else 0


if __name__ == "__main__":
    sys.exit(main())
