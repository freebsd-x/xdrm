/*
 * A simulated DCE 5 display, for xdrm_radeon's tests.
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The FreeBSD-X Project
 *
 * Registers, video memory, and a screen that scans: a new picture address
 * shows from the next vblank on (at once, in one). What the CPU writes to
 * video memory is seen by the display once the driver has flushed it.
 */
#ifndef XR_SIM_H
#define XR_SIM_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define XSIM_W 640
#define XSIM_H 480
#define XSIM_FIRMWARE 0xf1f1f1	/* the colour of the firmware's picture */

void xsim_reset(unsigned crtc);		/* a panel lit by the firmware */
int xsim_create(const char **why);	/* xr_create, for xdrm_test_open() */
void xsim_destroy(void);		/* the simulated memory */
uint32_t xsim_reg(uint32_t reg);
void xsim_set_reg(uint32_t reg, uint32_t val);
void xsim_set_aperture(uint64_t bytes);	/* what the CPU sees of VRAM */
void xsim_set_drift_ppm(int ppm);	/* the screen's clock is off by this */
void xsim_stop(bool on);		/* the screen stops scanning */
void xsim_set_light(bool known);	/* xr_hw's light */
uint32_t xsim_light(void);	/* the level the panel is lit at; 0: dark */
uint32_t xsim_pixel(uint32_t x, uint32_t y);	/* on the screen now */
uint64_t xsim_surface(void);		/* address shown now */
uint64_t xsim_last_vblank(void);	/* when it began (the fake clock) */
unsigned xsim_flips(void);		/* pictures gone over to */
unsigned xsim_console_restores(void);
unsigned xsim_log_lines(void);
unsigned xsim_writes(void);	/* register writes so far */
unsigned xsim_bad_writes(void);	/* to anything the driver must not touch */
unsigned xsim_tears(void);	/* memory changed while being shown */
uint64_t xsim_copied(void);	/* bytes that changed in our pictures */


/*
 * Sleep. The card has a video BIOS, made up: its programs only tell the
 * simulation what they were given, and that does what the real ones would.
 * On a card without power, or out of order, they count as bad writes.
 */
void xsim_power_loss(void);	/* registers and memory gone, panel off */
bool xsim_lit(void);		/* everything from CRTC to panel is on */
unsigned xsim_changed(void);	/* registers not as the firmware had them */
uint32_t xsim_clock(void);	/* pixel clock last asked for, 10 kHz */
struct xsim_panel {
	unsigned swing, preemph;	/* the least it reads its link at */
	unsigned deaf_ms;		/* after it is switched on */
	bool other_mode;		/* it wants the eDP scrambler */
	bool dead;			/* nor any other */
	bool no_symbols;		/* it only ever reads the clock */
	bool no_edid;
};
extern struct xsim_panel xsim_panel;
void xsim_set_bios(bool there);
uint8_t *xsim_bios(size_t *size);	/* to damage it before xsim_create */
void xsim_break_program(unsigned table);	/* it stops at once */
void xsim_bad_memory(bool on);	/* does not keep what it is given */
const char *xsim_last_log(void);
uint32_t xsim_lut(unsigned i);	/* the colour table, as written awake */

#ifdef __cplusplus
}
#endif

#endif
