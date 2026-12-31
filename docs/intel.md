# xdrm_intel — plan

Native Intel display driver, no LinuxKPI. First target: Kaby Lake-R UHD 620
(8086:5917), one eDP panel. Display only: rendering stays in software
(the compositor's software path) until a 3D driver exists.

1. **Readout** (done, userspace-tested): decode what the firmware set up
   (`drivers/intel/xi_readout.c`), decide whether it can be kept.
   `tools/xi_dump` shows it on real hardware, read only.
2. **Takeover** (done, runs on hardware): keep the firmware's mode; put our own buffers in the GGTT and
   flip with PLANE_SURF (a small firmware picture scaled up to the panel
   becomes a full-size one); hardware cursor (`hw.xdrm_intel.hw_cursor=0` turns
   it off). No interrupts: the scanline counter keeps the software vblank
   in step. No clock, link or panel-power programming. No suspend.
3. **Panel** (written, tested on the simulated display; not yet on hardware):
   brightness through `/dev/backlight` (Sunrise Point's PWM only:
   `hw.xdrm_intel.backlight` overrides), the light off and on for DPMS, the
   console's picture while there is no DRM master (a VT switch).
4. **Modesetting**: first the AUX channel (written, tested on the simulated
   panel; not yet on hardware): the panel's EDID and what link it can do,
   logged at attach. Panel power and DP link training (also written, also
   only simulated; off unless `hw.xdrm_intel.panel_off=1`): a dark screen's
   pipe, link and panel power go off, and the firmware's link is trained
   again when it lights. Then clocks, watermarks, hotplug, external screens
   over HDMI and DP.

5. **Power** (watermarks, PSR1 and deep sleep work on hardware): every watermark level worked out from the memory latencies
   the firmware reports (`drivers/intel/xi_wm.c`, Intel's formulas), for the
   plane and the cursor, so that memory may sleep while the screen is lit;
   the firmware's, patched, if it does not answer. PSR1 (on unless
   `hw.xdrm_intel.psr=0`; works on the AUO panel here, desktop included):
   the panel keeps its picture by itself after 6 idle frames; flips, the
   cursor and DIRTYFB wake it through CURSURFLIVE; off for the console and
   in the dark, and while any watermark level is off (workaround 1136).
   `dev.drmn.0.psr` says how it is. Deep sleep (none unless
   `hw.xdrm_intel.dc=5` or `6`: it keeps HDMI sound from working, as power
   well 2 going off loses the HDMI sound chip's setup, which hdaa never
   makes again; DC5 seen on hardware): Intel's DMC program, read by our own
   `drivers/intel/xi_dmc.c` from gpu-firmware-intel-kmod's module through
   firmware(9), is given to the DMC when PSR first goes on; power well 2
   goes off (nothing here needs it) and the DMC may take the display to DC5
   or DC6 while the panel refreshes itself. Off for the console, in the dark
   and around AUX use; the power well requests go back as the firmware left
   them when the driver goes. `dev.drmn.0.dc` says how it is, with the
   DMC's counts. Off, too, while the GPU is awake and for 100 ms after,
   as Linux (its interrupts are otherwise slow, and every batch woke the
   display); the GPU tells the display, which looks again on a worker.

Testing on hardware needs a boot without i915kms; only one driver can own
the GPU. `hwtest/`: `prepare.sh` builds (no root), `arm.sh` makes the next
boot, and only that one, skip i915kms, `run.sh` then shows colour bars for
10 s and records everything in `~/vm/xdrm/hw/result.txt`. Register offsets and sequences follow Linux 7.4-rc6 i915/display
(MIT).

## The text console

The driver makes a picture of its own for the console, the size of the panel,
and vt(4) draws there (`os/freebsd/xdrm_fbcon.c`): sharp where the firmware
had scaled a small picture up. Unloading the driver gives the firmware's
back. On by default since 2026-12-25, after switching windows and a sleep on
the ZenBook. With `hw.xdrm.fbcon=0` (loader.conf) the console keeps drawing
into the picture the firmware left, and the driver puts that one back whenever
no program has the screen.

It is also what lets a crash be read: if the kernel panics while a program
has the screen, the driver puts the console's picture there by writing
registers alone, without locks or waiting (`xi_console_crash`). Only
simulated so far. A dark panel is left dark.

If the driver ever leaves the screen dark: at the start-up menu, Esc, then
`set xdrm_intel.skip=1` and `boot` start once without it.
