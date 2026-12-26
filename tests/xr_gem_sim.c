/*
 * What a test in C++ can't reach of the core, for xr_gem_test.cc.
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The FreeBSD-X Project
 */
#include "../core/xdrm_internal.h"
#include "../drivers/radeon/xr_gem.h"
#include "../os/user/xdrm_test.h"
#include "xr_gem_sim.h"

int
gsim_attach(struct xr_gt *gt, uint64_t first, uint64_t end)
{


	return (gsim_attach_clock(gt, first, end, 2700));
}

int
gsim_attach_clock(struct xr_gt *gt, uint64_t first, uint64_t end,
    uint32_t ref_clock)
{
	const struct xr_gem_card card = { 0x6740, ref_clock };

	return (xr_gem_attach(xdrm_test_device(), gt, first, end, 48, &card));
}

/* As a program's commands would have it. The buffer's number, or 0. */
int
gsim_place(uint32_t gem, bool card, uint64_t *at, uint32_t seq)
{
	struct xdrm_device *dev = xdrm_test_device();
	struct xdrm_gem *g;
	int error = ENOENT;

	xdrm_lock_lock(dev->lock);
	LIST_FOREACH(g, &dev->gems, link)
		if (g->id == gem)
			break;
	if (g != NULL) {
		xr_mem_begin(xr_gem_mem(dev));
		error = xr_gem_place(g, card, at);
		if (error == 0 && seq != 0)
			xr_mem_used(xr_gem_mem(dev), xr_gem_buf(g), seq);
	}
	xdrm_lock_unlock(dev->lock);
	return (error);
}

uint32_t
gsim_newest(void)
{
	struct xdrm_gem *g;
	uint32_t id = 0;

	LIST_FOREACH(g, &xdrm_test_device()->gems, link)
		if (g->id > id)
			id = (uint32_t)g->id;
	return (id);
}

int
gsim_sleep(void)
{

	return (xr_gem_suspend(xdrm_test_device()));
}

void
gsim_wake(void)
{

	xr_gem_resume(xdrm_test_device());
}

struct xr_mem *
gsim_mem(void)
{

	return (xr_gem_mem(xdrm_test_device()));
}

unsigned
gsim_refused(void)
{

	return (xr_gem_refused(xdrm_test_device()));
}
