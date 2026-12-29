# External monitor (xdrm_intel)

Today the driver takes over the one screen the firmware lit, the laptop's
eDP panel on DDI A, pipe A, and refuses to start if more than one screen is
on. This plan adds a monitor on HDMI or DisplayPort, plugged in and out
while running, next to the panel or instead of it (lid closed). Kaby Lake-R
(gen9, Sunrise Point south display), as the rest of the driver.

Reference: Linux's i915 (MIT), display/: intel_bios.c (VBT), intel_hotplug.c,
intel_gmbus.c, intel_hdmi.c, intel_ddi.c (DDI_BUF_TRANS tables, enable
order), intel_dpll_mgr.c (skl_ddi_calculate_wrpll, DPLL1-3), intel_cdclk.c,
skl_watermark.c (DDB split between pipes). Nothing copied: register use
and order, as for the panel.

## What's there already

- The framework: DisplayPort messages, EDID, link training (core/xdrm_dp),
  EDID parsing, atomic modesetting with several CRTCs and connectors.
- The compositor: several monitors at start (DrmDevice probes every
  connector), and a hot-plug path (UdevMonitor → DrmDevice::rescan).
- The driver: one pipe, its planes, watermarks, PSR/DC, suspend; DPLL0 is
  the firmware's and stays.

## What's missing, and the order to do it in

Each step is built and tested in the simulator first (tests/xi_sim.c gets
a second port, pipe, PLL and a monitor), then tried on the laptop.

1. **Which ports there are.** The firmware's VBT (in the ACPI OpRegion)
   lists the laptop's ports: which DDI, HDMI or DP, which DDC pin (HDMI's
   EDID) and AUX channel (DP's), the HDMI level shifter. Read the child
   device entries only. Without a VBT: no external ports (as now).
   Sim: a VBT blob in its OpRegion.
   *Written: `drivers/intel/xi_vbt.c`, tests/xi_vbt_test.cc, and
   `xi_dump --ports` to see a machine's (root, read only). The driver reads
   it as it attaches. The UX331UAL's (2026-12-29): DDI B HDMI on pin 5, C
   HDMI on pin 4, D DisplayPort and HDMI on pin 6 with AUX D.*

2. **Plugged in or not.** South display hot-plug: enable detection for
   DDI B/C/D (PCH_PORT_HOTPLUG / SHOTPLUG_CTL), read the live state
   (SDEISR), and take the interrupt (SDEIIR/SDEIMR through the driver's
   MSI, already there for the GPU). Short pulses on DP are the monitor
   asking for attention (link lost): retrain then. Each change: the
   connector's status, and a hot-plug event to userland (see 9).
   Sim: plug and unplug a monitor; the bits and the interrupt.
   *Written but for the interrupt (`drivers/intel/xi_ports.c`): looked at as
   the driver attaches and whenever `sysctl dev.drmn.0.ports` is read, which
   says what is in each socket. `hw.xdrm_intel.ports=0` leaves it all alone.*

3. **The monitor's EDID.** HDMI: over GMBUS (the south display's I2C
   controller) on the VBT's pin. DP: over AUX with xdrm_dp. Its modes
   to the connector (the framework parses them).
   Sim: GMBUS registers and a monitor's EDID.
   *HDMI's written, and shown by the same sysctl. No connector for programs
   yet: it comes with a picture.*

4. **Power for the port and a second pipe.** The DDI B/C/D IO power wells
   and power well 2 (pipes B and C need it; the panel alone may not) on
   while a monitor is lit; off after. DC states only when no external
   monitor is lit (deep sleep blanks it otherwise).
   Sim: wells as for the panel, and a rule against DC with pipe B on.

