/*
 * xdrm_radeon — a program's commands, looked through before the card gets them.
 * SPDX-License-Identifier: BSD-2-Clause AND MIT
 * Copyright (c) 2026 The FreeBSD-X Project
 *
 * What is let through, and the sizes of pictures, are those of Linux's checker
 * for this card (6.12, evergreen_cs.c, r600_cs.c and reg_srcs/evergreen), as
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
 *  - sizes are counted in 64 bits, and a number too large for its register
 *    is refused: neither can wrap round to something small;
 *  - an index buffer, a shader's constants, the rings between shaders and
 *    what queries and counters write must end inside their buffers, and a
 *    shader must begin inside one;
 *  - CLEAR_STATE, and a CONTEXT_CONTROL other than the plain one, are
 *    refused: they bring back or load state nobody looked at (Mesa 24.1
 *    sends neither to this card);
 *  - nothing is left over from the commands before (xr_cs_clean()), and
 *    another program's numbers of shader threads aren't either;
 *  - the layout is always the one in the commands (KEEP_TILING_FLAGS).
 *
 * What it does not see, like Linux's: what a shader's own code does with the
 * pictures only shaders write (8 to 11), whose size is one register that
 * isn't looked at; and where drawings with several samples a pixel keep the
 * rest of them (only where that begins). So it stops mistakes, and most of
 * what is meant to harm, but is not a wall like an address space of one's own.
 */
#include "xr_cs.h"

#ifdef _KERNEL
#include <sys/param.h>
#include <sys/systm.h>
#else
#include <stddef.h>
#include <string.h>
#endif

#define COUNT(a)	(sizeof(a) / sizeof((a)[0]))
#define BITS(v, lo, n)	(((v) >> (lo)) & ((1u << (n)) - 1))
#define PKT3(op, n)	(3u << 30 | (uint32_t)(n) << 16 | (uint32_t)(op) << 8)

/* ── Commands and registers ──────────────────────────────────────────── */

enum {
	NOP = 0x10, SET_BASE = 0x11, CLEAR_STATE = 0x12,
	INDEX_BUFFER_SIZE = 0x13, DISPATCH_DIRECT = 0x15,
	DISPATCH_INDIRECT = 0x16, SET_PREDICATION = 0x20,
	DRAW_INDIRECT = 0x24, DRAW_INDEX_INDIRECT = 0x25, INDEX_BASE = 0x26,
	DRAW_INDEX_2 = 0x27, CONTEXT_CONTROL = 0x28, DRAW_INDEX_OFFSET = 0x29,
	INDEX_TYPE = 0x2a, DRAW_INDEX = 0x2b, DRAW_INDEX_AUTO = 0x2d,
	DRAW_INDEX_IMMD = 0x2e, NUM_INSTANCES = 0x2f,
	DRAW_INDEX_MULTI_AUTO = 0x30, STRMOUT_BUFFER_UPDATE = 0x34,
	DRAW_INDEX_OFFSET_2 = 0x35, COPY_DW = 0x3b, WAIT_REG_MEM = 0x3c,
	MEM_WRITE = 0x3d, CP_DMA = 0x41, PFP_SYNC_ME = 0x42,
	SURFACE_SYNC = 0x43, EVENT_WRITE = 0x46, EVENT_WRITE_EOP = 0x47,
	EVENT_WRITE_EOS = 0x48, SET_CONFIG_REG = 0x68, SET_CONTEXT_REG = 0x69,
	SET_BOOL_CONST = 0x6b, SET_LOOP_CONST = 0x6c, SET_RESOURCE = 0x6d,
	SET_SAMPLER = 0x6e, SET_CTL_CONST = 0x6f, SET_APPEND_CNT = 0x75
};

#define CONFIG_START	0x8000u
#define CONFIG_END	0xac00u
#define CONTEXT_START	0x28000u
#define CONTEXT_END	0x29000u
#define RESOURCE_START	0x30000u
#define RESOURCE_END	0x38000u

#define GRBM_GFX_INDEX		0x802c
#define WAIT_UNTIL		0x8040
#define VGT_INDEX_TYPE		0x895c
#define VGT_TF_RING_SIZE	0x8988
#define SQ_CONST_MEM_BASE	0x8df8
#define SX_MEMORY_EXPORT_BASE	0x9010
#define SX_MEMORY_EXPORT_SIZE	0x9014
#define CP_COHER_BASE		0x85f8
#define DB_DEPTH_VIEW		0x28008
#define DB_HTILE_DATA_BASE	0x28014
#define DB_Z_INFO		0x28040
#define DB_STENCIL_INFO		0x28044
#define DB_Z_READ_BASE		0x28048
#define DB_STENCIL_READ_BASE	0x2804c
#define DB_Z_WRITE_BASE		0x28050
#define DB_STENCIL_WRITE_BASE	0x28054
#define DB_DEPTH_SIZE		0x28058
#define DB_DEPTH_SLICE		0x2805c
#define SQ_THREADS		0x8c18	/* two of threads, three of stacks */
#define CB_TARGET_MASK		0x28238
#define CB_SHADER_MASK		0x2823c
#define SX_MISC			0x28350
#define DB_DEPTH_CONTROL	0x28800
#define DB_HTILE_SURFACE	0x28abc
#define STRMOUT_SIZE_0		0x28ad0		/* and each 16 on; base + 8 */
#define STRMOUT_CONFIG		0x28b94
#define STRMOUT_BUFFER_CONFIG	0x28b98
#define CB_IMMED0_BASE		0x28b9c		/* twelve */
#define PA_SC_AA_CONFIG		0x28c04
#define CB_COLOR0		0x28c60		/* eight of 0x3c */
#define CB_COLOR8		0x28e40		/* four of 0x1c */
#define GDS_APPEND_COUNT_0	0x2872c
enum { CB_BASE = 0, CB_PITCH = 4, CB_SLICE = 8, CB_VIEW = 0xc, CB_INFO = 0x10,
	CB_ATTRIB = 0x14, CB_DIM = 0x18, CB_CMASK = 0x1c, CB_CMASK_SLICE = 0x20,
	CB_FMASK = 0x24, CB_FMASK_SLICE = 0x28 };

/* Rings and stacks of the shaders: base, and size next to it. */
static const uint32_t ring_regs[] = { 0x8c40, 0x8c48, 0x8c50, 0x8c58, 0x8c60,
	0x8c68, 0x8e10, 0x8e18 };
/* Sixteen each, for the five kinds of shader. */
static const uint32_t const_sizes[] = { 0x28140, 0x28180, 0x281c0, 0x28f80,
	0x28fc0 };
static const uint32_t const_bases[] = { 0x28940, 0x28980, 0x289c0, 0x28f00,
	0x28f40 };
static const uint32_t programs[] = { 0x28840, 0x2885c, 0x28874, 0x2888c,
	0x288a4, 0x288b8, 0x288d0 };

#define RINGS		COUNT(ring_regs)
#define KINDS		COUNT(const_sizes)

