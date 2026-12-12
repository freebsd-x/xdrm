/*
 * xdrm_intel — gen9 display watermarks, worked out from memory latencies.
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The FreeBSD-X Project
 *
 * A watermark tells the display how full its buffer must be before it asks
 * memory for more. Each level covers a deeper memory sleep (a longer
 * latency); the display uses the deepest level every plane has on, and
 * memory may only sleep that deeply. The formulas are Intel's, as in the
 * display documentation and Linux's skl_watermark.c; the code is ours.
 * Amounts in 1/65536 where the documentation keeps fractions.
 */

#include "xi_wm.h"
#include "xi_regs.h"

#define FX	65536ull
#define BLOCK	512u		/* bytes of the display buffer per block */
#define MAX_LINES 31u		/* the field's width */

static uint64_t
fx_div_up(uint64_t a, uint64_t b)
{

	return ((a + b - 1) / b);
}

unsigned
xi_wm_adjust_latency(uint16_t lat[XI_WM_NLEVELS])
{
	unsigned l, n;

	/* Level 0 is always there; after any other 0, nothing. */
	for (n = 1; n < XI_WM_NLEVELS && lat[n] != 0; n++)
		;
	for (l = n; l < XI_WM_NLEVELS; l++)
		lat[l] = 0;
	for (l = 1; l < n; l++)
		if (lat[l] < lat[l - 1])
			lat[l] = lat[l - 1];
	/* The firmware leaves out the read itself when level 0 says 0: 2 us. */
	if (lat[0] == 0)
		for (l = 0; l < n; l++)
			lat[l] += 2;
	/* 16 Gb DIMMs need 1 us more; we cannot tell, so always. */
	for (l = 0; l < n; l++)
		lat[l] += 1;
	return (n);
}

unsigned
xi_wm_levels(const struct xi_wm_plane *p, const uint16_t lat[XI_WM_NLEVELS],
    uint32_t ddb, struct xi_wm_level out[XI_WM_NLEVELS])
{
	/* Gen9's memory bandwidth workaround: Y tiles fetched 8 rows at once. */
	const uint32_t y_rows = 8;
	uint64_t bytes = (uint64_t)p->width * p->cpp, per_line, y_min;
	uint64_t line_us, m1, m2, sel;
	uint32_t blocks, lines, prev_blocks = 0, prev_lines = 0;
	unsigned l, on = 0;
	bool fits = true;

	for (l = 0; l < XI_WM_NLEVELS; l++)
		out[l] = (struct xi_wm_level){ false, 0, 0 };
	if (p->htotal == 0 || p->pixel_khz == 0 || p->cpp == 0)
		return (0);
	if (p->y_tiled)
		per_line = fx_div_up(bytes * y_rows, BLOCK) * FX / y_rows;
	else
		per_line = (fx_div_up(bytes, BLOCK) + (p->x_tiled ? 0 : 1)) * FX;
	y_min = y_rows * per_line;
	line_us = fx_div_up((uint64_t)p->htotal * 1000, p->pixel_khz);

	for (l = 0; l < XI_WM_NLEVELS; l++) {
		uint64_t us = lat[l];

		if (us == 0 || (l > 0 && lat[l] == 0))
			break;
		if (p->ipc)
			us += 4;	/* kbl: with IPC on */
		if (p->x_tiled)
			us += 15;	/* gen9: the bandwidth workaround */
		/* Method 1: the bytes read while memory wakes. */
		m1 = us * p->pixel_khz * p->cpp * FX / (1000ull * BLOCK);
		/* Method 2: whole lines, as many as it takes. */
		m2 = fx_div_up(us * p->pixel_khz, (uint64_t)p->htotal * 1000) *
		    per_line;
		if (p->y_tiled)
			sel = m2 > y_min ? m2 : y_min;
		else if (bytes / BLOCK < 1 &&
		    (uint64_t)p->cpp * p->htotal / BLOCK < 1)
			sel = m2;
		else if (us >= line_us)
			sel = m1 < m2 ? m1 : m2;	/* gen9 */
		else
			sel = m1;
		blocks = (uint32_t)fx_div_up(sel, FX) + 1;
		if (l > 0 && blocks < fx_div_up(per_line, FX))
			blocks = (uint32_t)fx_div_up(per_line, FX);
		lines = (uint32_t)fx_div_up(sel, per_line);
		if (l > 0) {
			/* Gen9 workaround 1126: a little more past level 0. */
			if (p->y_tiled) {
				blocks += (uint32_t)fx_div_up(y_min, FX);
				lines += y_rows;
			} else {
				blocks++;
			}
		}
		if (blocks < prev_blocks)
			blocks = prev_blocks;
		if (lines < prev_lines)
			lines = prev_lines;
		prev_blocks = blocks;
		prev_lines = lines;
		if (l == 0)
			lines = 0;	/* gen9 ignores level 0's lines */
		/* It must fit the field, and the buffer with a block to spare. */
		if (lines > MAX_LINES || blocks + 1 > ddb || blocks > 0x3ff)
			fits = false;
		if (!fits)
			break;
		out[l] = (struct xi_wm_level){ true, (uint16_t)blocks,
		    (uint8_t)lines };
		on++;
	}
	return (on);
}

uint32_t
xi_wm_reg(const struct xi_wm_level *l)
{

	if (!l->enable)
		return (0);
	return (XI_WM_ENABLE | XI_WM_LINES(l->lines) | l->blocks);
}
