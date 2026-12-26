/*
 * xdrm_radeon — the 3D engine, on for as long as the driver wants it: its
 * page table, its command processor, "done" signals and interrupts.
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The FreeBSD-X Project
 *
 * Callers do one thing at a time (they hold a lock), but for xr_gt_irq().
 */
#ifndef XR_GT_H
#define XR_GT_H

#include "xr_gart_table.h"

#ifdef __cplusplus
extern "C" {
#endif

/* AMD's third program, which the interrupts need: radeon/BTC_rlc.bin. */
#define XR_GT_RLC_BYTES		(768u * 4)

/* Pages of the machine's memory it needs (struct xr_gart_pages). */
#define XR_GT_IH_PAGES		16u
#define XR_GT_PAGES		(1u + XR_CP_RING_PAGES + 1 + XR_GT_IH_PAGES)

/* Addresses that go through the page table: the machine's memory the card can
 * reach at a time. The first XR_GT_PAGES pages of them are the engine's. */
#define XR_GT_RANGE		(512ull << 20)

/* Of video memory (hw.scratch, hw.scratch_size): the table, then room for the
 * test's pictures. */
#define XR_GT_VRAM		(XR_GART_ROOM(XR_GT_RANGE) + XR_CP_TRY_BYTES)

#define XR_GT_SAVED		32u		/* (xr_gt.c checks it) */

struct xr_gt {
	/* The caller's to fill in, and to keep as long as it is on. */
	struct xr_engine_hw hw;
	struct xr_cp_fw fw;
	const uint8_t *rlc;		/* NULL: no interrupts */
	size_t rlc_size;
	struct xr_gart_pages pages;	/* XR_GT_PAGES of them */
	/*
	 * How many interrupts xr_gt_irq() took; and sleep until it isn't seen
	 * any more, at most so long. Optional: without, it looks every 50 us.
	 */
	unsigned (*irqs)(void *arg);
	void (*irq_wait)(void *arg, unsigned seen, unsigned us);

	/* xr_gt.c's own. */
	bool on;
	/* Once off again: the card may still know the pages. They must not be
	 * freed, and the card not reach memory. */
	bool dirty;
	struct xr_gart table;
	struct xr_cp_ring cp;
	uint32_t seq;			/* the last "done" signal asked for */
	unsigned resets;
	unsigned refusals;		/* accesses the page table refused */
	uint32_t hung_after;		/* the last "done" signal before the last */
	volatile bool irq_on;
	uint32_t ih_rptr;		/* bytes; xr_gt_irq()'s */
	volatile unsigned done_irqs, other_irqs, lost_irqs;
	uint32_t saved[XR_GT_SAVED];
	bool irq_saved;
};

struct xr_gt_report {
	bool drew;			/* a rectangle and a triangle, right */
	uint32_t draw_us;
	bool interrupts;		/* "done" came as one */
	/* If it was to be hung on purpose: it did hang, was reset, and drew
	 * right after it. */
	bool hung, recovered, drew_after;
	uint32_t recover_us;
	uint32_t refused;		/* accesses the page table refused: status */
};

/*
 * On: 0, or ENODEV (the card can't have it: nothing was written, but for the
 * reset of an engine found hung) or EIO (it was begun and is off again; look
 * at dirty). The log says why. Interrupts are off.
 */
int xr_gt_start(struct xr_gt *gt);
/* Off, all registers as they were (or dirty). Interrupts off first. */
void xr_gt_stop(struct xr_gt *gt);

/* The interrupt handler must be there before on, and gone after off. */
void xr_gt_irqs(struct xr_gt *gt, bool on);
/* The interrupt: was it ours? Needs no lock. */
bool xr_gt_irq(struct xr_gt *gt);

/* Room for so many words of commands: put them, then xr_gt_fence(). */
int xr_gt_room(struct xr_gt *gt, uint32_t words);
/* A "done" signal after what was put, and all of it run. */
uint32_t xr_gt_fence(struct xr_gt *gt);
bool xr_gt_done(const struct xr_gt *gt, uint32_t seq);
/* 0 once it is done; ETIMEDOUT: it hangs, or is that slow. */
int xr_gt_wait(struct xr_gt *gt, uint32_t seq, unsigned ms);
/* It hangs: reset it and start it again; what was asked of it is lost and
 * counts as done. EIO: it could not, and is off. */
int xr_gt_recover(struct xr_gt *gt);

/* Draw, and see that it is right; with hang, hang it on purpose, recover, and
 * draw again. 0 if all that was right. */
int xr_gt_test(struct xr_gt *gt, bool hang, struct xr_gt_report *rep);

#ifdef __cplusplus
}
#endif

#endif