/* First and last: may have any value. Linux's list, but for those below. */
static const uint32_t plain[][2] = {
	{ 0x802c, 0x802c }, { 0x8040, 0x804c }, { 0x84fc, 0x84fc },
	{ 0x85f0, 0x85f4 }, { 0x88b0, 0x88b0 }, { 0x88c4, 0x88c4 },
	{ 0x88d4, 0x88d4 }, { 0x8958, 0x895c }, { 0x8970, 0x8974 },
	{ 0x8990, 0x89a4 }, { 0x89ac, 0x89ac }, { 0x8a14, 0x8a14 },
	{ 0x8a60, 0x8a60 }, { 0x8b10, 0x8b10 }, { 0x8bf0, 0x8bf0 },
	{ 0x8c00, 0x8c28 }, { 0x8d8c, 0x8d9c }, { 0x8df8, 0x8df8 },
	{ 0x8e20, 0x8e2c }, { 0x8e48, 0x8e48 }, { 0x9014, 0x9014 },
	{ 0x9100, 0x9100 }, { 0x913c, 0x913c }, { 0x9508, 0x9508 },
	{ 0x9700, 0x9700 }, { 0x9714, 0x9714 }, { 0x9830, 0x983c },
	{ 0x9854, 0x9854 }, { 0xa400, 0xa474 }, { 0x28000, 0x28004 },
	{ 0x2800c, 0x28010 }, { 0x28028, 0x28034 }, { 0x28140, 0x28234 },
	{ 0x28240, 0x28244 }, { 0x28250, 0x2834c }, { 0x28354, 0x28354 },
	{ 0x28380, 0x28420 }, { 0x28430, 0x286f4 }, { 0x28720, 0x28728 },
	{ 0x28780, 0x2879c }, { 0x287cc, 0x287e0 }, { 0x28808, 0x2882c },
	{ 0x28838, 0x28838 }, { 0x28844, 0x2884c }, { 0x28860, 0x28864 },
	{ 0x28878, 0x2887c }, { 0x28890, 0x28894 }, { 0x288a8, 0x288a8 },
	{ 0x288bc, 0x288c0 }, { 0x288d4, 0x288d8 }, { 0x288e8, 0x288f0 },
	{ 0x28a00, 0x28a40 }, { 0x28a48, 0x28a5c }, { 0x28a6c, 0x28a6c },
	{ 0x28a84, 0x28a84 }, { 0x28a94, 0x28a94 }, { 0x28aa0, 0x28aa4 },
	{ 0x28ab4, 0x28ab8 }, { 0x28ac0, 0x28ac8 }, { 0x28ad4, 0x28ad4 },
	{ 0x28ae4, 0x28ae4 }, { 0x28af4, 0x28af4 }, { 0x28b04, 0x28b04 },
	{ 0x28b28, 0x28b30 }, { 0x28b38, 0x28b38 }, { 0x28b54, 0x28b90 },
	{ 0x28c00, 0x28c00 }, { 0x28c08, 0x28c3c }, { 0x28c8c, 0x28c98 },
	{ 0x28cc8, 0x28cd4 }, { 0x28d04, 0x28d10 }, { 0x28d40, 0x28d4c },
	{ 0x28d7c, 0x28d88 }, { 0x28db8, 0x28dc4 }, { 0x28df4, 0x28e00 },
	{ 0x28e30, 0x28e3c }, { 0x28f80, 0x28ffc }, { 0x3cff0, 0x3cff4 },
	{ 0x3ff00, 0x3ff08 },
};
/* Of the ring and stack sizes of one item each: no address in them. (Linux
 * names them, and lets them through.) */
static const uint32_t items[][2] = { { 0x28830, 0x28834 }, { 0x28900, 0x28934 } };

/* ── Pixel formats ───────────────────────────────────────────────────── */

struct format {
	uint8_t w, h, bytes;	/* of a block; w 0: no such format */
	bool draw;		/* can be drawn to */
};
#define P(b)	{ 1, 1, b, true }
#define T(b)	{ 1, 1, b, false }
#define BC(b)	{ 4, 4, b, false }
static const struct format formats[] = {
	[0x01] = P(1), [0x02] = P(1), [0x03] = P(1),
	[0x05] = P(2), [0x06] = P(2), [0x07] = P(2), [0x08] = P(2),
	[0x09] = P(2), [0x0a] = P(2), [0x0b] = P(2), [0x0c] = P(2),
	[0x0d] = P(4), [0x0e] = P(4), [0x0f] = P(4), [0x10] = P(4),
	[0x11] = P(4), [0x12] = P(4), [0x13] = P(4), [0x14] = P(4),
	[0x15] = P(4), [0x16] = P(4), [0x17] = P(4), [0x18] = P(4),
	[0x19] = P(4), [0x1a] = P(4), [0x1b] = P(4),
	[0x1c] = P(8), [0x1d] = P(8), [0x1e] = P(8), [0x1f] = P(8),
	[0x20] = P(8), [0x22] = P(16), [0x23] = P(16),
	[0x25] = T(1), [0x27] = { 2, 1, 4, false }, [0x28] = { 2, 1, 4, false },
	[0x29] = T(4), [0x2a] = T(4), [0x2b] = T(4), [0x2c] = T(4),
	[0x2d] = T(8), [0x2e] = T(8), [0x2f] = T(12), [0x30] = T(12),
	[0x31] = BC(8), [0x32] = BC(16), [0x33] = BC(16), [0x34] = BC(8),
	[0x35] = BC(16), [0x36] = BC(16), [0x37] = BC(16), [0x38] = T(4),
};
#undef P
#undef T
#undef BC
#define COLOR_8		0x01
#define COLOR_16	0x05
#define COLOR_8_8_8_8	0x1a

/* ── What is known while reading ─────────────────────────────────────── */

struct where {			/* in which buffer */
	const struct xr_cs_buf *buf;	/* NULL: not said */
	uint64_t off;
};

struct target {
	struct where base;
	uint32_t info, view, pitch, slice, attrib;
	/* How far shaders may write, for the card to keep to; and the word
	 * that says so, 0 once something was drawn by it. */
	uint32_t dim, dim_at;
};

struct reader {
	uint32_t *w;
	uint32_t count, next;	/* next: the packet after this one */
	const struct xr_cs_buf *bufs;
	uint32_t nbufs;
	const struct xr_cs_card *card;
	struct xr_cs_why *why;
	uint32_t use;		/* what the buffer named next is for */
	uint32_t op;		/* the command being read */
	bool compute;		/* it is for the compute context */

	struct target cb[12];
	uint32_t target_mask;
	uint32_t depth_control, depth_view, depth_size, depth_slice;
	uint32_t z_info, s_info;
	struct where z_read, z_write, s_read, s_write, htile;
	uint32_t htile_surface;
	uint32_t so_config, so_buffers;
	struct where so[4];
	uint64_t so_size[4];
	struct where ring[RINGS], constant[KINDS][16];
	uint64_t ring_size[RINGS], constant_size[KINDS][16];
	uint32_t constants_set[KINDS];	/* a bit each: has a size */
	struct where index;
	uint32_t index_bytes;		/* of one: 2, or 4 (or not said) */
	uint32_t index_count;		/* how many, as last told the card */
	uint64_t indirect_size;
	bool draws_nothing, dirty;
};