5. **Clocks.** A free DPLL (1-3) for the port: DP takes its link rate in
   DPLL_CTRL1; HDMI needs the WRPLL dividers for the pixel clock
   (DPLL_CFGCR1/2, from the clock: the one real calculation in this
   plan, to be tested against i915's results for the common modes).
   DPLL_CTRL2 routes the port to it. CDCLK raised if the new pipe's
   pixel clock needs more (4K at 60 Hz needs 540 MHz or more; the
   step 2 code of suspend already changes CDCLK with pcode).
   Sim: lock times, the routing, the CDCLK rule.
   *HDMI's written: `drivers/intel/xi_pll.c`, tests/xi_pll_test.cc. The
   dividers were compared with i915's for every clock from 25 to 300 MHz,
   kHz by kHz (2026-12-29): the same, but for the last bit of the fraction
   in 1621 of 275001, where ours is the nearer one. Nothing uses it yet.*

6. **The pipe and its planes.** Pipe B (C later): transcoder timings,
   PIPESRC, the primary plane and cursor, as pipe A has; the display
   buffer (DDB) split between the lit pipes and watermarks for both
   (today it is one pipe's: the split is the larger change here).
   Sim: two pipes scanning out, underruns when the DDB overlaps.
   *Written: `drivers/intel/xi_mon.c`, with the sharing in xi_drv.c
   (mon_on, mon_off): the monitor gets the second half of the panel's
   blocks, or the half the firmware left over, and gives them back. One
   monitor at a time, on pipe B.*

7. **Lighting the port.** HDMI: DDI_BUF_TRANS for HDMI (the VBT's level
   or the default), DDI_FUNC_CTL in HDMI mode, the AVI infoframe (so TVs
   take the format). DP: the link trained with xdrm_dp (the port's
   pattern and level callbacks, as eDP's), then the transcoder. The
   order as i915's intel_ddi.c, off in reverse.
   Sim: the order checked (as the panel's is), a picture on the monitor.
   *HDMI's written: `drivers/intel/xi_hdmi.c` (with step 4's power wells and
   step 6's timings), tests/xi_hdmi_test.cc. A black picture; no planes
   yet, and nothing calls it.*

8. **Atomic modesetting for two screens.** A second CRTC and the
   external connector in the driver's state, modes set and cleared in
   one commit, the check refusing what the hardware can't do (two pipes
   on one DPLL at different clocks, too much bandwidth, CDCLK). Takeover
   at start still from the firmware's panel; a monitor lit by the
   firmware too (today: refused) handed over or turned off and set again.
   *Written, but for a monitor lit by the firmware: a second CRTC, and an
   HDMI connector for each socket of the table. A television's own modes
   get 16 to 235 for their colours unless it can be told otherwise.*

9. **Hot-plug events to userland.** The framework sends a hot-plug event
   (devctl) when a connector changes; the compositor's UdevMonitor
   already rescans on it (check what libudev-devd expects to see). The
   compositor puts the new output beside the panel.
   *Written: the sockets are looked at every other second, without an
   interrupt; `cdev=dri/card0` in the notice is what libudev-devd wants.*
10. **Lid closed with a monitor.** The panel off, the monitor on: the
    compositor's lid handling (2c4fea6) turns everything dark today;
    with a monitor lit it should turn only the panel off (DPMS on its
    connector) and move windows over.

11. **Suspend with a monitor.** Steps 1-4 of suspend replay the panel
    only: the monitor is set again after resume (a full modeset from the
    saved state), and its hot-plug state read again (it may have been
    unplugged meanwhile).
   *Written for HDMI.*

## Order of work, and what's usable when

- Steps 1-3: the monitor is seen, its modes listed (nothing lit yet).
- Steps 4-7 for **DisplayPort first**: no PLL calculation (fixed link
  rates), and link training is done already. Usable: a DP monitor
  (or USB-C with DP) mirroring or beside the panel.
- Then HDMI (WRPLL, GMBUS, infoframe).
- Steps 8-9: plug and unplug while running.
- Steps 10-11: lid and suspend with a monitor.

## What's needed from you

- Which ports the laptop has (HDMI, USB-C with DisplayPort, mini-DP) and
  a monitor to plug in. The VBT (as root, once: `xi_dump --ports`)
  tells the rest.
- On each hardware step: plug in, run a test script, send its output,
  as for suspend.

## Risks

- USB-C on this laptop may go through a retimer or a Thunderbolt
  controller that needs its own setup before DP works; the VBT and the
  first plug-in test will tell.
- The DDB split and watermarks for two pipes are where underruns hide:
  the sim checks overlap, the laptop's underrun counter checks the rest.
- 4K needs CDCLK changes while the panel is lit: done by i915 with both
  pipes' needs at once; a mistake there blanks the screen until reboot
  (the hardware script will run it with a fallback).
