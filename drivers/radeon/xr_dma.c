/*
 * xdrm_radeon — the card's copy engine ("async DMA") for programs.
 * SPDX-License-Identifier: BSD-2-Clause AND MIT
 * Copyright (c) 2026 The FreeBSD-X Project
 *
 * The commands and what is checked of them are those of Linux 6.12
 * (evergreen_cs.c: evergreen_dma_cs_parse; r600_dma.c: the engine's start), as
 * Mesa counts on them:
 *
 * Copyright 2010 Advanced Micro Devices, Inc.
 * Copyright 2008 Red Hat Inc.
 * Copyright 2009 Jerome Glisse.
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sublicense,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.  IN NO EVENT SHALL
 * THE COPYRIGHT HOLDER(S) OR AUTHOR(S) BE LIABLE FOR ANY CLAIM, DAMAGES OR
 * OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE,
 * ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR
 * OTHER DEALINGS IN THE SOFTWARE.
 *
 * Stricter than Linux's in these:
 *  - only what Mesa sends this card is let through: copies between buffers,
 *    by words or by bytes, and between tiles and rows. Writes of words, fills
 *    and the copies of the next generation are refused;
 *  - of a picture in tiles Linux checks only that as many bytes as are
 *    copied lie in the buffer from its start. But the engine works out where
 *    a row is from the picture's size and layout in the command. Here the
 *    whole picture so described must lie in the buffer, in whole tiles, and
 *    the rows copied in the picture;
 *  - sizes are counted in 64 bits; a number with bits its place has no room
 *    for is refused.
 */
#include "xr_dma.h"

#ifdef _KERNEL
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#else
#include <errno.h>
#include <stddef.h>
#include <string.h>
#endif

/* ── The commands ────────────────────────────────────────────────────── */

#define CMD(h)			((h) >> 28)
#define  CMD_COPY		0x3u
#define SUB(h)			(((h) >> 20) & 0xffu)
#define  SUB_WORDS		0x00u	/* between buffers, by words */
#define  SUB_TILES		0x08u	/* between tiles and rows */
#define  SUB_BYTES		0x40u	/* between buffers, by bytes */
#define COUNT(h)		((h) & 0xfffffu)

/* A copy between tiles and rows, word by word after its first. */
#define T_BASE			1	/* the picture in tiles, / 256 */
#define T_LAYOUT		2
#define  T_DETILE		(1u << 31)	/* from tiles to rows */
#define  T_MODE(v)		(((v) >> 27) & 0xf)
#define   MODE_1D		2u	/* tiles of 8 by 8, one after another */
#define   MODE_2D		4u	/* and those spread over the memory's banks */
#define  T_LOG2_BYTES(v)	(((v) >> 24) & 7)	/* of a pixel */
#define  T_BANK_H(v)		(((v) >> 21) & 7)	/* log2 */
#define  T_BANK_W(v)		(((v) >> 18) & 7)
#define  T_ASPECT(v)		(((v) >> 16) & 3)	/* log2 */
#define  T_LAYOUT_NONE		0x0000ffffu
#define T_SIZE			3
#define  T_PITCH(v)		((((v) & 0x7ff) + 1) * 8)	/* pixels */
#define  T_HEIGHT(v)		((((v) >> 16) & 0x3fff) + 1)
#define  T_SIZE_NONE		0xc000f800u
#define T_SLICE			4	/* pixels of one layer / 64, less 1 */
#define  T_SLICE_NONE		0xffc00000u
#define T_XZ			5
#define  T_X(v)			((v) & 0x3fff)
#define  T_Z(v)			(((v) >> 18) & 0x7ff)
#define  T_XZ_NONE		0xe003c000u
#define T_Y			6
#define  T_Y_OF(v)		((v) & 0x3fff)
#define  T_BANKS(v)		(((v) >> 25) & 3)	/* log2, less 1 */
#define  T_Y_NONE		0xe91fc000u	/* (tile split, bits 21-23, and
						 * bit 28 change no sizes) */