static bool
no(struct reader *r, uint32_t word, const char *what)
{

	r->why->what = what;
	r->why->op = r->op;
	r->why->word = word;
	r->why->value = word < r->count ? r->w[word] : 0;
	return (false);
}

/* Kept for the log: what a buffer was last named for, the newest first. */
static void
used(const struct xr_cs_buf *b, uint32_t use)
{
	uint32_t k;

	if (b->uses == NULL || use == 0)
		return;
	for (k = 0; k < XR_CS_USES - 1 && b->uses[k] != use; k++)
		;
	for (; k > 0; k--)
		b->uses[k] = b->uses[k - 1];
	b->uses[0] = use;
}

/* The buffer meant is named in a packet of its own that follows. */
static const struct xr_cs_buf *
buffer(struct reader *r)
{
	uint32_t i = r->next, n;

	if (i + 1 >= r->count || (r->w[i] & 0xc000ff00) != PKT3(NOP, 0))
		return (NULL);
	n = r->w[i + 1];		/* (four words for each) */
	if (i + 2 + BITS(r->w[i], 16, 14) > r->count || n / 4 >= r->nbufs)
		return (NULL);
	r->next = i + 2 + BITS(r->w[i], 16, 14);
	used(&r->bufs[n / 4], r->use);
	return (&r->bufs[n / 4]);
}

static bool
within(const struct xr_cs_buf *b, uint64_t off, uint64_t bytes)
{

	return (off <= b->size && bytes <= b->size - off);
}

/* An address of 40 bits in two words, the low ones of the first being
 * something else: `bytes` there must be in the buffer that follows. */
static bool
address(struct reader *r, uint32_t i, uint32_t low, uint64_t bytes,
    const struct xr_cs_buf **is, uint64_t *off)
{
	const struct xr_cs_buf *b = buffer(r);
	uint64_t at;

	if (b == NULL)
		return (no(r, i, "no buffer"));
	at = (r->w[i] & ~low) | (uint64_t)(r->w[i + 1] & 0xff) << 32;
	if (!within(b, at, bytes))
		return (no(r, i, "past the end of its buffer"));
	if (is != NULL)
		*is = b;
	if (off != NULL)
		*off = at;
	at += b->at;
	r->w[i] = (uint32_t)(at & ~(uint64_t)low) | (r->w[i] & low);
	r->w[i + 1] = (r->w[i + 1] & 0xffffff00) | (uint32_t)(at >> 32 & 0xff);
	return (true);
}

/* One of 40 bits, the low 8 being 0, in a register. */
static bool
base(struct reader *r, uint32_t i, struct where *is)
{
	const struct xr_cs_buf *b = buffer(r);
	struct where w;

	if (b == NULL)
		return (no(r, i, "no buffer"));
	w.buf = b;
	w.off = (uint64_t)r->w[i] << 8;
	if (w.off >= b->size)
		return (no(r, i, "past the end of its buffer"));
	r->w[i] = (uint32_t)((b->at + w.off) >> 8);
	if (is != NULL)
		*is = w;
	return (true);
}

/* ── Pictures ────────────────────────────────────────────────────────── */

struct picture {
	uint64_t nbx, nby;		/* blocks */
	uint32_t format, mode, banks, bankw, bankh, split, aspect, samples;
	/* What comes of it. */
	uint64_t layer, base_align, palign, halign;
};
enum { LINEAR_GENERAL = 0, LINEAR_ALIGNED = 1, TILED_1D = 2, TILED_2D = 4 };

/* The fields as they are in registers: exponents. */
static bool
fields_ok(struct picture *p)
{

	if (p->mode != TILED_2D)
		return (p->mode <= TILED_1D);
	if (p->split > 6)
		return (false);
	p->banks = 2u << p->banks;
	p->bankw = 1u << p->bankw;
	p->bankh = 1u << p->bankh;
	p->aspect = 1u << p->aspect;
	p->split = 64u << p->split;
	return (true);
}

/* False: not a size the card has. What comes of it is set all the same. */
static bool
measure(const struct xr_cs_card *t, struct picture *p)
{
	const uint64_t bytes = formats[p->format].bytes;
	uint64_t tile, parts, big;

	switch (p->mode) {
	case LINEAR_GENERAL:
		p->palign = p->halign = 1;
		p->base_align = 1;
		p->layer = p->nbx * p->nby * bytes * p->samples;
		break;
	case LINEAR_ALIGNED:
		p->palign = t->group / bytes > 64 ? t->group / bytes : 64;
		p->halign = 1;
		p->base_align = t->group;
		p->layer = p->nbx * p->nby * bytes * p->samples;
		break;
	case TILED_1D:
		p->palign = t->group / (8 * bytes * p->samples);
		if (p->palign < 8)
			p->palign = 8;
		p->halign = 8;
		p->base_align = t->group;
		p->layer = p->nbx * p->nby * bytes * p->samples;
		break;
	default:
		tile = 64 * bytes * p->samples;
		parts = tile > p->split ? tile / p->split : 1;
		tile /= parts;
		p->palign = 8ull * p->bankw * t->pipes * p->aspect;
		p->halign = 8ull * p->bankh * p->banks / p->aspect;
		if (p->halign < 8) {
			p->halign = 8;
			return (false);
		}
		big = p->palign / 8 * (p->halign / 8) * tile;
		p->base_align = big;
		p->layer = p->nbx / p->palign * p->nby / p->halign * big *
		    parts;
		break;
	}
	/* (12 bytes a pixel: the alignment isn't a power of two.) */
	return (p->nbx != 0 && p->nbx % p->palign == 0 &&
	    p->nby % p->halign == 0);
}

/* So many layers of it, from there. */
static bool
fits(struct reader *r, uint32_t i, const struct picture *p,
    const struct where *w, uint64_t layers)
{

	if (w->buf == NULL)
		return (no(r, i, "a picture without a buffer"));
	if (w->off % p->base_align != 0)
		return (no(r, i, "a picture that isn't aligned"));
	/* (A layer is less than 2^45 bytes, and layers less than 2^14.) */
	if (!within(w->buf, w->off, p->layer * layers))
		return (no(r, i, "a picture larger than its buffer"));
	return (true);
}

static bool
color_ok(struct reader *r, uint32_t i, const struct target *c)
{
	struct picture p;

	memset(&p, 0, sizeof(p));
	p.format = BITS(c->info, 2, 6);
	if (p.format >= COUNT(formats) || !formats[p.format].draw)
		return (no(r, i, "drawing to a format that can't be"));
	if (c->pitch > 0x7ff || c->slice > 0x3fffff)
		return (no(r, i, "a picture too large for the card"));
	p.nbx = (c->pitch + 1) * 8;
	p.nby = ((uint64_t)(c->slice + 1) * 64 + p.nbx - 1) / p.nbx;
	p.mode = BITS(c->info, 8, 4);
	p.split = BITS(c->attrib, 5, 4);
	p.banks = BITS(c->attrib, 10, 2);
	p.bankw = BITS(c->attrib, 13, 2);
	p.bankh = BITS(c->attrib, 16, 2);
	p.aspect = BITS(c->attrib, 19, 2);
	p.samples = 1;
	if (!fields_ok(&p) || !measure(r->card, &p))
		return (no(r, i, "drawing to a picture of a wrong size"));
	return (fits(r, i, &p, &c->base, BITS(c->view, 13, 11) + 1));
}

