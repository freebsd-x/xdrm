/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 The FreeBSD-X Project
 */

/*
 * The display's own little processor, the DMC, and Intel's program for it.
 * It is what takes the display into its deep sleeps, DC5 and DC6, and out
 * again with every register put back. The program comes as a file (in
 * FreeBSD, the gpu-firmware-intel-kmod packages): this finds in it the part
 * a gen9 display runs, checking everything before anything is believed.
 */
#ifndef XI_DMC_H
#define XI_DMC_H

#ifdef _KERNEL
#include <sys/param.h>
#include <sys/systm.h>
#else
#include <stddef.h>
#include <stdint.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

#define XI_DMC_MAX_MMIO		8	/* register writes after the program */
#define XI_DMC_MAX_WORDS	(0x3000 / 4)	/* what its memory holds */
#define XI_DMC_PROGRAM		0x80000	/* where it goes, a word at a time */

struct xi_dmc {
	const uint8_t *prog;	/* in the file, little-endian words */
	uint32_t words;
	unsigned nmmio;
	uint32_t addr[XI_DMC_MAX_MMIO], val[XI_DMC_MAX_MMIO];
	unsigned major, minor;	/* the version in the file's header */
};

/*
 * The program in img for a chip of that stepping ('A', 'B'... and '0',
 * '1'...; 0 for not known: then only one for any stepping will do). NULL,
 * or why not.
 */
const char *xi_dmc_parse(const void *img, size_t len, char stepping,
    char substepping, struct xi_dmc *out);

/* Word i of the program. */
uint32_t xi_dmc_word(const struct xi_dmc *d, uint32_t i);

#ifdef __cplusplus
}
#endif

#endif
