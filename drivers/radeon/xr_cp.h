/*
 * xdrm_radeon — a first try of the card's 3D engine: its command processor,
 * and a rectangle and a triangle drawn with it.
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The FreeBSD-X Project
 */
#ifndef XR_CP_H
#define XR_CP_H

#include "xr_engine.h"

#ifdef __cplusplus
extern "C" {
#endif

/* The command processor's two programs, as AMD's files have them (words with
 * the high byte first): radeon/TURKS_pfp.bin and radeon/TURKS_me.bin. */
#define XR_CP_PFP_BYTES		(1120u * 4)
#define XR_CP_ME_BYTES		(1376u * 4)

struct xr_cp_fw {
	const uint8_t *pfp, *me;
	size_t pfp_size, me_size;
};

enum xr_cp_step {
	XR_CP_CHECKS,		/* nothing written yet */
	XR_CP_LOAD,		/* its programs */
	XR_CP_START,		/* it takes the command that starts it */
	XR_CP_WORD,		/* it writes a register it was told to */
	XR_CP_STATE,		/* it takes what a drawing begins with, and rests */
	XR_CP_RECT,		/* a rectangle of a texture, drawn where told */
	XR_CP_TRIANGLE,		/* a triangle of it */
	XR_CP_DONE
};

/* How a picture's pixels lie in memory, for the card to draw to and from. */
enum xr_cp_layout {
	XR_CP_NO_LAYOUT,	/* none tried, or none drew right */
	XR_CP_LINEAR,		/* row after row */
	XR_CP_TILED_ROWS,	/* tiles of 8x8, row after row within one */
	XR_CP_TILED_BLOCKS	/* tiles of 8x8, of blocks of 4x2 */
};

struct xr_cp_report {
	/* The first step not passed; of the drawings, in the layout that got
	 * furthest. */
	enum xr_cp_step reached;
	bool restored;			/* halted, its other registers as they were */
	uint32_t word_us;		/* how long the one command took */
	enum xr_cp_layout layout;	/* the first that drew both right */
	uint32_t draw_us;		/* the rectangle and the triangle, in it */
	/*
	 * State and drawings are tried after what Linux writes of the 3D
	 * engine by hand once at start. If a drawing in rows hangs it, the
	 * whole engine is reset and they are tried once more, in tiles.
	 * "reached" and what follows it are the last attempt's.
	 */
	bool was_hung;			/* found so, and reset before anything */
	unsigned attempts;		/* 0 if it never came to them, 1, 2 */
	enum xr_cp_step first_reached;	/* where the first stopped; DONE: passed */
	bool recovered;			/* after it hung, reset and started again */
};

/*
 * 0 if every step passed. ENODEV: the checks found a reason not to begin, and
 * nothing was written, but for the reset of an engine found hung. EIO: a step failed. Whenever it began, the processor
 * is left halted: its programs stay loaded, and nothing uses them.
 * Of hw, what a picture is (width, height) isn't used.
 */
/* The numbers of threads and of stack entries for each kind of shader, as the
 * one-time set-up puts them in 0x8c18 to 0x8c28: five words. */
void xr_cp_sq_defaults(uint32_t sq[5]);

int xr_cp_try(const struct xr_engine_hw *hw, const struct xr_cp_fw *fw,
    struct xr_cp_report *rep);

#ifdef __cplusplus
}
#endif

#endif
