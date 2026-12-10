# xdrm_intel — plan

Native Intel display driver, no LinuxKPI. First target: Kaby Lake-R UHD 620
(8086:5917), one eDP panel. Display only: rendering stays in software
(the compositor's software path) until a 3D driver exists.

1. **Readout** (done, userspace-tested): decode what the firmware set up
   (`drivers/intel/xi_readout.c`), decide whether it can be kept.
   `tools/xi_dump` shows it on real hardware, read only.
2. **Takeover** (written, tested on a simulated display engine; not yet on
   hardware): keep the firmware's mode; put our own buffers in the GGTT and
   flip with PLANE_SURF (a small firmware picture scaled up to the panel
   becomes a full-size one); hardware cursor (`hw.xdrm_intel.hw_cursor=0` turns
   it off). No interrupts: the scanline counter keeps the software vblank
   in step. No clock, link or panel-power programming. Screen off means the
   console's picture is back; the panel stays lit. No suspend.
3. **Panel**: backlight, panel power sequencing, off and on again (DPMS).
4. **Modesetting**: clocks, DP link training, EDID, watermarks, hotplug,
   external screens over HDMI and DP.

Testing on hardware needs a boot without i915kms; only one driver can own
the GPU. `hwtest/`: `prepare.sh` builds (no root), `arm.sh` makes the next
boot, and only that one, skip i915kms, `run.sh` then shows colour bars for
10 s and records everything in `~/vm/xdrm/hw/result.txt`. Register offsets and sequences follow Linux 7.4-rc6 i915/display
(MIT).
