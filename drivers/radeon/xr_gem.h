/*
 * xdrm_radeon — the 3D engine, for userland: the radeon driver's ioctls.
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The FreeBSD-X Project
 */
#ifndef XR_GEM_H
#define XR_GEM_H

#include "xdrm/xdrm.h"
#include "xr_mem.h"

#ifdef __cplusplus
extern "C" {
#endif

/* What Mesa is told of the card, and this can't find out by itself. */
struct xr_gem_card {
	uint32_t device;	/* its PCI number: Mesa knows the card by it */
	uint32_t ref_clock;	/* the firmware's reference clock, in 10 kHz */
};

/*
 * Before the device is registered; the engine is on, and stays so until the
 * device is freed. From then on only who holds dev->lock uses it. [first,
 * end) of video memory is for programs' buffers. bus_bits: 40, the card's.
 * EINVAL: the card is not said well enough for Mesa.
 */
int xr_gem_attach(struct xdrm_device *dev, struct xr_gt *gt, uint64_t first,
    uint64_t end, unsigned bus_bits, const struct xr_gem_card *card);
/* Before the engine is turned off, and on again: all buffers come home. Not
 * 0: some could not, and hold what they did when they went to the card. */
/* Compute let through or not (see struct xr_cs_card): for every card. */
void xr_gem_let_compute(bool on);
int xr_gem_suspend(struct xdrm_device *dev);
/* It is on again. */
void xr_gem_resume(struct xdrm_device *dev);

/* A buffer for the card (xr_mem_place()). dev->lock held. */
int xr_gem_place(struct xdrm_gem *g, bool card, uint64_t *at);
struct xr_mem *xr_gem_mem(struct xdrm_device *dev);
struct xr_buf *xr_gem_buf(struct xdrm_gem *g);	/* NULL: no memory */
/* How many jobs of programs' were refused, so far. */
unsigned xr_gem_refused(struct xdrm_device *dev);

#ifdef __cplusplus
}
#endif

#endif
