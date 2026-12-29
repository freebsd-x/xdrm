/*
 * xdrm_intel — the clock of an HDMI monitor.
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The FreeBSD-X Project
 */
#ifndef XI_PLL_H
#define XI_PLL_H

#include "xi_drv.h"

/* What HDMI can ask of gen9, kHz: a pixel a clock, 8 bits a colour. */
#define XI_HDMI_MIN_KHZ	25000
#define XI_HDMI_MAX_KHZ	300000

/* A DPLL's settings (DPLL_CFGCR1 and 2). */
struct xi_pll {
	uint32_t cfgcr1, cfgcr2;
};

/* The settings that make a pixel clock. False: it can't be made. */
bool xi_pll_hdmi(unsigned khz, struct xi_pll *out);
/* The pixel clock that settings make, in Hz; 0 if they are nonsense. */
uint64_t xi_pll_hz(const struct xi_pll *pll);

/*
 * DPLL 1 to 3 (0 is the panel's and the display core's). On: with these
 * settings, for HDMI; false if it was on already or didn't lock in time
 * (then it is off again). Off: no port may be using it.
 */
bool xi_pll_on(const struct xi_hw *hw, unsigned id, const struct xi_pll *pll);
void xi_pll_off(const struct xi_hw *hw, unsigned id);
/* A port (1 is DDI B) takes its clock from this DPLL, or from none. */
void xi_pll_feed(const struct xi_hw *hw, unsigned id, unsigned port);
void xi_pll_unfeed(const struct xi_hw *hw, unsigned port);

#endif
