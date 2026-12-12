/*
 * xdrm_intel — the render engine, inside.
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The FreeBSD-X Project
 */
#ifndef XI_GT_PRIV_H
#define XI_GT_PRIV_H

#include "xi_gt.h"
#include "xi_gt_regs.h"
#include "xi_regs.h"

#define XI_VM_LEVELS	4
#define XI_GT_PAGES	4096u	/* GGTT pages we use, at most: 16 MB */

/* Kernel memory the GPU sees, in the GGTT. */
struct xi_buf {
	struct xdrm_mem *mem;
	void *kva;
	uint64_t *old;		/* the GGTT entries there before */
	unsigned pages;
	uint32_t ggtt;
	struct xi_buf *next;	/* all of them: for resume */
};

struct xi_gt {
	struct xi_hw hw;
	uint32_t ggtt_start;
	unsigned ggtt_pages;
	uint32_t ggtt_used[XI_GT_PAGES / 32];
	struct xdrm_mem *scratch[XI_VM_LEVELS];
	uint64_t scratch_pte[XI_VM_LEVELS];
	struct xi_buf *bufs;	/* in the GGTT, from buf_alloc */
	bool suspended;		/* its power may go: see xi_gt_suspend */
	struct xi_buf status;	/* the engine's page */
	struct xi_buf wa;	/* page 0: run at a context switch; 1: scratch */
	unsigned wa_len;	/* bytes of page 0 */
	uint32_t power;		/* what a context asks to be on */
	uint32_t slices, subslices;	/* masks: what there is */
	unsigned eus;
	void *image;		/* what a context starts as */
	uint32_t next_id;	/* of a context */
	unsigned csb;		/* entry last read */
	unsigned resets;
	bool irq_on;
	struct xdrm_lock *idle_lock;	/* spin; for what follows */
	struct xdrm_timer *idle_timer;	/* nothing to do: save power */
	uint64_t idle_since;
	struct xdrm_lock *wake_lock;	/* sleep; before idle_lock */
	unsigned users;
	bool awake;			/* held so, by us */
	bool may_sleep;
	/* So far, for xi_gt_status(). */
	unsigned n_runs, n_reads, n_wakes, n_sleeps, n_nudges;
	/* Its clock, in units of 50/3 MHz: 0 for min if it is left alone. */
	uint32_t clock_min, clock_max;
	uint32_t clock_old[2];		/* XI_RP_REQUEST, _CONTROL */
	bool clock_fast;
	unsigned irq_missed;	/* in a row */
	bool polling;		/* they do not come */
	bool lost;		/* does not even reset: free nothing it has */
};

int xi_vm_scratch_init(struct xi_gt *gt);
void xi_vm_scratch_fini(struct xi_gt *gt);
uint64_t xi_vm_root(const struct xi_vm *vm);

/* xi_golden.c */
extern const uint32_t xi_golden[], xi_golden_relocs[];
extern const unsigned xi_golden_dwords, xi_golden_nrelocs;

#endif
