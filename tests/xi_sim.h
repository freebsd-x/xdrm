/*
 * A simulated Gen9 display engine, for xdrm_intel's tests.
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The FreeBSD-X Project
 *
 * Registers, GGTT page table, and a screen that scans: what a write armed
 * shows from the next vblank of its own clock on.
 */
#ifndef XI_SIM_H
#define XI_SIM_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SIM_W 640
#define SIM_H 480
#define SIM_FIRMWARE 0xf1f1f1	/* the colour of the firmware's picture */
#define SIM_UNMAPPED 0xbadbad	/* scanned a page with no PTE */

void sim_reset(void);		/* a panel lit by the firmware */
/* ...with a half-size picture scaled up to it, few buffers, low watermark. */
void sim_reset_scaled(void);
void sim_power_loss(void);	/* suspend to RAM: registers lost */
void sim_lose_ggtt(void);	/* and the GGTT's entries */
/* The display core runs: power well 1, DPLL0 locked, the display buffer. */
bool sim_core_on(void);
int sim_cdclk_level(void);	/* the voltage pcode was told; -1 none since reset */
int sim_create(const char **why);	/* xi_create, for xdrm_test_open() */
uint32_t sim_reg(uint32_t reg);
uint64_t sim_pte(uint32_t addr);	/* the GGTT's entry */
void sim_set_reg(uint32_t reg, uint32_t val);
void sim_set_ggtt_size(uint64_t bytes);
/* The panel's light: PWM duty out of SIM_LIGHT_MAX, 0 when dark. */
#define SIM_LIGHT_MAX 7500
unsigned sim_light(void);
/* How the panel answers on the AUX channel. */
enum { SIM_AUX_OK, SIM_AUX_DEAD, SIM_AUX_STUCK, SIM_AUX_DEFERS,
	SIM_AUX_DEAF_EVERY_3RD, SIM_AUX_SHORT, SIM_AUX_NO_EDID };
void sim_set_aux(int mode);
/* Let the driver turn the panel's power off (xi_hw.panel_off). */
void sim_set_panel_off(bool on);
bool sim_panel_has_power(void);
/* How its link comes up again. */
enum { SIM_LINK_OK, SIM_LINK_DEAD, SIM_LINK_NO_SYMBOLS };
void sim_set_link(int mode);
uint8_t *sim_edid(void);	/* 256 bytes, to spoil */
const char *sim_log_line(void);	/* what the driver last said */
/* Monitors: xi_hw.ports (a struct xi_vbt, kept by the caller, until
 * sim_reset); what is in socket 'B', 'C' or 'D': an EDID of so many bytes
 * (on its pin: 5, 4, 6), an odd one, or nothing (NULL). */
void sim_set_ports(const void *vbt);
enum { SIM_MON_OK, SIM_MON_DEAF, SIM_MON_REFUSES_ONCE, SIM_MON_HANGS };
void sim_plug(char ddi, const uint8_t *edid, size_t len, int mode);
unsigned sim_i2c_reads(void);	/* messages asked of monitors */
/* The second screen, pipe B: lit, on which DDI (1 is B; 0: dark), its pixel
 * clock, how many times it was lit; its pixels; colours for a television. */
bool sim_two_lit(void);
unsigned sim_two_port(void);
unsigned sim_two_khz(void);
unsigned sim_two_times(void);
uint32_t sim_two_pixel(uint32_t x, uint32_t y);
bool sim_two_squeezed(void);
void sim_two_dead_pll(bool dead);	/* its clock never locks */
void sim_two_underrun(void);
void sim_set_hw_cursor(bool on);
/* The firmware's memory latencies for the watermarks, us; or no answer. */
void sim_set_latency(const uint8_t us[8]);
void sim_set_pcode(bool answers);
/* The panel's PSR (DPCD 0x070, 0x071); what it was told; PSR exits asked. */
void sim_set_psr(uint8_t version, uint8_t caps);
uint8_t sim_dpcd(uint32_t addr);
unsigned sim_pokes(void);
void sim_ask_psr(bool on);  /* hw.xdrm_intel.psr */
/* The DMC's program file and hw.xdrm_intel.dc; kept until sim_reset. */
void sim_set_dmc(const void *img, size_t len, unsigned dc);
bool sim_pw2_on(void);		/* someone asks for power well 2 */
/* The panel's real speed differs from what the registers say by this. */
void sim_set_drift_ppm(int ppm);
uint32_t sim_pixel(uint32_t x, uint32_t y);	/* on the screen now */
/* The kernel crashes: xi_console_crash with the device's lock held for good
 * (it would hang on taking it). How many times it waited. */
unsigned sim_crash(void);
void sim_underrun(void);		/* the display buffer ran dry */
uint32_t sim_surface(void);	/* GGTT address shown now */
uint64_t sim_last_vblank(void);	/* when it began (the fake clock) */
unsigned sim_console_restores(void);
unsigned sim_writes(void);	/* register and PTE writes so far, but AUX */
unsigned sim_bad_writes(void);	/* to anything the driver must not touch */

#ifdef __cplusplus
}
#endif

#endif
