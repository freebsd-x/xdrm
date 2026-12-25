/*
 * xdrm_radeon — a first try of the card's page table ("GART"), with which it
 * reaches the machine's own memory.
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The FreeBSD-X Project
 */
#ifndef XR_GART_H
#define XR_GART_H

#include "xr_cp.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Pages of the machine's memory for the try, of 4096 bytes each: where the
 * CPU reaches each, and its address on the card's bus (a multiple of 4096,
 * below 2^40). They need not follow each other. The try writes to all of
 * them; the first is the "dummy" page, the next 16 the ring, the one after
 * is where the card copies things out to, and the rest are only in the table.
 */
#define XR_GART_PAGE		4096u
#define XR_GART_PAGES_MIN	32u
#define XR_GART_PAGES_MAX	4096u		/* 16 MB of them */

struct xr_gart_pages {
	unsigned count;
	void **cpu;
	const uint64_t *bus;
};

enum xr_gart_step {
	XR_GART_CHECKS,		/* nothing written yet */
	XR_GART_TABLE,		/* the table, written in video memory */
	XR_GART_ENABLE,		/* the card told to use it */
	XR_GART_RING,		/* the processor runs a ring in the machine's memory */
	XR_GART_WRITEBACK,	/* and writes to the machine's memory */
	XR_GART_DONE
};

struct xr_gart_report {
	enum xr_gart_step reached;	/* the first step not passed */
	/* The table off, the processor halted, all registers as they were. */
	bool restored;
	uint32_t word_us;		/* the one command, from the ring behind the table */
	/* What the card copied out to memory: its read pointer (any, up to
	 * where the ring was filled to) and the register it wrote. */
	bool wb_rptr, wb_scratch;
	uint32_t rptr_copy;
	/* The pages it had no reason to write are as they were. */
	bool others_kept;
	/* What it says of accesses it refused, read at the end (0 if it never
	 * came to that): see xr_gart.c for how sure the two registers are. */
	uint32_t fault_status, fault_addr;
	/* The firmware had left the system aperture unset: the try set it to
	 * video memory for its time, and put it back. */
	bool set_aperture;
};

/*
 * 0 if every step passed. ENODEV: the checks found a reason not to begin, and
 * nothing was written, of the card or of the pages. EIO: a step failed.
 * Whenever it began, the table is off again and the processor halted (its
 * programs stay loaded). Of hw, the scratch part of video memory holds the
 * table: 64 KB of it are used. What a picture is (width, height) isn't used.
 */
int xr_gart_try(const struct xr_engine_hw *hw, const struct xr_cp_fw *fw,
    const struct xr_gart_pages *pages, struct xr_gart_report *rep);

#ifdef __cplusplus
}
#endif

#endif