/* What a shader writes to at places it works out itself. No mask of colours
 * holds that back, only the size told with it: that is cut to what there is
 * (Mesa tells one four times too large), like that of a buffer read from. */
static bool
written_ok(struct reader *r, uint32_t i, struct target *c)
{
	const uint32_t format = BITS(c->info, 2, 6);
	uint64_t n, x, y;
	uint32_t dim;

	if (c->base.buf == NULL)
		return (no(r, i, "a picture without a buffer"));
	if (BITS(c->info, 27, 3) == 0) {	/* a buffer, not a picture */
		if (format >= COUNT(formats) || !formats[format].draw)
			return (no(r, i, "drawing to a format that can't be"));
		n = (c->base.buf->size - c->base.off) / formats[format].bytes;
		if (n == 0)
			return (no(r, i, "a picture larger than its buffer"));
		dim = c->dim > n - 1 ? (uint32_t)(n - 1) : c->dim;
	} else {
		if (!color_ok(r, i, c))
			return (false);
		x = (c->pitch + 1) * 8;
		y = (uint64_t)(c->slice + 1) * 64 / x;
		if (y == 0)
			return (no(r, i, "drawing to a picture of a wrong size"));
		dim = BITS(c->dim, 0, 16) > x - 1 ? (uint32_t)(x - 1) :
		    BITS(c->dim, 0, 16);
		dim |= (BITS(c->dim, 16, 16) > y - 1 ? (uint32_t)(y - 1) :
		    BITS(c->dim, 16, 16)) << 16;
	}
	if (dim != c->dim) {
		/* (Not said, or said for something larger drawn to before.) */
		if (c->dim_at == 0)
			return (no(r, i, "written to with a size of something else"));
		r->w[c->dim_at] = c->dim = dim;
	}
	return (true);
}

static bool
htile_ok(struct reader *r, uint32_t i, uint64_t x, uint64_t y)
{
	const uint32_t pipes = r->card->pipes;
	uint64_t ax, ay, size;

	if (r->htile.buf == NULL)
		return (no(r, i, "depth tiles without a buffer"));
	if (r->htile_surface & 4) {		/* linear */
		ax = 16 * 8;
		ay = pipes * 8;
	} else {
		ax = (pipes >= 4 ? 64 : 32) * 8;
		ay = (pipes == 8 ? 64 : pipes >= 2 ? 32 : 16) * 8;
	}
	x = (x + ax - 1) / ax * ax / 8;
	y = (y + ay - 1) / ay * ay / 8;
	size = (x * y * 4 + pipes * 2048 - 1) / (pipes * 2048) * (pipes * 2048);
	if (!within(r->htile.buf, r->htile.off, size))
		return (no(r, i, "depth tiles larger than their buffer"));
	return (true);
}

static bool
depth_ok(struct reader *r, uint32_t i, bool stencil)
{
	const uint64_t layers = BITS(r->depth_view, 13, 11) + 1;
	struct picture p, q;

	memset(&p, 0, sizeof(p));
	if (r->depth_slice > 0x3fffff)
		return (no(r, i, "a depth picture too large for the card"));
	p.nbx = (BITS(r->depth_size, 0, 11) + 1) * 8;
	p.nby = ((uint64_t)(r->depth_slice + 1) * 64 + p.nbx - 1) / p.nbx;
	p.mode = BITS(r->z_info, 4, 4);
	p.format = stencil ? COLOR_8 : BITS(r->z_info, 0, 2) == 1 ? COLOR_16 :
	    COLOR_8_8_8_8;
	p.split = BITS(stencil ? r->s_info : r->z_info, 8, 3);
	p.banks = BITS(r->z_info, 12, 2);
	p.bankw = BITS(r->z_info, 16, 2);
	p.bankh = BITS(r->z_info, 20, 2);
	p.aspect = BITS(r->z_info, 24, 2);
	p.samples = 1;
	if (!fields_ok(&p))
		return (no(r, i, "a depth picture of a wrong layout"));
	if (!measure(r->card, &p)) {
		/* (Linux: old programs align stencil as if of 4 bytes. But the
		 * size it then goes by isn't looked at there; here it is.) */
		q = p;
		q.format = COLOR_8_8_8_8;
		if (!stencil || !measure(r->card, &q))
			return (no(r, i, "a depth picture of a wrong size"));
	}
	if (!fits(r, i, &p, stencil ? &r->s_read : &r->z_read, layers) ||
	    !fits(r, i, &p, stencil ? &r->s_write : &r->z_write, layers))
		return (false);
	return (BITS(r->z_info, 29, 1) == 0 || htile_ok(r, i, p.nbx, p.nby));
}

static uint64_t
smaller(uint64_t size, uint32_t level)
{

	return (size >> level > 0 ? size >> level : 1);
}

static uint64_t
up(uint64_t v, uint64_t to)
{

	return ((v + to - 1) / to * to);
}

/* The eight words at i, and its buffers: the largest, and the rest. */
static bool
texture_ok(struct reader *r, uint32_t i, const struct xr_cs_buf *b,
    const struct xr_cs_buf *mips)
{
	const uint32_t *w = &r->w[i], dim = BITS(w[0], 0, 3);
	const uint64_t width = BITS(w[0], 18, 14) + 1;
	const uint64_t height = BITS(w[1], 0, 14) + 1;
	uint64_t depth = dim == 2 ? BITS(w[1], 14, 13) + 1 : 1, layers;
	uint32_t levels = BITS(w[5], 0, 4), k;
	const struct format *f;
	struct where at;
	struct picture p;

	memset(&p, 0, sizeof(p));
	p.format = BITS(w[7], 0, 6);
	if (p.format >= COUNT(formats) || formats[p.format].w == 0)
		return (no(r, i + 7, "a texture of no known format"));
	f = &formats[p.format];
	layers = dim == 2 ? depth : BITS(w[5], 17, 13) + 1;
	p.samples = 1;
	if (dim >= 6) {			/* of several samples a pixel */
		if (levels > 3)
			return (no(r, i + 5, "a texture of too many samples"));
		p.samples = 1u << levels;
		levels = 0;
	}
	p.nbx = ((BITS(w[0], 6, 12) + 1) * 8 + f->w - 1) / f->w;
	p.nby = (height + f->h - 1) / f->h;
	p.mode = w[1] >> 28;
	p.split = w[6] >> 29;
	p.aspect = BITS(w[7], 6, 2);
	p.bankw = BITS(w[7], 8, 2);
	p.bankh = BITS(w[7], 10, 2);
	p.banks = BITS(w[7], 16, 2);
	if (!fields_ok(&p))
		return (no(r, i, "a texture of a wrong layout"));
	(void)measure(r->card, &p);
	p.nby = up(p.nby, p.halign);
	if (!measure(r->card, &p))
		return (no(r, i, "a texture of a wrong size"));
	at.buf = b;
	at.off = (uint64_t)w[2] << 8;
	if (!fits(r, i + 2, &p, &at, layers))
		return (false);
	at.buf = mips;
	at.off = (uint64_t)w[3] << 8;
	if (mips == NULL)
		return (levels == 0 || no(r, i + 3, "no buffer"));
	if (!within(mips, at.off, 0))
		return (no(r, i + 3, "past the end of its buffer"));
	if (p.samples == 1 && at.off % p.base_align != 0)
		return (no(r, i + 3, "a picture that isn't aligned"));
	for (k = 1; k <= levels; k++) {
		p.nbx = (smaller(width, k) + f->w - 1) / f->w;
		p.nby = (smaller(height, k) + f->h - 1) / f->h;
		if (p.mode == TILED_2D) {
			if (p.nbx < p.palign || p.nby < p.halign)
				p.mode = TILED_1D;
			(void)measure(r->card, &p);
		}
		p.nbx = up(p.nbx, p.palign);
		p.nby = up(p.nby, p.halign);
		if (!measure(r->card, &p))
			return (no(r, i, "a texture of a wrong size"));
		at.off += p.layer * (dim == 2 ? smaller(depth, k) : layers);
		if (!within(mips, at.off, 0))
			return (no(r, i + 3, "a texture larger than its buffer"));
	}
	return (true);
}