#define T_ROWS_LOW		7	/* the picture in rows */
#define T_ROWS_HIGH		8
#define T_WORDS			9

static bool
no(struct xr_cs_why *why, const char *what, uint32_t word, uint32_t value)
{

	why->what = what;
	why->word = word;
	why->value = value;
	return (false);
}

/* So many bytes from there are inside the buffer. */
static bool
inside(const struct xr_cs_buf *b, uint64_t from, uint64_t bytes)
{

	return (from <= b->size && bytes <= b->size - from);
}

/* The picture in tiles a copy describes, and the rows of it that are copied:
 * all in the buffer? */
static bool
tiles_inside(const uint32_t *w, const struct xr_cs_buf *b,
    const struct xr_cs_card *card, const char **what)
{
	const uint32_t layout = w[T_LAYOUT];
	const uint64_t pixel = 1u << T_LOG2_BYTES(layout);
	const uint64_t pitch = T_PITCH(w[T_SIZE]), height = T_HEIGHT(w[T_SIZE]);
	const uint64_t slice = ((uint64_t)w[T_SLICE] + 1) * 64;
	const uint64_t x = T_X(w[T_XZ]), y = T_Y_OF(w[T_Y]), z = T_Z(w[T_XZ]);
	const uint64_t bytes = (uint64_t)COUNT(w[0]) * 4;
	uint64_t wide, high, rows;

	*what = "a copy with tiles: bits that mean nothing";
	if ((layout & T_LAYOUT_NONE) != 0 || (w[T_SIZE] & T_SIZE_NONE) != 0 ||
	    (w[T_SLICE] & T_SLICE_NONE) != 0 || (w[T_XZ] & T_XZ_NONE) != 0 ||
	    (w[T_Y] & T_Y_NONE) != 0 || T_LOG2_BYTES(layout) > 4)
		return (false);
	/* A tile, or the block of tiles the banks share: the picture is whole
	 * ones of them (Linux: evergreen_surface_check_1d and _2d). */
	*what = "a copy with tiles: a layout that isn't known";
	if (T_MODE(layout) == MODE_1D) {
		wide = high = 8;
	} else if (T_MODE(layout) == MODE_2D) {
		const uint64_t aspect = 1u << T_ASPECT(layout);
		const uint64_t banks = 2u << T_BANKS(w[T_Y]);

		wide = (8u << T_BANK_W(layout)) * card->pipes * aspect;
		high = (8u << T_BANK_H(layout)) * banks;
		if (T_BANK_W(layout) > 3 || T_BANK_H(layout) > 3 ||
		    high % (8 * aspect) != 0)
			return (false);
		high /= aspect;
	} else
		return (false);
	*what = "a copy with tiles: the picture is not whole tiles";
	if (slice % pitch != 0 || pitch % wide != 0 ||
	    (slice / pitch) % high != 0 || height > slice / pitch)
		return (false);
	*what = "a copy with tiles: rows outside the picture";
	if (bytes == 0 || x >= pitch)
		return (false);
	rows = (x * pixel + bytes + pitch * pixel - 1) / (pitch * pixel);
	if (y >= height || rows > height - y)
		return (false);
	*what = "a copy with tiles: the picture is not in its buffer";
	return (inside(b, (uint64_t)w[T_BASE] << 8, (z + 1) * slice * pixel));
}

