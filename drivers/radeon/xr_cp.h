/*
 * xdrm_radeon — a first try of the card's 3D engine: its command processor.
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
	XR_CP_DONE
};

struct xr_cp_report {
	enum xr_cp_step reached;	/* the first step not passed */
	bool restored;			/* halted, its other registers as they were */
	uint32_t word_us;		/* how long the one command took */
};

/*
 * 0 if every step passed. ENODEV: the checks found a reason not to begin, and
 * nothing was written. EIO: a step failed. Whenever it began, the processor
 * is left halted: its programs stay loaded, and nothing uses them.
 * Of hw, what a picture is (width, height) isn't used.
 */
int xr_cp_try(const struct xr_engine_hw *hw, const struct xr_cp_fw *fw,
    struct xr_cp_report *rep);

#ifdef __cplusplus
}
#endif

#endif