/* ── Before something is drawn ───────────────────────────────────────── */

static bool
ready(struct reader *r, uint32_t i)
{
	uint32_t k, n, used = 0;

	if (!r->dirty)
		return (true);
	for (k = 0; k < RINGS; k++)
		if (r->ring_size[k] != 0 && (r->ring[k].buf == NULL ||
		    !within(r->ring[k].buf, r->ring[k].off, r->ring_size[k])))
			return (no(r, i, "a ring larger than its buffer"));
	for (k = 0; k < KINDS; k++)
		for (n = 0; n < 16; n++)
			if ((r->constants_set[k] >> n & 1) != 0 &&
			    (r->constant[k][n].buf == NULL ||
			    !within(r->constant[k][n].buf, r->constant[k][n].off,
			    r->constant_size[k][n])))
				return (no(r, i,
				    "constants larger than their buffer"));
	for (k = 0; k < 4; k++)
		if ((r->so_config >> k & 1) != 0)
			used |= BITS(r->so_buffers, k * 4, 4);
	for (k = 0; k < 4; k++)
		if ((used >> k & 1) != 0 && (r->so[k].buf == NULL ||
		    !within(r->so[k].buf, r->so[k].off, r->so_size[k])))
			return (no(r, i, "vertices written past their buffer"));
	if (r->draws_nothing)
		return (true);		/* (looked at again after that) */
	for (k = 0; k < 8; k++)
		if (BITS(r->cb[k].info, 2, 6) != 0 &&
		    BITS(r->target_mask, k * 4, 4) != 0 &&
		    !color_ok(r, i, &r->cb[k]))
			return (false);
	/* (To the last four, only shaders write.) */
	for (k = 0; k < 12; k++)
		if (BITS(r->cb[k].info, 2, 6) != 0 &&
		    (k >= 8 || BITS(r->cb[k].info, 26, 1) != 0) &&
		    !written_ok(r, i, &r->cb[k]))
			return (false);
	if (BITS(r->s_info, 0, 1) != 0 && (r->depth_control & 1) != 0 &&
	    !depth_ok(r, i, true))
		return (false);
	if (BITS(r->z_info, 0, 2) != 0 && (r->depth_control & 2) != 0 &&
	    !depth_ok(r, i, false))
		return (false);
	for (k = 0; k < 12; k++)
		r->cb[k].dim_at = 0;
	r->dirty = false;
	return (true);
}

/* ── Registers ───────────────────────────────────────────────────────── */

static bool
in(const uint32_t (*ranges)[2], size_t n, uint32_t reg)
{
	size_t lo = 0, mid;

	while (lo < n) {
		mid = (lo + n) / 2;
		if (reg > ranges[mid][1])
			lo = mid + 1;
		else if (reg < ranges[mid][0])
			n = mid;
		else
			return (true);
	}
	return (false);
}

/* Among the sixteen of a kind: which. */
static bool
of_sixteen(const uint32_t *starts, uint32_t reg, uint32_t *kind, uint32_t *n)
{

	for (*kind = 0; *kind < KINDS; ++*kind)
		if (reg >= starts[*kind] && reg < starts[*kind] + 64) {
			*n = (reg - starts[*kind]) / 4;
			return (true);
		}
	return (false);
}

/* Nothing here goes by its value, and it has no address in it. */
static bool
is_plain(uint32_t reg)
{
	uint32_t k, n;

	return (in(plain, COUNT(plain), reg) && reg != VGT_INDEX_TYPE &&
	    reg != SQ_CONST_MEM_BASE && reg != SX_MEMORY_EXPORT_SIZE &&
	    !of_sixteen(const_sizes, reg, &k, &n));
}

static bool
target_reg(struct reader *r, uint32_t i, uint32_t reg, bool *known)
{
	struct target *c;
	const uint32_t v = r->w[i];
	uint32_t n, part;

	*known = true;
	if (reg >= CB_COLOR0 && reg < CB_COLOR0 + 8 * 0x3c) {
		n = (reg - CB_COLOR0) / 0x3c;
		part = (reg - CB_COLOR0) % 0x3c;
	} else if (reg >= CB_COLOR8 && reg < CB_COLOR8 + 4 * 0x1c) {
		n = 8 + (reg - CB_COLOR8) / 0x1c;
		part = (reg - CB_COLOR8) % 0x1c;
	} else {
		*known = false;
		return (true);
	}
	c = &r->cb[n];
	switch (part) {
	case CB_BASE:
		return (base(r, i, &c->base));
	case CB_PITCH:
		c->pitch = v;
		return (true);
	case CB_SLICE:
		c->slice = v;
		return (true);
	case CB_VIEW:
		c->view = v;
		return (true);
	case CB_INFO:
		c->info = v;
		return (true);
	case CB_ATTRIB:
		c->attrib = v;
		return (buffer(r) != NULL || no(r, i, "no buffer"));
	case CB_DIM:
		c->dim = v;
		c->dim_at = i;
		return (true);
	case CB_CMASK:
	case CB_FMASK:
		return (base(r, i, NULL));
	case CB_CMASK_SLICE:
	case CB_FMASK_SLICE:
		return (true);
	default:
		*known = false;		/* (what it's cleared to) */
		return (true);
	}
}

