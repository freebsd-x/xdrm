# xdrm_intel — plan

Native Intel display driver, no LinuxKPI. First target: Kaby Lake-R UHD 620
(8086:5917), one eDP panel. Display only: rendering stays in software
(the compositor's software path) until a 3D driver exists.

1. **Readout** (done, userspace-tested): decode what the firmware set up
   (`drivers/intel/xi_readout.c`), decide whether it can be kept.
   `tools/xi_dump` shows it on real hardware, read only.
2. **Takeover**: keep the firmware's mode; put our own buffers in the GGTT
   and flip with PLANE_SURF; vblank interrupts; hardware cursor. No clock,
   link or panel-power programming. First driver that shows a picture.
3. **Panel**: backlight, panel power sequencing, off and on again (DPMS).
4. **Modesetting**: clocks, DP link training, EDID, watermarks, hotplug,
   external screens over HDMI and DP.

Testing on hardware needs a boot without i915kms; only one driver can own
the GPU. Register offsets and sequences follow Linux 7.4-rc6 i915/display
(MIT).
