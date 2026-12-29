/*
 * xdrm_intel — the clock of an HDMI monitor.
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The FreeBSD-X Project
 *
 * A DPLL has an oscillator (the DCO) that runs near 8.4, 9.0 or 9.6 GHz: up
 * to 1% above one of those, or 6% below. What comes out is the DCO divided
 * by P, Q and K, and has to be five times the pixel clock. The DCO itself is
 * set as a multiple of the 24 MHz reference: a whole part and 15 bits of
 * fraction. So: find the divider that puts the DCO nearest to one of its
 * three speeds. An even divider is preferred (a cleaner clock).
 *
 * Limits, register use and order follow Linux's i915 (MIT).
 */
#include "xi_pll.h"
#include "xi_regs.h"

#define REF_HZ		24000000ull
#define ABOVE_MAX	100	/* of 10000 */
#define BELOW_MAX	600
#define LOCK_US		5000

/* The DCO's speeds, and what DPLL_CFGCR2 calls them. */
static const struct {
	uint64_t hz;
	uint32_t code;
} centres[] = {
	{ 8400000000ull, 3 }, { 9000000000ull, 1 }, { 9600000000ull, 0 },
};

/* K and P as DPLL_CFGCR2 has them; 0 is a code that means nothing. */
static const uint8_t k_of[4] = { 5, 2, 3, 1 };
static const uint8_t p_of[8] = { 1, 2, 3, 0, 7, 0, 0, 0 };

static uint32_t
code_of(const uint8_t *tab, unsigned n, unsigned v)
{
	unsigned i;

	for (i = 0; i < n && tab[i] != v; i++)
		;
	return (i);
}

/*
 * A whole divider as P, Q and K. Q is only there when K is 2; of the even
 * ones, those the hardware is specified for.
 */
static bool
split(unsigned div, unsigned *p, unsigned *q, unsigned *k)
{
	unsigned half = div / 2;

	*q = 1;
	if (div % 2 == 0) {
		if (div < 4 || div > 98)
			return (false);
		if (half == 2 || half == 3 || half == 5) {
			*p = 2;
			*k = half;
			return (true);
		}
		*k = 2;
		*p = half % 2 == 0 ? 2 : half % 3 == 0 ? 3 :
		    half % 7 == 0 ? 7 : 0;
		if (*p == 0)
			return (false);
		*q = half / *p;
		return (true);
	}
	switch (div) {
	case 3: *p = 3; *k = 1; return (true);
	case 7: *p = 7; *k = 1; return (true);
	case 9: *p = 3; *k = 3; return (true);
	case 15: *p = 3; *k = 5; return (true);
	case 21: *p = 7; *k = 3; return (true);
	case 35: *p = 7; *k = 5; return (true);
	}
	return (false);
}

bool
xi_pll_hdmi(unsigned khz, struct xi_pll *out)
{
	uint64_t want = (uint64_t)khz * 1000 * 5, dco, off, best = ~0ull;
	unsigned div, odd, c, p, q, k, bp = 0, bq = 0, bk = 0, bc = 0;
	uint32_t whole, part;

	if (khz < XI_HDMI_MIN_KHZ || khz > XI_HDMI_MAX_KHZ)
		return (false);
	for (odd = 0; odd < 2 && bp == 0; odd++) {
		for (c = 0; c < 3; c++) {
			for (div = 3 + !odd; div <= 98; div += 2) {
				if (!split(div, &p, &q, &k))
					continue;
				dco = want * div;
				off = (dco > centres[c].hz ?
				    dco - centres[c].hz : centres[c].hz - dco) *
				    10000 / centres[c].hz;
				if (off >= (dco >= centres[c].hz ? ABOVE_MAX :
				    BELOW_MAX) || off >= best)
					continue;
				best = off;
				bp = p;
				bq = q;
				bk = k;
				bc = c;
			}
		}
	}
	if (bp == 0)
		return (false);
	dco = want * bp * bq * bk;
	whole = (uint32_t)(dco / REF_HZ);
	part = (uint32_t)(dco % REF_HZ * 0x8000 / REF_HZ);
	out->cfgcr1 = XI_PLL_FREQ_ON | part << 9 | whole;
	out->cfgcr2 = bq << 8 | (bq > 1 ? XI_PLL_Q_ON : 0) |
	    code_of(k_of, 4, bk) << 5 | code_of(p_of, 8, bp) << 2 |
	    centres[bc].code;
	return (true);
}

uint64_t
xi_pll_hz(const struct xi_pll *pll)
{
	uint64_t dco;
	unsigned p = p_of[(pll->cfgcr2 >> 2) & 7];
	unsigned k = k_of[(pll->cfgcr2 >> 5) & 3];
	unsigned q = pll->cfgcr2 & XI_PLL_Q_ON ? (pll->cfgcr2 >> 8) & 0xff : 1;

	if (!(pll->cfgcr1 & XI_PLL_FREQ_ON) || p == 0 || q == 0)
		return (0);
	dco = (pll->cfgcr1 & 0x1ff) * REF_HZ +
	    ((pll->cfgcr1 >> 9) & 0x7fff) * REF_HZ / 0x8000;
	return (dco / (p * q * k * 5));
}

/* ── The hardware ────────────────────────────────────────────────────── */

static inline uint32_t
rd(const struct xi_hw *hw, uint32_t reg)
{

	return (hw->rd(hw->arg, reg));
}

/* Change some bits, and see that they arrived. */
static void
rmw(const struct xi_hw *hw, uint32_t reg, uint32_t clear, uint32_t set)
{

	hw->wr(hw->arg, reg, (rd(hw, reg) & ~clear) | set);
	(void)rd(hw, reg);
}

bool
xi_pll_on(const struct xi_hw *hw, unsigned id, const struct xi_pll *pll)
{
	unsigned us;

	if (id < 1 || id > 3 || rd(hw, XI_DPLL_ENABLE(id)) & XI_ON)
		return (false);
	rmw(hw, XI_DPLL_CTRL1, XI_CTRL1_BITS(id),
	    XI_CTRL1_OVERRIDE(id) | XI_CTRL1_HDMI(id));
	hw->wr(hw->arg, XI_DPLL_CFGCR1(id), pll->cfgcr1);
	hw->wr(hw->arg, XI_DPLL_CFGCR2(id), pll->cfgcr2);
	(void)rd(hw, XI_DPLL_CFGCR2(id));
	rmw(hw, XI_DPLL_ENABLE(id), 0, XI_ON);
	for (us = 0; us <= LOCK_US; us += 50) {
		if (rd(hw, XI_DPLL_STATUS) & XI_DPLL_LOCKED(id))
			return (true);
		hw->delay_us(hw->arg, 50);
	}
	xi_pll_off(hw, id);
	return (false);
}

void
xi_pll_off(const struct xi_hw *hw, unsigned id)
{

	if (id >= 1 && id <= 3)
		rmw(hw, XI_DPLL_ENABLE(id), XI_ON, 0);
}

void
xi_pll_feed(const struct xi_hw *hw, unsigned id, unsigned port)
{

	rmw(hw, XI_DPLL_CTRL2, XI_CTRL2_CLK_OFF(port) | 3u << (port * 3 + 1),
	    id << (port * 3 + 1) | XI_CTRL2_OVERRIDE(port));
}

void
xi_pll_unfeed(const struct xi_hw *hw, unsigned port)
{

	rmw(hw, XI_DPLL_CTRL2, 0, XI_CTRL2_CLK_OFF(port));
}