static bool
set_reg(struct reader *r, uint32_t i, uint32_t reg)
{
	const uint32_t v = r->w[i];
	uint32_t k, n;
	bool known, ok;

	r->use = reg;

	ok = target_reg(r, i, reg, &known);
	if (known) {
		r->dirty = true;
		return (ok);
	}
	if (is_plain(reg) || in(items, COUNT(items), reg))
		return (true);
	switch (reg) {
	case CB_SHADER_MASK:
	case PA_SC_AA_CONFIG:
	case VGT_TF_RING_SIZE:	/* (where it begins can't be set) */
		return (true);
	case VGT_INDEX_TYPE:
		r->index_bytes = (v & 3) == 0 ? 2 : 4;
		return (true);
	case SQ_CONST_MEM_BASE:
	case SX_MEMORY_EXPORT_BASE:
	case SX_MEMORY_EXPORT_SIZE:	/* (nobody is known to use it) */
		return (v == 0 || no(r, i, "memory only the driver may name"));
	case CP_COHER_BASE:
	case DB_HTILE_DATA_BASE:
		r->dirty = true;
		return (base(r, i, reg == CP_COHER_BASE ? NULL : &r->htile));
	default:
		break;
	}
	r->dirty = true;
	switch (reg) {
	case DB_DEPTH_CONTROL:
		r->depth_control = v;
		return (true);
	case DB_DEPTH_VIEW:
		r->depth_view = v;
		return (true);
	case DB_DEPTH_SIZE:
		r->depth_size = v;
		return (true);
	case DB_DEPTH_SLICE:
		r->depth_slice = v;
		return (true);
	case DB_Z_INFO:
		r->z_info = v;
		return (true);
	case DB_STENCIL_INFO:
		r->s_info = v;
		return (true);
	case DB_Z_READ_BASE:
		return (base(r, i, &r->z_read));
	case DB_Z_WRITE_BASE:
		return (base(r, i, &r->z_write));
	case DB_STENCIL_READ_BASE:
		return (base(r, i, &r->s_read));
	case DB_STENCIL_WRITE_BASE:
		return (base(r, i, &r->s_write));
	case DB_HTILE_SURFACE:
		r->htile_surface = v;
		r->w[i] |= 3;		/* of 8x8 */
		return (true);
	case CB_TARGET_MASK:
		r->target_mask = v;
		return (true);
	case SX_MISC:
		r->draws_nothing = (v & 1) != 0;
		return (true);
	case STRMOUT_CONFIG:
		r->so_config = v;
		return (true);
	case STRMOUT_BUFFER_CONFIG:
		r->so_buffers = v;
		return (true);
	default:
		break;
	}
	for (k = 0; k < 4; k++) {
		if (reg == STRMOUT_SIZE_0 + k * 16) {
			r->so_size[k] = (uint64_t)v * 4;
			return (true);
		}
		if (reg == STRMOUT_SIZE_0 + 8 + k * 16)
			return (base(r, i, &r->so[k]));
	}
	for (k = 0; k < RINGS; k++) {
		if (reg == ring_regs[k])
			return (base(r, i, &r->ring[k]));
		if (reg == ring_regs[k] + 4) {
			r->ring_size[k] = (uint64_t)v << 8;
			return (true);
		}
	}
	for (k = 0; k < COUNT(programs); k++)
		if (reg == programs[k])
			return (base(r, i, NULL));
	if (reg >= CB_IMMED0_BASE && reg < CB_IMMED0_BASE + 12 * 4)
		return (base(r, i, NULL));
	if (of_sixteen(const_bases, reg, &k, &n))
		return (base(r, i, &r->constant[k][n]));
	if (of_sixteen(const_sizes, reg, &k, &n)) {
		r->constant_size[k][n] = (uint64_t)v << 8;
		r->constants_set[k] &= ~(1u << n);
		if (v != 0)
			r->constants_set[k] |= 1u << n;
		return (true);
	}
	return (no(r, i, "a register programs may not set"));
}

/* The registers a packet with n words from i on sets: from and to are a
 * space's. False: outside it. */
static bool
space(struct reader *r, uint32_t i, uint32_t n, uint32_t from, uint32_t to,
    uint32_t *first)
{
	const uint64_t reg = from + (uint64_t)r->w[i] * 4;

	*first = (uint32_t)reg;
	if (n < 1 || reg >= to || reg + (uint64_t)(n - 1) * 4 > to)
		return (no(r, i, "registers outside their space"));
	return (true);
}

/* ── Packets ─────────────────────────────────────────────────────────── */

static bool
resources(struct reader *r, uint32_t i, uint32_t n)
{
	const struct xr_cs_buf *b, *mips;
	uint64_t at, size;
	uint32_t first;
	uint32_t *w;

	if (!space(r, i, n, RESOURCE_START, RESOURCE_END, &first))
		return (false);
	if ((n - 1) % 8 != 0)
		return (no(r, i, "half a resource"));
	for (i++, n--; n != 0; n -= 8, i += 8) {
		w = &r->w[i];
		r->use = XR_CS_USE_RESOURCE | w[7] >> 30;
		if ((b = buffer(r)) == NULL)
			return (no(r, i, "no buffer"));
		if (w[7] >> 30 == 2) {		/* a texture */
			/* One of several samples need not have the second:
			 * where it says how they are packed. */
			if (BITS(w[0], 0, 3) >= 6 && w[3] == 0 &&
			    (r->next >= r->count || (r->w[r->next] &
			    0xc000ff00) != PKT3(NOP, 0)))
				mips = NULL;
			else if ((mips = buffer(r)) == NULL)
				return (no(r, i, "no buffer"));
			if (!texture_ok(r, i, b, mips))
				return (false);
			w[2] += (uint32_t)(b->at >> 8);
			if (mips != NULL)
				w[3] += (uint32_t)(mips->at >> 8);
		} else if (w[7] >> 30 == 3) {	/* a buffer */
			at = w[0] | (uint64_t)(w[2] & 0xff) << 32;
			size = (uint64_t)w[1] + 1;
			/* As Linux, not refused: programs do draw with buffers
			 * that end too early. The card minds the size. */
			if (at >= b->size)
				at = size = 0;
			else if (size > b->size - at)
				size = b->size - at;
			w[1] = size == 0 ? 0 : (uint32_t)(size - 1);
			at += b->at;
			w[0] = (uint32_t)at;
			w[2] = (w[2] & 0xffffff00) | (uint32_t)(at >> 32 & 0xff);
		} else
			return (no(r, i + 7, "a resource of no known kind"));
	}
	return (true);
}

/* So many indices lie in the buffer they are read from. */
static uint64_t
indices(const struct reader *r)
{

	return (r->index.buf == NULL ? 0 :
	    (r->index.buf->size - r->index.off) / r->index_bytes);
}

/* A drawing with indices of its own buffer. As with buffers of vertices, one
 * that asks for more than there are gets those there are. */
static bool
draw_indices(struct reader *r, uint32_t head, uint32_t i, uint32_t *asked)
{
	const uint64_t room = indices(r);

	if (*asked > room)
		*asked = (uint32_t)room;
	r->index_count = ~0u;		/* (whatever the card makes of it) */
	if (!ready(r, i))
		return (false);
	if (*asked == 0)		/* nothing: not a drawing, then */
		r->w[head] = PKT3(NOP, BITS(r->w[head], 16, 14));
	return (true);
}

/* What an event writes where it is told to; 0: none that does. */
static uint64_t
event_bytes(const struct reader *r, uint32_t event)
{

	switch (event & 0x3f) {
	case 21:	/* pixels passed: 8 of every 16, for each backend */
		return ((r->card->backends - 1) * 16 + 8);
	case 30:	/* the pipeline's statistics: eleven */
		return (11 * 8);
	case 1: case 2: case 3: case 32:	/* of vertices written: two */
		return (2 * 8);
	default:
		return (0);
	}
}

