/*
 * xdrm_fb — the framebuffer driver (the screen the firmware set up).
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The FreeBSD-X Project
 */
#ifndef XDRM_FBDRV_H
#define XDRM_FBDRV_H

#include "xdrm/xdrm.h"

#ifdef __cplusplus
extern "C" {
#endif

/* The firmware's framebuffer, already mapped (write-combining). */
struct xdrm_fb_scanout {
	void *vaddr;
	uint64_t paddr, size;
	uint32_t width, height;
	uint32_t stride;		/* bytes per line */
	uint32_t bpp;			/* 16, 24 or 32 */
	uint32_t rmask, gmask, bmask;
	/*
	 * Called when the screen goes back to the console: the CRTC was
	 * turned off, or the device goes away while it was on. Optional.
	 */
	void (*console_restore)(void *arg);
	void *console_arg;
};

/* Build the device (one CRTC, primary + cursor plane, one connector). */
int xdrm_fbdrv_create(const struct xdrm_fb_scanout *so,
    struct xdrm_device **out);

#ifdef __cplusplus
}
#endif

#endif
