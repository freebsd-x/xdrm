# Suspend and resume (xdrm_intel)

Suspend works (step 5: passed on hardware), but only with
hw.xdrm_intel.panel_off=1; without it `xi_suspend` refuses (EOPNOTSUPP)
and the machine can't sleep while the driver is loaded. It began as
follows. The driver only ever took over the picture the
firmware lit; after S3 the display has no power, and on resume the
firmware does not light it again. Resume therefore has to bring the
display up from nothing.

## Approach: replay what the firmware set

The firmware already worked out the panel's clock, link, timings and
power sequencing. At takeover the driver records those registers; on
resume it writes them back in the order Linux's i915 (MIT) brings a
gen9 display up, then trains the link and shows the last frame. Nothing
is computed, so this covers exactly the configuration the firmware lit
(one eDP panel on port A), which is all the driver takes over anyway.

## Suspend

1. No new GPU work; wait for the queue to drain.
2. Deep sleep and PSR off; backlight off, panel off (PPS), link off.
3. Interrupts off; GT parked (as at detach, without freeing anything).

## Resume (gen9, after Linux's skl_display_core_init and modeset)

1. Display core: DC off; PCH reset handshake; power well 1 and misc IO;
   CDCLK (DPLL0, then CDCLK_CTL, with pcode told before and after);
   DBUF power.
2. DMC program again (S3 loses it).
3. Panel power sequencer and backlight PWM registers as recorded.
4. Port A: DDI buffer translations, DPLL_CTRL1/2 for its clock.
5. Transcoder EDP timings, M/N, TRANS_DDI_FUNC_CTL, PIPECONF, PIPESRC,
   panel fitter; planes as last shown.
6. Panel power on, link training (xi_link: pattern 1, then 2/3), then
   transcoder and pipe on; backlight as it was.
7. Watermarks, PSR and deep sleep re-evaluated as after any change.
8. GT: workarounds, golden state, engines, RC6, clock, interrupts, and
   the GGTT entries rewritten; contexts restore from memory.

## Testing

The simulator gets a "power loss": every display and GT register back
to zero (or its reset value), then resume must leave each recorded
register as the firmware had it and the picture showing, in the right
order (the sim refuses e.g. a transcoder before its clock). On hardware:
`zzz` over SSH, wake with the power button, then the same checks as
run.sh desktop.

## Steps

1. Record the firmware's registers at takeover; sim power loss. (Done.)
2. Display core init and uninit: xi_display_suspend/resume (not yet
   called by the OS glue: suspend stays refused until step 4). (Done.)
   CDCLK and DPLL0 go back to the recorded rate; pcode is told before
   (prepare, until ready) and after (the voltage level); WA 1183's
   override is held around the change. The sim refuses each of these
   out of order, and power gate 0's fuses arrive late after power-up.
3. Port, transcoder and pipe from the record; panel on and link training
   from cold. (Done.) Suspend takes the panel down as the dark does (PSR,
   light, planes, link, panel power), then the core. Resume: the core,
   the power wells as they were (the firmware's requests, or the driver's
   for them once deep sleep took them), the recorded registers but those
   the link turns on itself, then the picture as at takeover: the
   client's through show(), or the console's. The DMC gets its program
   again, the panel PSR. Refused (EOPNOTSUPP) if the driver may not
   switch the link or the light (hw.xdrm_intel.panel_off).
   The record also keeps the firmware's power well requests, display
   buffer split, plane and cursor watermarks and pipe IMR (96 entries at
   most). The sim, after a power loss, also forgets the panel's link
   settings and PSR, and now refuses port A on without its power well,
   the backlight PWM on before the panel's power, and timings, levels or
   power timing written while what they belong to runs.
4. Suspend/resume methods wired up; GT resume. (Done.) xi_freebsd.c's
   suspend stops the GPU's work (xi_gem_suspend: the queue run out, then
   gpu->lock held until resume, so no ioctl gets in), then the display;
   if the display refuses, the GPU is resumed and the refusal returned.
   Resume: the display, then the GPU. xi_gt_resume sets the engine up as
   at the start (reset, workarounds, PAT, MOCS, interrupts, sleep and
   clock) and writes its buffers' GGTT entries back, from a list of them;
   the display rewrites its slots' too: after S3 the GGTT may be the
   firmware's again. A GPU that does not wake is lost (no 3D), the
   screen still comes back. The PCI bus restores config space and MSI.
   The firmware's own picture (the console) is mapped by entries the
   firmware wrote: the driver copies them at takeover and writes them
   back on resume too.
5. Hardware: suspend with the console, then with the desktop.
   Console: PASSED 2026-12-13 (hwtest/suspend.sh, the build of 9952d50
   with panel_off=1): 16 s in S3, woken by the power button; the mode,
   both GGTT checksums and the link came back, flips (linear, X, Y)
   right, PSR and DC5 work, no underruns, the Vulkan test passes.
   Different after resume, all as they should be:
   - the link trains at level 0 (the firmware's was level 4): training
     starts at swing 0 / pre-emphasis 0 and goes up only when the panel
     asks, as Linux's does (intel_dp_reset_link_train zeroes train_set);
     this panel was content at 0.
   - DC_STATE_DEBUG (0x45520) 0x3 -> 0, CHICKEN_DCPR_1 (0x46430) bit 30
     (Wa #1183) clear, the DMC's program RAM (0x80000) unreadable: the
     dump ran before a client showed anything, and the DMC program is
     loaded (setting DC_STATE_DEBUG's masks) and DC enabled (setting
     bit 30) only then; core_on forgets the program S3 lost. The next
     client loaded it (the second "DMC program 1.4") and DC5 was
     entered. Bit 31 of CHICKEN_DCPR_1 was the firmware's; Linux sets
     nothing there on gen9 either.
   Again 2026-12-13 20:18 (the same build): passed, 14 s, flips at
   60 Hz. The current build (ca16312, with 6969a81 and 4fcd636): passed
   20:21, 17 s, the same in every check. Next: the desktop (suspend.sh
   load, the desktop, suspend.sh now; then docs/sleep.md).
