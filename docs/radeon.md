# xdrm_radeon — plan

Native driver for the displays of AMD GPUs, no LinuxKPI. First target: Turks
(DCE 5), the Radeon HD 6730M/6770M (1002:6740) in an iMac12,1. Display only:
Mesa has no Vulkan driver for this generation, so the desktop draws in
software on it whatever the kernel driver does.

1. **Readout** (done, run on the iMac 2026-12-15: takeover possible):
   decode what the firmware set up (`drivers/radeon/xr_readout.c`) and decide
   whether it can be kept. `tools/xr_dump` shows it on the machine, read only.
2. **Takeover** (runs on the iMac since 2026-12-16: xdrm_try's full-screen
   flips at 57.9 Hz of 59.8, 5.3 ms to copy a picture at 1.6 GB/s; the desktop
   has not run on it yet): `drivers/radeon/xr_drv.c`. Keeps the firmware's
   mode and picture layout. The display reads video memory only, so there are
   two pictures of ours there, 32 and 64 MB in: what changed is copied into the
   one not shown, then GRPH_PRIMARY_SURFACE_ADDRESS flips to it at vblank. The
   hardware cursor, 64x64. Off, and on a VT switch, the firmware's picture comes
   back for the console. The pixel clock is measured against the system's.
   The module (`xr_freebsd.c`) refuses next to drm-kmod, when the console's
   picture is not the one this card shows, and sleep (S3), which would lose the
   mode. First runs: `hwtest/radeon-prepare.sh`, then as root `radeon.sh attach`,
   then `radeon.sh show`.
3. **Panel** (written against the simulated display; not yet run on the iMac):
   brightness through `/dev/backlight`, and the light off and on for DPMS. It
   comes back on when the console takes the screen, and the firmware's level when
   the driver goes. The registers (0x6588, 0x659c, 0x65a4, 0x65a8) are in no
   list for this generation. They were found by running the link control table
   of the iMac's video BIOS on paper (`tools/xr_rom` saves it: root, once;
   `drivers/radeon/xr_atom.c` finds its way in it): dimming at 200 Hz, as its
   panel table asks for, the level in 1/16 of the period's ticks. Only on a card
   with Apple's 106b:6740 (`hw.xdrm_radeon.backlight` overrides), and only if
   they hold what the video BIOS leaves there; else the log says why not.
   `tools/xr_dump` shows them.
4. **Modesetting**: through the command tables in the card's video BIOS
   (AtomBIOS), as Linux does.

Register offsets follow Linux 6.12 radeon (MIT). The timing registers are not
in its headers; they come from amdgpu's list for DCE 6, which agrees with
radeon's for the display registers both have, and on the iMac they decode to
exactly VESA's reduced-blanking 1920x1080 (total 2080x1111, 138.5 MHz).

The iMac's panel: CRTC 0, DIG 4, link 4, DisplayPort, 2 lanes, 10 bpc; a linear
32-bit picture 64 KB into 512 MB of video memory. Counted against the clock it
runs at 59.82 Hz, 0.2 % under the standard's 59.93; not explained yet.
