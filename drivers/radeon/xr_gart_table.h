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

/* Of hw->scratch, the start: the table of so many bytes of addresses, 8 for
 * each page, and a page that stands for all addresses that are nobody's. A
 * multiple of 64 KB. */
#define XR_GART_ROOM(range)	(((uint32_t)((range) / XR_GART_PAGE * 8) + \
				    XR_GART_PAGE + 0xffff) & ~0xffffu)
#define XR_GART_KEPT		16u		/* (xr_gart.c checks it) */

struct xr_gart {
	const struct xr_engine_hw *hw;
	const struct xr_gart_pages *pages;
	volatile uint64_t *table;	/* in video memory */
	uint64_t table_at;		/* its address, as the card counts */
	/* The range, as the card counts: page k given is k pages into it. */
	uint64_t first, last;
	uint32_t entries;
	uint32_t was[XR_GART_KEPT];
	bool begun;			/* something of the table's registers written */
	/* The system aperture was never set: it is, to these. */
	bool sets_sys, sys_begun;
	uint32_t sys_to[3], sys_was[3];
	uint32_t told_status, told_page;	/* xr_gart_refused_new()'s */
};

/* Whether the card can have it, for so many bytes of addresses. Writes nothing; says why not in the log. hw
 * and pages must stay for as long as g is used. */
bool xr_gart_check(struct xr_gart *g, const struct xr_engine_hw *hw,
    const struct xr_gart_pages *pages, uint64_t range);
bool xr_gart_fill(struct xr_gart *g);	/* the table, in video memory */
bool xr_gart_on(struct xr_gart *g);
/* Off, whatever came before. False if a register isn't as it was: then the
 * card may still know the pages. */
bool xr_gart_off(struct xr_gart *g);
/* An entry: the page at this address on the bus, or none (0). The card may
 * still go by what was there until xr_gart_flush(), which is false if it says
 * it could not forget. */
void xr_gart_set(struct xr_gart *g, uint32_t entry, uint64_t bus);
bool xr_gart_flush(struct xr_gart *g);
/* What it says of the last access it refused; 0 if there was none. */
uint32_t xr_gart_refused(const struct xr_gart *g, uint32_t *page_no);
/*
 * The same, of one not told of before; 0 if there is no new one. The card
 * keeps what it says until told to forget it, also over the driver being
 * loaded anew: it is told to, and should it not, what it said is remembered
 * and the same again is nothing new.
 */
uint32_t xr_gart_refused_new(struct xr_gart *g, uint32_t *page_no);

#ifdef __cplusplus
}
#endif

#endif