static bool
copy(struct reader *r, uint32_t i)
{
	uint32_t *w = &r->w[i];
	const uint32_t how = w[4], from = BITS(w[1], 29, 2);
	const uint32_t to = BITS(w[1], 20, 2), size = how & 0x1fffff;
	const bool from_regs = (how & 1u << 26) != 0;
	const bool to_regs = (how & 1u << 27) != 0;

	if ((from != 0 || to != 0 || from_regs || to_regs) && size % 4 != 0)
		return (no(r, i + 4, "a copy of parts of words"));
	if (from_regs) {
		if (from != 1)
			return (no(r, i + 1, "a copy from registers"));
	} else {
		if ((how & 1u << 28) != 0 || (from != 0 && from != 2))
			return (no(r, i + 1, "a copy from where it may not"));
		if (from == 0 && !address(r, i, 0, size, NULL, NULL))
			return (false);
	}
	if (to_regs) {
		if (to != 1)
			return (no(r, i + 1, "a copy to registers"));
	} else {
		if ((how & 1u << 29) != 0 || to != 0)
			return (no(r, i + 1, "a copy to where it may not"));
		if (!address(r, i + 2, 0, size, NULL, NULL))
			return (false);
	}
	return (true);
}

static bool
packet(struct reader *r, uint32_t op, uint32_t i, uint32_t n)
{
	uint32_t *w = &r->w[i], reg, k;
	uint64_t size;

	r->use = XR_CS_USE_PACKET | op;

#define WORDS(x) do {							\
	if (n != (x))							\
		return (no(r, i, "a command of a wrong length"));	\
} while (0)
	switch (op) {
	case NOP:
		return (true);
	case CLEAR_STATE:
		/* For drawing it is refused: it would bring back state nobody
		 * has looked at (Linux lets it through; Mesa 24.1 uses it on
		 * later cards only). For compute, where compute is let
		 * through, it is how a program begins (Terakan): the compute
		 * context is then as the kernel's own preamble had it. */
		if (r->compute) {
			WORDS(1);
			return (w[0] == 0 ||
			    no(r, i, "a command programs may not give"));
		}
		return (no(r, i, "a command programs may not give"));
	case CONTEXT_CONTROL:
		WORDS(2);
		/* (Other bits have it load registers from memory.) */
		return ((w[0] == 0x80000000 && w[1] == 0x80000000) ||
		    no(r, i, "a command programs may not give"));
	case NUM_INSTANCES:
	case PFP_SYNC_ME:
		WORDS(1);
		return (true);
	case INDEX_TYPE:
		WORDS(1);
		r->index_bytes = (w[0] & 3) == 0 ? 2 : 4;
		return (true);
	case SET_PREDICATION:
		WORDS(2);
		k = BITS(w[1], 16, 3);
		if (k > 2)
			return (no(r, i + 1, "no such condition"));
		/* (The card reads a count from before and one from after, for each backend.) */
		return (k == 0 || address(r, i, 0xf, r->card->backends * 16, NULL, NULL));
	case INDEX_BASE:
		WORDS(2);
		return (address(r, i, 0, 0, &r->index.buf, &r->index.off));
	case INDEX_BUFFER_SIZE:
		WORDS(1);
		r->index_count = w[0];		/* (looked at when used) */
		return (true);
	case DRAW_INDEX:
		WORDS(4);
		return (address(r, i, 0, 0, &r->index.buf, &r->index.off) &&
		    draw_indices(r, i - 1, i, &w[2]));
	case DRAW_INDEX_2:
		WORDS(5);
		return (address(r, i + 1, 0, 0, &r->index.buf, &r->index.off) &&
		    draw_indices(r, i - 1, i, &w[0]));
	case DRAW_INDEX_AUTO:
		WORDS(2);
		return (ready(r, i));
	case DRAW_INDEX_MULTI_AUTO:
		WORDS(3);
		return (ready(r, i));
	case DRAW_INDEX_IMMD:
		if (n < 3)
			return (no(r, i, "a command of a wrong length"));
		return (ready(r, i));
	case DRAW_INDEX_OFFSET:
	case DRAW_INDEX_OFFSET_2:
		WORDS(op == DRAW_INDEX_OFFSET ? 3 : 4);
		if ((op == DRAW_INDEX_OFFSET ? r->index_count : w[0]) >
		    indices(r))
			return (no(r, i, "indices past the end of their buffer"));
		return (ready(r, i));
	case SET_BASE: {
		const struct xr_cs_buf *b;

		WORDS(3);
		if (w[0] != 1 || (b = buffer(r)) == NULL)
			return (no(r, i, "no buffer"));
		r->indirect_size = b->size;
		w[1] = (uint32_t)b->at;
		w[2] = (uint32_t)(b->at >> 32) & 0xff;
		return (true);
	}
	case DRAW_INDIRECT:
	case DRAW_INDEX_INDIRECT:
		WORDS(2);
		size = op == DRAW_INDIRECT ? 16 : 20;
		if (w[0] + size > r->indirect_size)
			return (no(r, i, "past the end of its buffer"));
		if (op == DRAW_INDEX_INDIRECT && r->index_count > indices(r))
			return (no(r, i, "indices past the end of their buffer"));
		return (ready(r, i));
	case DISPATCH_DIRECT:
		WORDS(4);
		return (ready(r, i));
	case DISPATCH_INDIRECT: {
		const struct xr_cs_buf *b;

		WORDS(2);
		if ((b = buffer(r)) == NULL)
			return (no(r, i, "no buffer"));
		/* (It has 32 bits for the address.) */
		if (!within(b, w[0], 12) || (b->at + w[0]) >> 32 != 0)
			return (no(r, i, "past the end of its buffer"));
		w[0] += (uint32_t)b->at;
		return (ready(r, i));
	}
	case WAIT_REG_MEM:
		WORDS(6);
		if ((w[0] & 0x10) != 0)
			return (address(r, i + 1, 3, 4, NULL, NULL));
		return ((w[0] & 0x100) == 0 ||
		    no(r, i, "a wait that can't be"));
	case CP_DMA:
		WORDS(5);
		return (copy(r, i));
	case SURFACE_SYNC: {
		const struct xr_cs_buf *b;

		WORDS(4);
		if (w[1] == 0xffffffff && w[2] == 0)
			return (true);		/* everything */
		if ((b = buffer(r)) == NULL)
			return (no(r, i, "no buffer"));
		w[2] += (uint32_t)(b->at >> 8);
		return (true);
	}
	case EVENT_WRITE:
		if (n != 1 && n != 3)
			return (no(r, i, "a command of a wrong length"));
		if (n == 1)
			return (true);
		size = event_bytes(r, w[0]);
		if (size == 0)
			return (no(r, i, "an event that writes nothing"));
		return (address(r, i + 1, 7, size, NULL, NULL));
	case EVENT_WRITE_EOP:
		WORDS(5);
		return (address(r, i + 1, 3, w[2] >> 29 == 1 ? 4 : 8, NULL,
		    NULL));
	case EVENT_WRITE_EOS:
		WORDS(4);
		/* (1: so many words of the card's own shared memory.) */
		return (address(r, i + 1, 3, w[2] >> 29 == 1 ?
		    (uint64_t)(w[3] >> 16) * 4 : 4, NULL, NULL));
	case SET_CONFIG_REG:
	case SET_CONTEXT_REG:
		if (!space(r, i, n, op == SET_CONFIG_REG ? CONFIG_START :
		    CONTEXT_START, op == SET_CONFIG_REG ? CONFIG_END :
		    CONTEXT_END, &reg))
			return (false);
		for (k = 1; k < n; k++, reg += 4)
			if (!set_reg(r, i + k, reg))
				return (false);
		return (true);
	case SET_RESOURCE:
		return (resources(r, i, n));
	case SET_BOOL_CONST:
		return (space(r, i, n, 0x3a500, 0x3a518, &reg));
	case SET_LOOP_CONST:
		return (space(r, i, n, 0x3a200, 0x3a500, &reg));
	case SET_CTL_CONST:
		return (space(r, i, n, 0x3cff0, 0x3ff0c, &reg));
	case SET_SAMPLER:
		return ((n % 3 == 1 || no(r, i, "half a sampler")) &&
		    space(r, i, n, 0x3c000, 0x3c600, &reg));
	case STRMOUT_BUFFER_UPDATE:
		WORDS(5);
		if ((w[0] & 1) != 0 && !address(r, i + 1, 0, 4, NULL, NULL))
			return (false);
		return (BITS(w[0], 1, 2) != 2 ||
		    address(r, i + 3, 0, 4, NULL, NULL));
	case MEM_WRITE:
		WORDS(4);
		if ((w[0] & 7) != 0)
			return (no(r, i, "an address that isn't aligned"));
		return (address(r, i, 0, 8, NULL, NULL));
	case COPY_DW:
		WORDS(5);
		if ((w[0] & 1) != 0 ? !address(r, i + 1, 0, 4, NULL, NULL) :
		    w[1] > 0xffff || !is_plain(w[1] << 2))
			return (r->why->what != NULL ? false :
			    no(r, i + 1, "a register programs may not read"));
		if ((w[0] & 2) != 0 ? !address(r, i + 3, 0, 4, NULL, NULL) :
		    w[3] > 0xffff || !is_plain(w[3] << 2))
			return (r->why->what != NULL ? false :
			    no(r, i + 3, "a register programs may not set"));
		return (true);
	case SET_APPEND_CNT:
		WORDS(3);
		reg = (GDS_APPEND_COUNT_0 - CONTEXT_START) / 4;
		if (w[0] >> 16 < reg || w[0] >> 16 > reg + 11)
			return (no(r, i, "a register programs may not set"));
		if (BITS(w[0], 0, 2) != 3)	/* from memory, only */
			return (no(r, i, "a counter from where it may not"));
		return (address(r, i + 1, 3, 4, NULL, NULL));
	default:
		return (no(r, i, "a command programs may not give"));
	}
