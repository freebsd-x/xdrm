/*
 * xdrm_radeon — the card and its panel off before sleep, and up again after.
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The FreeBSD-X Project
 *
 * The mode is the one the firmware lit, and only that. After sleep the card
 * knows nothing: the video BIOS's own programs set it up (xr_exec.c), in the
 * order Linux's radeon (MIT) calls them in; what they leave out is put back
 * as it was found on taking over.
 */
#ifndef XR_WAKE_H
#define XR_WAKE_H

#include "xdrm/xdrm_dp.h"
#include "xr_atom.h"
#include "xr_drv.h"
#include "xr_exec.h"
#include "xr_readout.h"

#ifdef __cplusplus
extern "C" {
#endif

#define XR_KEPT		64

struct xr_wake {
	const struct xr_hw *hw;
	const struct xr_crtc *fw;	/* the mode */
	unsigned c;
	uint32_t clock_khz;		/* as measured; then the panel's */
	struct xr_atom atom;
	struct xr_exec x;
	uint32_t scratch[XR_SCRATCH];
	uint32_t disp_clock;		/* 10 kHz */
	uint8_t aux, hpd;		/* the panel's channel and pin */
	uint32_t kept[XR_KEPT];		/* the registers' values */
	struct xdrm_dp_link dp;
	char said[96];
};

/* Nothing is written. NULL, or why this card could not be woken. */
const char *xr_wake_init(struct xr_wake *w, const struct xr_hw *hw,
    const struct xr_crtc *fw, unsigned c, uint32_t clock_khz);
/* What the panel won't say once it is off. Not NULL: don't, and why. */
const char *xr_wake_ask(struct xr_wake *w);
/* Link, panel and picture off. After xr_wake_ask, and with the light off. */
void xr_wake_down(struct xr_wake *w);
/*
 * All of it, up to the firmware's picture (whose memory holds nothing now).
 * The light is left off. Also from a card that kept its power. NULL or why
 * not; the panel not following is only logged: some show a picture anyway.
 */
const char *xr_wake_up(struct xr_wake *w);
/* The light by the video BIOS, for who does not know its registers. After
 * xr_wake_ask. */
void xr_wake_light(struct xr_wake *w, bool on);

#ifdef __cplusplus
}
#endif
#endif
