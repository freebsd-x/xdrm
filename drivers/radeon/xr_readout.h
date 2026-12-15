/*
 * xdrm_radeon — the display state the firmware (or another driver) left.
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The FreeBSD-X Project
 */
#ifndef XR_READOUT_H
#define XR_READOUT_H

#ifdef _KERNEL
#include <sys/param.h>
#include <sys/systm.h>
#else
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#endif

#include "xr_regs.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Reads one register; never writes. */
typedef uint32_t (*xr_read_fn)(void *arg, uint32_t reg);

struct xr_crtc {
	bool active;
	bool blanked;		/* runs, but shows black */
	bool vga;		/* shows the VGA core's picture, not its own */
	bool interlaced, hsync_neg, vsync_neg;
	/* As in a DRM mode: the picture starts at 0. */
	uint32_t hdisplay, hsync_start, hsync_end, htotal;
	uint32_t vdisplay, vsync_start, vsync_end, vtotal;
	uint32_t view_x, view_y, view_w, view_h;	/* what the scaler takes */

	bool plane_on;
	uint32_t grph_ctl, grph_swap;
	uint64_t surface;	/* the GPU's address */
	uint64_t vram_off;	/* the same from the start of VRAM */
	bool in_vram;
	uint32_t pitch;		/* pixels */
	uint32_t plane_x, plane_y, plane_w, plane_h;
	bool overlay, cursor_on;

	int fe, be;		/* digital output feeding a screen; -1: none */
	unsigned mode;		/* XR_MODE_* */
	unsigned lanes, bpc;	/* DisplayPort only; 0: unknown */
};

struct xr_state {
	bool posted;		/* the card answers and has been set up */
	uint32_t vram_mb;
	uint64_t vram_start, vram_end;	/* the GPU's addresses, inclusive */
	struct xr_crtc crtc[XR_CRTCS];
};

/* Is this PCI device one whose registers are laid out as in xr_regs.h? */
bool xr_supported(uint16_t vendor, uint16_t device);
void xr_readout(xr_read_fn rd, void *arg, struct xr_state *st);
/*
 * Can a driver take this CRTC over as it is (keep the mode, replace only the
 * picture)? NULL if so, else the reason it cannot.
 */
const char *xr_takeover_blocker(const struct xr_crtc *c);

#ifdef __cplusplus
}
#endif

#endif