#undef WORDS
}

bool
xr_cs_check(uint32_t *words, uint32_t count, const struct xr_cs_buf *bufs,
    uint32_t nbufs, const struct xr_cs_card *card, struct xr_cs_why *why)
{
	struct reader r;
	uint32_t i, n, k;

	memset(&r, 0, sizeof(r));
	memset(why, 0, sizeof(*why));
	r.w = words;
	r.count = count;
	r.bufs = bufs;
	r.nbufs = nbufs;
	r.card = card;
	r.why = why;
	r.target_mask = ~0u;
	r.depth_control = ~0u;
	r.index_bytes = 4;
	r.index_count = ~0u;
	r.dirty = true;
	for (k = 0; k < 12; k++)
		r.cb[k].view = r.cb[k].dim = ~0u;
	for (i = 0; i < count; i = r.next) {
		r.next = i + 1;
		if (words[i] >> 30 == 2)	/* nothing, of one word */
			continue;
		if (words[i] >> 30 != 3)
			return (no(&r, i, "a word that is no command"));
		n = BITS(words[i], 16, 14) + 1;
		if (n >= count - i)
			return (no(&r, i, "a command that doesn't end"));
		r.next = i + 1 + n;
		r.op = BITS(words[i], 8, 8);
		r.compute = (words[i] & 2) != 0;
		if ((r.compute || r.op == DISPATCH_DIRECT ||
		    r.op == DISPATCH_INDIRECT) && !card->compute)
			return (no(&r, i, "compute, which is not let through"));
		if (!packet(&r, BITS(words[i], 8, 8), i + 1, n))
			return (false);
	}
	return (true);
}

/* ── What was before ─────────────────────────────────────────────────── */

static uint32_t *
zeros(uint32_t *w, uint32_t reg, uint32_t n)
{
	const bool config = reg < CONTEXT_START;

	*w++ = PKT3(config ? SET_CONFIG_REG : SET_CONTEXT_REG, n);
	*w++ = (reg - (config ? CONFIG_START : CONTEXT_START)) / 4;
	memset(w, 0, n * 4);
	return (w + n);
}

uint32_t
xr_cs_clean(uint32_t *words, bool all, const uint32_t *sq)
{
	uint32_t *w = words;
	uint32_t k, n, at;

	*w++ = PKT3(CONTEXT_CONTROL, 1);
	*w++ = 0x80000000;
	*w++ = 0x80000000;
	/* Some of these are not kept for each drawing: none may be going on. */
	*w++ = PKT3(EVENT_WRITE, 0);
	*w++ = 0x10 | 4 << 8;		/* PS_PARTIAL_FLUSH */
	*w++ = PKT3(SET_CONFIG_REG, 1);
	*w++ = (WAIT_UNTIL - CONFIG_START) / 4;
	*w++ = 1u << 15;		/* the 3D engine is idle */
	*w++ = PKT3(SET_CONFIG_REG, 1);
	*w++ = (GRBM_GFX_INDEX - CONFIG_START) / 4;
	*w++ = 3u << 30;		/* registers of all its parts */
	for (k = 0; k < 8; k++)
		w = zeros(w, CB_COLOR0 + k * 0x3c + CB_INFO, 1);
	for (k = 0; k < 4; k++)
		w = zeros(w, CB_COLOR8 + k * 0x1c + CB_INFO, 1);
	w = zeros(w, DB_Z_INFO, 2);
	w = zeros(w, STRMOUT_CONFIG, 2);
	w = zeros(w, SX_MISC, 1);
	for (k = 0; k < RINGS; k++)
		w = zeros(w, ring_regs[k] + 4, 1);
	for (k = 0; k < KINDS; k++)
		w = zeros(w, const_sizes[k], 16);
	for (k = 0; k < COUNT(programs); k++)
		w = zeros(w, programs[k], 1);
	if (all && sq != NULL) {
		/* (The engine is idle: the wait above.) */
		*w++ = PKT3(SET_CONFIG_REG, XR_CS_SQ_WORDS);
		*w++ = (SQ_THREADS - CONFIG_START) / 4;
		memcpy(w, sq, XR_CS_SQ_WORDS * 4);
		w += XR_CS_SQ_WORDS;
	}
	if (all) {
		/* 1024 resources; those of 8 words of 0 are none. */
		for (at = 0; at < (RESOURCE_END - RESOURCE_START) / 4; at += n) {
			n = 2048;
			*w++ = PKT3(SET_RESOURCE, n);
			*w++ = at;
			memset(w, 0, n * 4);
			w += n;
		}
	}
	return ((uint32_t)(w - words));
}
