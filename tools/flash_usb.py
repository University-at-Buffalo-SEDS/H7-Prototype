#!/usr/bin/env python3
"""LaunchCore's launchcore_flash.py with its recovery link over the board's own
USB-C port (Bootloader/usb_serial.c). ./build.py flash --link usb runs it:

    flash_usb.py <LaunchCore tools directory> <h7-ui, or -> <launchcore_flash.py arguments>

The bootloader is on USB only while it waits in recovery: without a valid
application, or after the application was asked to reboot into it."""

import subprocess
import sys
import time

VID, PID = 0x1209, 0x0002  # Bootloader/usb_serial.h
APP_VID, APP_PID = 0x0483, 0x5740  # the application, ui/src/schema.rs


def find(comports, vid: int, pid: int):
    return next((p.device for p in comports if (p.vid, p.pid) == (vid, pid)), None)


def list_comports():
    from serial.tools import list_ports
    return list_ports.comports()


def wait_for_port(seconds: float, ask_app, log, comports=list_comports, clock=time.monotonic, sleep=time.sleep) -> str:
    """The recovery port. If the application is there instead, ask_app(its port)
    once to reboot into recovery."""
    deadline, asked = clock() + seconds, False
    while True:
        ports = list(comports())
        port = find(ports, VID, PID)
        if port:
            return port
        app = find(ports, APP_VID, APP_PID)
        if app and not asked:
            asked = True
            log(f"the application is running on {app}; asking it to reboot into recovery")
            ask_app(app)
        if clock() > deadline:
            raise TimeoutError(
                "no bootloader on USB. It is there only while it waits in recovery. Connect J12 with a data cable; if "
                "the application hangs, or no bootloader with USB is installed yet, use the ST-Link once: "
                "./build.py flash")
        sleep(0.1)


def install(lf, h7_ui: str) -> None:
    """Make launchcore_flash use the USB link, without any reset over SWD."""
    lcrp = lf.lcrp

    def ask_app(port: str) -> None:
        if h7_ui == "-":
            raise lf.FlashError("the application is running: press Reboot to recovery in h7-ui, then try again")
        if subprocess.run([h7_ui, "recovery", "--port", port]).returncode != 0:
            raise lf.FlashError("the application did not take the command; close h7-ui and try again")

    class UsbFlasher(lf.Flasher):
        def __init__(self, profile, options, **kw):
            kw.setdefault("open_transport", self._open)
            super().__init__(profile, options, **kw)

        def _open(self):
            port = wait_for_port(self.o.wait, ask_app, lambda m: self.log("info", m))
            self.log("info", f"recovery over USB on {port}")
            for _ in range(20):  # a new port can be busy for a moment
                try:
                    return lcrp.open_transport(port, 115200)
                except OSError:
                    time.sleep(0.1)
            return lcrp.open_transport(port, 115200)

        def _session(self, port, need_recovery=True):
            if port is None:
                self.log("run", f"LCRP over USB: wait up to {self.o.wait:g} s for the bootloader")
                return
            lcrp.wait_for_bootloader(port, self.o.wait, log=lambda m: self.log("info", m))
            self.caps = lcrp.caps(port)
            self.log("ok", self.caps.describe() if self.caps else "LCRP revision 1 bootloader (no CAPS)")

    lf.Flasher = UsbFlasher


if __name__ == "__main__":
    sys.path.insert(0, sys.argv[1])
    import launchcore_flash
    install(launchcore_flash, sys.argv[2])
    raise SystemExit(launchcore_flash.main(sys.argv[3:]))
