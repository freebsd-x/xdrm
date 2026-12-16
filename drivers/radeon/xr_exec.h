/*
 * xdrm_radeon — running the video BIOS's command tables.
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The FreeBSD-X Project
 *
 * They are programs for a small machine: registers of the card, parameters,
 * a few words of work space. After Linux 6.12's radeon/atom.c (MIT), but
 * what that only warns of (a place that isn't there, an unknown
 * instruction) ends the program here, and so does going on for too long.
 */
#ifndef XR_EXEC_H
#define XR_EXEC_H

#include "xr_atom.h"

#ifdef __cplusplus
extern "C" {
#endif

#define XR_PARAMS	64		/* words, for all calls together */
#define XR_SCRATCH	(20u << 10 >> 2)	/* words; as Linux, if not told */

struct xr_exec {
	/* To be set; the rest is ours, and to be 0 at first. */
	const struct xr_atom *atom;
	void *arg;
	uint32_t (*rd)(void *arg, uint32_t reg);	/* byte offsets */
	void (*wr)(void *arg, uint32_t reg, uint32_t val);
	void (*delay_us)(void *arg, unsigned us);
	uint64_t (*now_ns)(void);	/* optional: to stop after 5 s */
	uint32_t *scratch;		/* XR_SCRATCH words, kept */

	const char *why;		/* it stopped */
	uint16_t where;			/* and there in the image */
	uint32_t steps;
	uint64_t since;

	uint32_t params[XR_PARAMS];
	uint32_t divmul[2], fb_base;
	uint16_t data_block, reg_block, io_attr, port;
	uint8_t shift;
	bool equal, above;
	uint16_t iio[256];
	bool iio_known;
	unsigned depth;
};

/* Command table i, with n words of parameters, which it may change. False:
 * x->why, at x->where. What it did to the card until then stays. */
bool xr_exec(struct xr_exec *x, unsigned i, uint32_t *params, unsigned n);

#ifdef __cplusplus
}
#endif
#endif
