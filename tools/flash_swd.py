#!/usr/bin/env python3
"""LaunchCore's launchcore_flash.py with its recovery link over SWD
(tools/swd_link.py) in place of a serial port. ./build.py flash runs it:

    flash_swd.py <LaunchCore tools directory> <connect string> <launchcore_flash.py arguments>
"""

import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import swd_link  # noqa: E402


def install(lf, connect: str) -> None:
    """Make launchcore_flash use the SWD link. The probe has one user at a time,
    so the reset before recovery goes through the link, not the programmer."""
    lcrp = lf.lcrp

    class SwdFlasher(lf.Flasher):
        def __init__(self, profile, options, **kw):
            kw.setdefault("open_transport", lambda: swd_link.open_link(connect))
            super().__init__(profile, options, **kw)

        def _session(self, port, need_recovery=True):
            if port is None:
                self.log("run", f"LCRP over SWD (OpenOCD): reset, wait up to {self.o.wait:g} s for the bootloader")
                return
            if self.o.manual_reset:
                super()._session(port, need_recovery)
                return
            self.log("info", "resetting the board; recovery over SWD")
            port.reset()
            lcrp.wait_for_bootloader(port, self.o.wait, log=lambda m: self.log("info", m))
            self.caps = lcrp.caps(port)
            self.log("ok", self.caps.describe() if self.caps else "LCRP revision 1 bootloader (no CAPS)")

    lf.Flasher = SwdFlasher


if __name__ == "__main__":
    sys.path.insert(0, sys.argv[1])
    import launchcore_flash
    install(launchcore_flash, sys.argv[2])
    raise SystemExit(launchcore_flash.main(sys.argv[3:]))
