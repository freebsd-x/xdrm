/*
 * xdrm_radeon — the card's page table, as its try (xr_gart.c, where all of
 * this is) and the driver (xr_gt.c) share it.
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The FreeBSD-X Project
 */
#ifndef XR_GART_TABLE_H
#define XR_GART_TABLE_H

#include "xr_cp_ring.h"
#include "xr_gart.h"

#ifdef __cplusplus
extern "C" {
#endif

#define XR_GART_RANGE		(16ull << 20)	/* what goes through it */
/* At the start of hw->scratch; a multiple of 64 KB. */
#define XR_GART_TABLE_ROOM	(64u << 10)
#define XR_GART_KEPT		16u		/* (xr_gart.c checks it) */

struct xr_gart {
	const struct xr_engine_hw *hw;
	const struct xr_gart_pages *pages;
	volatile uint64_t *table;	/* in video memory */
	uint64_t table_at;		/* its address, as the card counts */
	/* The range, as the card counts: page k given is k pages into it. */
	uint64_t first, last;
	uint32_t was[XR_GART_KEPT];
	bool begun;			/* something of the table's registers written */
	/* The system aperture was never set: it is, to these. */
	bool sets_sys, sys_begun;
	uint32_t sys_to[3], sys_was[3];
};

/* Whether the card can have it. Writes nothing; says why not in the log. hw
 * and pages must stay for as long as g is used. */
bool xr_gart_check(struct xr_gart *g, const struct xr_engine_hw *hw,
    const struct xr_gart_pages *pages);
bool xr_gart_fill(struct xr_gart *g);	/* the table, in video memory */
bool xr_gart_on(struct xr_gart *g);
/* Off, whatever came before. False if a register isn't as it was: then the
 * card may still know the pages. */
bool xr_gart_off(struct xr_gart *g);
/* What it says of the last access it refused; 0 if there was none. */
uint32_t xr_gart_refused(const struct xr_gart *g, uint32_t *page_no);

#ifdef __cplusplus
}
#endif

#endif