bool
xr_dma_check(uint32_t *words, uint32_t count, const struct xr_cs_buf *bufs,
    uint32_t nbufs, const struct xr_cs_card *card, struct xr_cs_why *why)
{
	const struct xr_cs_buf *from, *to, *tiled, *rows;
	const char *what;
	uint64_t src, dst, at, bytes;
	uint32_t i = 0, next = 0, h;
	uint32_t *w;

	why->what = NULL;
	while (i < count) {
		w = words + i;
		h = w[0];
		if (h == XR_DMA_NOP) {
			i++;
			continue;
		}
		if (CMD(h) != CMD_COPY)
			return (no(why, "not a copy", i, h));
		if (nbufs < 2 || next > nbufs - 2)
			return (no(why, "a copy without its two buffers", i, h));
		from = &bufs[next];
		to = &bufs[next + 1];
		next += 2;
		switch (SUB(h)) {
		case SUB_WORDS:
		case SUB_BYTES:
			if (count - i < 5)
				return (no(why, "a copy cut short", i, h));
			bytes = SUB(h) == SUB_WORDS ? (uint64_t)COUNT(h) * 4 :
			    COUNT(h);
			if ((w[3] & ~0xffu) != 0 || (w[4] & ~0xffu) != 0 ||
			    (SUB(h) == SUB_WORDS && ((w[1] | w[2]) & 3) != 0))
				return (no(why, "a copy: an address that isn't "
				    "one", i, h));
			dst = w[1] | (uint64_t)w[3] << 32;
			src = w[2] | (uint64_t)w[4] << 32;
			if (bytes == 0 || !inside(from, src, bytes))
				return (no(why, "a copy from past the end of "
				    "its buffer", i, h));
			if (!inside(to, dst, bytes))
				return (no(why, "a copy to past the end of its "
				    "buffer", i, h));
			dst += to->at;
			src += from->at;
			w[1] = (uint32_t)dst;
			w[2] = (uint32_t)src;
			w[3] = (uint32_t)(dst >> 32) & 0xff;
			w[4] = (uint32_t)(src >> 32) & 0xff;
			i += 5;
			break;
		case SUB_TILES:
			if (count - i < T_WORDS)
				return (no(why, "a copy cut short", i, h));
			tiled = (w[T_LAYOUT] & T_DETILE) != 0 ? from : to;
			rows = (w[T_LAYOUT] & T_DETILE) != 0 ? to : from;
			if (!tiles_inside(w, tiled, card, &what))
				return (no(why, what, i, h));
			if ((w[T_ROWS_HIGH] & ~0xffu) != 0 ||
			    (w[T_ROWS_LOW] & 3) != 0)
				return (no(why, "a copy: an address that isn't "
				    "one", i, h));
			at = w[T_ROWS_LOW] | (uint64_t)w[T_ROWS_HIGH] << 32;
			if (!inside(rows, at, (uint64_t)COUNT(h) * 4))
				return (no(why, "a copy with tiles: rows past "
				    "the end of their buffer", i, h));
			at += rows->at;
			w[T_ROWS_LOW] = (uint32_t)at;
			w[T_ROWS_HIGH] = (uint32_t)(at >> 32) & 0xff;
			w[T_BASE] = (uint32_t)((tiled->at +
			    ((uint64_t)w[T_BASE] << 8)) >> 8);
			i += T_WORDS;
			break;
		default:
			return (no(why, "a copy of a kind not let through", i,
			    h));
		}
	}
	return (true);
}

/* ── The engine ──────────────────────────────────────────────────────── */

#define SRBM_SOFT_RESET		0x0e60u
#define  SOFT_RESET_DMA		(1u << 20)
#define DMA_RB_CNTL		0xd000u
#define  DMA_RB_ENABLE		(1u << 0)
#define DMA_RB_BASE		0xd004u		/* address / 256 */
#define DMA_RB_RPTR		0xd008u		/* bytes */
#define DMA_RB_WPTR		0xd00cu
#define  POINTER		0x3fffcu
#define DMA_RB_RPTR_ADDR_HI	0xd01cu
#define DMA_RB_RPTR_ADDR_LO	0xd020u
#define DMA_IB_CNTL		0xd024u
#define  DMA_IB_ENABLE		(1u << 0)
#define DMA_CNTL		0xd02cu
#define  TRAP_ENABLE		(1u << 0)
#define  CTXEMPTY_INT_ENABLE	(1u << 28)
#define DMA_STATUS		0xd034u
#define  DMA_IDLE		(1u << 0)
#define DMA_SEM_INCOMPLETE	0xd044u
#define DMA_SEM_WAIT_FAIL	0xd048u
#define DMA_TILING_CONFIG	0xd0b8u		/* how the card lays out tiles */
#define DMA_MODE		0xd0bcu
#define GB_ADDR_CONFIG		0x98f8u		/* the same, of the 3D engine */

