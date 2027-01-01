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

/* What a buffer was named for, for the log: the register its address went in;
 * or XR_CS_USE_PACKET with a packet's number, or XR_CS_USE_RESOURCE with a
 * resource's kind (2 a texture, 3 what shaders read by index). */
#define XR_CS_USES		4u
#define XR_CS_USE_PACKET	0x80000000u
#define XR_CS_USE_RESOURCE	0x40000000u

struct xr_cs_buf {
	uint64_t at, size;	/* as the card counts, a multiple of 4096 */
	/* NULL, or XR_CS_USES words of the caller's: xr_cs_check() keeps in
	 * them what the buffer was last named for, the newest first, each
	 * once (0: nothing). */
	uint32_t *uses;
};

struct xr_cs_card {
	uint32_t pipes, group;	/* how it lays out tiles: 1-8; bytes */
	uint32_t backends;	/* that count pixels: 1-8 */
	/* Compute is let through. Not by default: the card keeps a context
	 * of registers of its own for compute, which xr_cs_clean() does not
	 * clear and which is followed here as if it were the one for drawing.
	 * So one program's compute could be made to write where another's
	 * had its buffers. To try compute among programs that are trusted. */
	bool compute;
};

struct xr_cs_why {
	const char *what;	/* NULL: nothing wrong */
	uint32_t word, value;	/* where, and what is there */
	uint32_t op;		/* the command it is in: 0 if none */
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
 *
 * sq (with all; NULL: left): the five words of how many threads and stack
 * entries each kind of shader has, 0x8c18 to 0x8c28, as the driver set them
 * up. A program may change them (compute takes all of them for itself, and
 * leaves the drawing kinds none), and they outlast its commands: the next
 * program's drawing, if it sets none itself, would wait for threads for ever
 * and hang the engine for everybody. So it begins with the driver's.
 */
#define XR_CS_SQ_WORDS		5u
#define XR_CS_FILLER		0x80000000u	/* a word that does nothing */
#define XR_CS_CLEAN_MAX		10240u
uint32_t xr_cs_clean(uint32_t *words, bool all, const uint32_t *sq);

#ifdef __cplusplus
}
#endif

#endif
