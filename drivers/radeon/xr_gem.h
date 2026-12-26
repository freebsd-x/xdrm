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

/*
 * Before the device is registered; the engine is on, and stays so until the
 * device is freed. From then on only who holds dev->lock uses it. [first,
 * end) of video memory is for programs' buffers. bus_bits: 40, the card's.
 */
int xr_gem_attach(struct xdrm_device *dev, struct xr_gt *gt, uint64_t first,
    uint64_t end, unsigned bus_bits);
/* Before the engine is turned off, and on again: all buffers come home. Not
 * 0: some could not, and hold what they did when they went to the card. */
int xr_gem_suspend(struct xdrm_device *dev);
/* It is on again. */
void xr_gem_resume(struct xdrm_device *dev);

/* A buffer for the card (xr_mem_place()). dev->lock held. */
int xr_gem_place(struct xdrm_gem *g, bool card, uint64_t *at);
struct xr_mem *xr_gem_mem(struct xdrm_device *dev);
struct xr_buf *xr_gem_buf(struct xdrm_gem *g);	/* NULL: no memory */

#ifdef __cplusplus
}
#endif

#endif
