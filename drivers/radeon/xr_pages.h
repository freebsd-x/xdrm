/*
 * xdrm_radeon_pages — pages of the system's memory for a try of the card's
 * page table (xr_gart.c), lent to the program that runs it.
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The FreeBSD-X Project
 *
 * /dev/xr_pages, root's. In this order, once for each time it is opened:
 *   XRP_ALLOC	pages for one card, none following another, all zero
 *   mmap	all of them from offset 0, in the order of XRP_BUS's list
 *   XRP_BUS	where the card finds each on its bus
 *   XRP_MASTER	the card may reach memory by itself (its bus mastering), or
 *		no longer may
 *   XRP_CLEAN	the card has been told to forget them
 * They stay until it's closed and unmapped. Without XRP_CLEAN before that,
 * the card may still write to them: they are then never given back, and the
 * card's bus mastering is turned off.
 */
#ifndef XR_PAGES_H
#define XR_PAGES_H

#include <sys/types.h>
#include <sys/ioccom.h>

#define XRP_PAGE	4096u
#define XRP_MAX		4096u

struct xrp_alloc {
	uint32_t domain, bus, slot, func;	/* the card */
	uint32_t count;				/* 1..XRP_MAX */
};

struct xrp_bus {
	uint32_t count;		/* as allocated */
	uint32_t pad;
	uint64_t *bus;		/* filled: count of them, each below 2^40 */
};

#define XRP_ALLOC	_IOW('x', 1, struct xrp_alloc)
#define XRP_BUS		_IOW('x', 2, struct xrp_bus)
#define XRP_MASTER	_IOW('x', 3, int)
#define XRP_CLEAN	_IO('x', 4)

#endif
