/*
 * xdrm_radeon — a program's commands, looked through before the card gets them.
 * SPDX-License-Identifier: BSD-2-Clause AND MIT
 * Copyright (c) 2026 The FreeBSD-X Project
 *
 * This card has one address space for everybody. So addresses in commands are
 * counted from the start of a buffer the program names, and are made the
 * card's here, once it is seen that what is read or written lies in it.
 * No kernel in it: it is tested as an ordinary program.
 */
#ifndef XR_CS_H
#define XR_CS_H

#ifdef _KERNEL
#include <sys/types.h>
#include <sys/stdint.h>
#else
#include <stdbool.h>
#include <stdint.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

struct xr_cs_buf {
	uint64_t at, size;	/* as the card counts, a multiple of 4096 */
};

struct xr_cs_card {
	uint32_t pipes, group;	/* how it lays out tiles: 1-8; bytes */
	uint32_t backends;	/* that count pixels: 1-8 */
};

struct xr_cs_why {
	const char *what;	/* NULL: nothing wrong */
	uint32_t word, value;	/* where, and what is there */
};

/*
 * True: these commands may run, and the addresses in them are now the card's.
 * The words must be the kernel's own copy. They are counted on to follow what
 * xr_cs_clean() has put before them.
 */
bool xr_cs_check(uint32_t *words, uint32_t count, const struct xr_cs_buf *bufs,
    uint32_t nbufs, const struct xr_cs_card *card, struct xr_cs_why *why);

/*
 * Commands that take away what earlier ones left that has an address in it:
 * pictures drawn to, and what shaders may read. all: the slow part too, for
 * after another program's, or when a buffer is no longer where it was. How many words; at most XR_CS_CLEAN_MAX.
 */
#define XR_CS_FILLER		0x80000000u	/* a word that does nothing */
#define XR_CS_CLEAN_MAX		10240u
uint32_t xr_cs_clean(uint32_t *words, bool all);

#ifdef __cplusplus
}
#endif

#endif