static uint32_t
rd(const struct xr_dma *d, uint32_t reg)
{

	return (d->hw->rd(d->hw->arg, reg));
}

static void
wr(const struct xr_dma *d, uint32_t reg, uint32_t v)
{

	d->hw->wr(d->hw->arg, reg, v);
}

static void
reset(const struct xr_dma *d)
{

	wr(d, DMA_RB_CNTL, rd(d, DMA_RB_CNTL) & ~DMA_RB_ENABLE);
	wr(d, SRBM_SOFT_RESET, rd(d, SRBM_SOFT_RESET) | SOFT_RESET_DMA);
	(void)rd(d, SRBM_SOFT_RESET);
	d->hw->delay_us(d->hw->arg, 50);
	wr(d, SRBM_SOFT_RESET, rd(d, SRBM_SOFT_RESET) & ~SOFT_RESET_DMA);
	(void)rd(d, SRBM_SOFT_RESET);
	d->hw->delay_us(d->hw->arg, 50);
}

void
xr_dma_start(struct xr_dma *d)
{
	uint32_t log2 = 0;

	while ((1u << log2) < d->words)
		log2++;
	reset(d);
	/* Tiles as the 3D engine has them (Linux: evergreen_gpu_init), or a
	 * picture it drew comes out of this one's copies jumbled. */
	wr(d, DMA_TILING_CONFIG, rd(d, GB_ADDR_CONFIG));
	wr(d, DMA_SEM_INCOMPLETE, 0);
	wr(d, DMA_SEM_WAIT_FAIL, 0);
	/* Its read pointer is read from its register: copied nowhere, and no
	 * interrupts. */
	wr(d, DMA_RB_CNTL, log2 << 1);
	wr(d, DMA_RB_RPTR, 0);
	wr(d, DMA_RB_WPTR, 0);
	wr(d, DMA_RB_RPTR_ADDR_HI, 0);
	wr(d, DMA_RB_RPTR_ADDR_LO, 0);
	wr(d, DMA_RB_BASE, (uint32_t)(d->at >> 8));
	wr(d, DMA_IB_CNTL, DMA_IB_ENABLE);
	wr(d, DMA_CNTL, rd(d, DMA_CNTL) & ~(CTXEMPTY_INT_ENABLE | TRAP_ENABLE));
	wr(d, DMA_MODE, 1);
	wr(d, DMA_RB_WPTR, 0);
	wr(d, DMA_RB_CNTL, (log2 << 1) | DMA_RB_ENABLE);
	d->wptr = 0;
	d->on = true;
}

int
xr_dma_run(struct xr_dma *d, const uint32_t *words, uint32_t count,
    unsigned ms)
{
	const uint32_t mask = d->words - 1;
	uint64_t until;
	uint32_t i;

	/* (The ring is empty: what was put on it before was waited for.) */
	if (!d->on || count > d->words - 32)
		return (EINVAL);
	for (i = 0; i < count; i++)
		d->ring[(d->wptr + i) & mask] = words[i];
	d->wptr = (d->wptr + count) & mask;
	/* (Linux ends what it puts on a multiple of 16 words.) */
	for (; d->wptr % 16 != 0; d->wptr = (d->wptr + 1) & mask)
		d->ring[d->wptr] = XR_DMA_NOP;
	until = d->hw->now_ns(d->hw->arg) + (uint64_t)ms * 1000000;
	wr(d, DMA_RB_WPTR, (d->wptr << 2) & POINTER);
	for (;;) {
		if ((rd(d, DMA_RB_RPTR) & POINTER) >> 2 == d->wptr &&
		    (rd(d, DMA_STATUS) & DMA_IDLE) != 0)
			return (0);
		if (d->hw->now_ns(d->hw->arg) >= until)
			break;
		d->hw->delay_us(d->hw->arg, 20);
	}
	xr_dma_stop(d);
	return (ETIMEDOUT);
}

void
xr_dma_stop(struct xr_dma *d)
{

	if (d->on)
		reset(d);
	d->on = false;
}
