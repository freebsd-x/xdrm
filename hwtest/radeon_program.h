/*
 * A program that draws with xdrm_radeon's ioctls, as Mesa would: used by
 * radeon-draw.c on a real card and by xr_run_test.cc on the one made up.
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The FreeBSD-X Project
 *
 * A rectangle and a triangle, from a texture in the machine's memory into a
 * picture on the card, which is then copied back and looked at. The shaders
 * and the state are the driver's own try's (xr_cp_state.h).
 */
#ifndef RADEON_PROGRAM_H
#define RADEON_PROGRAM_H

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "xr_cp_state.h"

#define RP_PIC		256u
#define RP_PIC_BYTES	(RP_PIC * RP_PIC * 4)
#define RP_WORDS	2048u

enum { RP_TEXTURE, RP_PICTURE, RP_BACK, RP_THINGS, RP_BUFS };
/* In RP_THINGS: */
enum { RP_VS = 0, RP_PS = 1024, RP_VERTICES = 2048, RP_NEVER = 4096 };

struct rp {
	int fd;
	int (*io)(int fd, unsigned long req, void *arg);	/* 0 or errno */
	void *(*map)(int fd, uint64_t offset, size_t size);
	uint32_t handle[RP_BUFS];
	uint32_t *p[RP_BUFS];		/* (not of RP_PICTURE) */
	uint32_t w[RP_WORDS], n;
};

/* ── Commands ────────────────────────────────────────────────────────── */

static inline void rp_put(struct rp *r, uint32_t v) { r->w[r->n++] = v; }
static inline void
rp_op(struct rp *r, uint32_t op, uint32_t n)
{

	rp_put(r, 3u << 30 | (n - 1) << 16 | op << 8);
}
static inline void
rp_buf(struct rp *r, uint32_t which)
{

	rp_op(r, 0x10, 1);
	rp_put(r, which * 4);
}
static inline void
rp_reg(struct rp *r, uint32_t reg, uint32_t v)
{
	const bool config = reg < 0x28000;

	rp_op(r, config ? 0x68 : 0x69, 2);
	rp_put(r, (reg - (config ? 0x8000 : 0x28000)) / 4);
	rp_put(r, v);
}
static inline void
rp_sync(struct rp *r, uint32_t what)
{

	rp_op(r, 0x43, 4);
	rp_put(r, what);
	rp_put(r, 0xffffffff);
	rp_put(r, 0);
	rp_put(r, 10);
}
static inline void
rp_copy(struct rp *r, uint32_t from, uint32_t to, uint32_t bytes)
{

	rp_reg(r, 0x8040, 1u << 15);		/* what was drawn, first */
	rp_op(r, 0x41, 5);
	rp_put(r, 0);
	rp_put(r, 1u << 31);
	rp_put(r, 0);
	rp_put(r, 0);
	rp_put(r, bytes);
	rp_buf(r, from);
	rp_buf(r, to);
	rp_reg(r, 0x8040, 1u << 8);		/* the copy, too */
}

/* A context as it is when nothing was said: but for addresses, of which a
 * program can't say "none". */
static inline void
rp_defaults(struct rp *r)
{
	const uint32_t *s = xr_cp_default_state;
	uint32_t i = 0, k, n, reg;

	while (i < XR_CP_DEFAULT_STATE_WORDS) {
		n = s[i] >> 16 & 0x3fff;
		if ((s[i] >> 8 & 0xff) != 0x69) {
			for (k = 0; k < n + 2; k++)
				rp_put(r, s[i + k]);
			i += n + 2;
			continue;
		}
		for (k = 0; k < n; k++) {
			reg = 0x28000 + (s[i + 1] + k) * 4;
			/* DB_HTILE_DATA_BASE, SQ_PGM_START_FS; two that
			 * are the driver's. */
			if (reg != 0x28014 && reg != 0x288a4 &&
			    reg != 0x28c58 && reg != 0x28c5c)
				rp_reg(r, reg, s[i + 2 + k]);
		}
		i += n + 2;
	}
}

static inline void
rp_shapes(struct rp *r)
{
	static const uint32_t shaders[2][5] = {
		{ 0x2885c, RP_VS, 2, 0, 0x28864 }, { 0x28840, RP_PS, 1, 0, 0x28848 } };
	/* Linux's, for a copy (radeon 3.8 evergreen_blit_kms.c). */
	static const uint32_t config[][2] = {
		{ 0x8c00, 0xe4000003 }, { 0x8c04, 93u | 46u << 16 | 4u << 28 },
		{ 0x8c08, 31u | 31u << 16 }, { 0x8c0c, 23u | 23u << 16 },
		{ 0x8c18, 0x14141480 }, { 0x8c1c, 20u | 20u << 8 },
		{ 0x8c20, 0x002a002a }, { 0x8c24, 0x002a002a },
		{ 0x8c28, 0x002a002a } };
	uint32_t i;

	rp_op(r, 0x28, 2);
	rp_put(r, 0x80000000);
	rp_put(r, 0x80000000);
	rp_op(r, 0x46, 1);
	rp_put(r, 0x10 | 4 << 8);		/* nothing is being drawn */
	rp_reg(r, 0x8040, 1u << 15);
	for (i = 0; i < sizeof(config) / sizeof(config[0]); i++)
		rp_reg(r, config[i][0], config[i][1]);
	rp_defaults(r);
	rp_op(r, 0x6f, 3);
	rp_put(r, 0);
	rp_put(r, 0);
	rp_put(r, 0);
	rp_op(r, 0x6e, 4);			/* the nearest texel */
	rp_put(r, 0);
	rp_put(r, 0x12);
	rp_put(r, 0);
	rp_put(r, 0);
	for (i = 0; i < 2; i++) {
		rp_reg(r, shaders[i][0], shaders[i][1] >> 8);
		rp_buf(r, RP_THINGS);
		rp_reg(r, shaders[i][0] + 4, shaders[i][2]);
		rp_reg(r, shaders[i][0] + 8, 0);
	}
	rp_reg(r, 0x2884c, 2);
	rp_sync(r, 1u << 27 | 1u << 24 | 1u << 23);

	/* The texture; the vertices. */
	rp_op(r, 0x6d, 9);
	rp_put(r, 0);
	rp_put(r, 1u | (RP_PIC / 8 - 1) << 6 | (RP_PIC - 1) << 18);
	rp_put(r, (RP_PIC - 1) | 2u << 28);
	rp_put(r, 0);
	rp_put(r, 0);
	rp_put(r, 1u << 19 | 2u << 22 | 3u << 25);
	rp_put(r, 0);
	rp_put(r, 0);
	rp_put(r, 0x1au | 2u << 30);
	rp_buf(r, RP_TEXTURE);
	rp_buf(r, RP_TEXTURE);
	/* The picture. */
	rp_op(r, 0x69, 8);
	rp_put(r, (0x28c60 - 0x28000) / 4);
	rp_put(r, 0);
	rp_put(r, RP_PIC / 8 - 1);
	rp_put(r, RP_PIC * RP_PIC / 64 - 1);
	rp_put(r, 0);
	rp_put(r, 0x1au << 2 | 1u << 24 | 2u << 8);
	rp_put(r, 0);
	rp_put(r, (RP_PIC - 1) | (RP_PIC - 1) << 16);
	rp_buf(r, RP_PICTURE);
	rp_buf(r, RP_PICTURE);
	rp_reg(r, 0x28030, 0);
	rp_reg(r, 0x28034, RP_PIC | RP_PIC << 16);
	rp_reg(r, 0x28240, 1u << 31);
	rp_reg(r, 0x28244, RP_PIC | RP_PIC << 16);
	rp_reg(r, 0x28204, 1u << 31);
	rp_reg(r, 0x28208, RP_PIC | RP_PIC << 16);
	for (i = 0; i < 2; i++) {
		rp_op(r, 0x6d, 9);
		rp_put(r, 0x580);
		rp_put(r, RP_VERTICES + i * 256);
		rp_put(r, 48 - 1);
		rp_put(r, 16u << 8);
		rp_put(r, 1u << 6 | 2u << 9 | 3u << 12);
		rp_put(r, 0);
		rp_put(r, 0);
		rp_put(r, 0);
		rp_put(r, 3u << 30);
		rp_buf(r, RP_THINGS);
		rp_reg(r, 0x8958, i == 0 ? 0x11 : 4);	/* rectangle; triangle */
		rp_op(r, 0x2a, 1);
		rp_put(r, 0);
		rp_op(r, 0x2f, 1);
		rp_put(r, 1);
		rp_op(r, 0x2d, 2);
		rp_put(r, 3);
		rp_put(r, 2);
	}
	rp_op(r, 0x46, 1);
	rp_put(r, 0x10 | 4 << 8);
	rp_sync(r, 1u << 25 | 1u << 6);		/* out of the card's cache */
}

/* ── The ioctls ──────────────────────────────────────────────────────── */

/* Runs what was put. 0 or errno. */
static inline int
rp_run(struct rp *r)
{
	struct drm_radeon_cs_reloc relocs[RP_BUFS];
	struct drm_radeon_cs_chunk chunk[3];
	struct drm_radeon_cs cs;
	uint32_t flags[2] = { RADEON_CS_KEEP_TILING_FLAGS, RADEON_CS_RING_GFX };
	uint64_t chunks[3];
	uint32_t i;

	memset(relocs, 0, sizeof(relocs));
	for (i = 0; i < RP_BUFS; i++) {
		relocs[i].handle = r->handle[i];
		relocs[i].read_domains = i == RP_PICTURE ?
		    RADEON_GEM_DOMAIN_VRAM : RADEON_GEM_DOMAIN_GTT;
	}
	relocs[RP_PICTURE].write_domain = RADEON_GEM_DOMAIN_VRAM;
	relocs[RP_BACK].write_domain = RADEON_GEM_DOMAIN_GTT;
	memset(chunk, 0, sizeof(chunk));
	chunk[0].chunk_id = RADEON_CHUNK_ID_IB;
	chunk[0].length_dw = r->n;
	chunk[0].chunk_data = (uint64_t)(uintptr_t)r->w;
	chunk[1].chunk_id = RADEON_CHUNK_ID_RELOCS;
	chunk[1].length_dw = sizeof(relocs) / 4;
	chunk[1].chunk_data = (uint64_t)(uintptr_t)relocs;
	chunk[2].chunk_id = RADEON_CHUNK_ID_FLAGS;
	chunk[2].length_dw = 2;
	chunk[2].chunk_data = (uint64_t)(uintptr_t)flags;
	for (i = 0; i < 3; i++)
		chunks[i] = (uint64_t)(uintptr_t)&chunk[i];
	memset(&cs, 0, sizeof(cs));
	cs.num_chunks = 3;
	cs.chunks = (uint64_t)(uintptr_t)chunks;
	r->n = 0;
	return (r->io(r->fd, DRM_IOCTL_RADEON_CS, &cs));
}

static inline int
rp_wait(struct rp *r, uint32_t which)
{
	struct drm_radeon_gem_wait_idle w;

	memset(&w, 0, sizeof(w));
	w.handle = r->handle[which];
	return (r->io(r->fd, DRM_IOCTL_RADEON_GEM_WAIT_IDLE, &w));
}

/* ── What is drawn ───────────────────────────────────────────────────── */

/* Which word a pixel is: tiles of 8x8, in them blocks of 4x2 (xr_cp.c). */
static inline uint32_t
rp_at(uint32_t x, uint32_t y)
{

	return ((y / 8 * (RP_PIC / 8) + x / 8) * 64 + ((x & 3) | (y & 1) << 2 |
	    (x & 4) << 1 | (y & 6) << 3));
}
static inline uint32_t rp_texel(uint32_t x, uint32_t y) { return (0xff000000u | (x ^ 0x35) << 16 | y << 8 | ((x + y) & 0xff)); }
static inline uint32_t rp_ground(uint32_t x, uint32_t y) { return (0x00330000u | y << 8 | x); }

static inline uint32_t
rp_float(uint32_t n)
{
	float f = (float)n;
	uint32_t v;

	memcpy(&v, &f, 4);
	return (v);
}

static const uint32_t rp_tri[3][2] = { { 152, 128 }, { 244, 160 }, { 176, 244 } };

/* All but the picture, which only the card reaches. 0 or errno. */
static inline int
rp_start(struct rp *r)
{
	static const uint32_t rect[3][2] = { { 16, 24 }, { 16, 120 }, { 144, 120 } };
	uint32_t i, x, y, *v;

	for (i = 0; i < RP_BUFS; i++) {
		struct drm_radeon_gem_create c;
		struct drm_radeon_gem_mmap m;
		int error;

		memset(&c, 0, sizeof(c));
		c.size = i == RP_THINGS ? 8192 : RP_PIC_BYTES;
		c.alignment = 4096;
		c.initial_domain = i == RP_PICTURE ? RADEON_GEM_DOMAIN_VRAM :
		    RADEON_GEM_DOMAIN_GTT;
		if ((error = r->io(r->fd, DRM_IOCTL_RADEON_GEM_CREATE, &c)) != 0)
			return (error);
		r->handle[i] = c.handle;
		if (i == RP_PICTURE)
			continue;
		memset(&m, 0, sizeof(m));
		m.handle = c.handle;
		m.size = c.size;
		if ((error = r->io(r->fd, DRM_IOCTL_RADEON_GEM_MMAP, &m)) != 0)
			return (error);
		r->p[i] = (uint32_t *)r->map(r->fd, m.addr_ptr, c.size);
		if (r->p[i] == NULL)
			return (ENOMEM);
	}
	for (y = 0; y < RP_PIC; y++)
		for (x = 0; x < RP_PIC; x++)
			r->p[RP_TEXTURE][rp_at(x, y)] = rp_texel(x, y);
	memcpy(r->p[RP_THINGS] + RP_VS / 4, xr_cp_vs, XR_CP_VS_WORDS * 4);
	memcpy(r->p[RP_THINGS] + RP_PS / 4, xr_cp_ps, XR_CP_PS_WORDS * 4);
	for (i = 0; i < 3; i++) {
		v = r->p[RP_THINGS] + RP_VERTICES / 4 + i * 4;
		v[0] = rp_float(rect[i][0]);
		v[1] = rp_float(rect[i][1]);
		v[2] = rp_float(rect[i][0] + 59);
		v[3] = rp_float(rect[i][1] + 17);
		v += 64;
		v[0] = rp_float(rp_tri[i][0]);
		v[1] = rp_float(rp_tri[i][1]);
		v[2] = rp_float(rp_tri[i][0] - 93);
		v[3] = rp_float(rp_tri[i][1] - 101);
	}
	return (0);
}

/* The ground on the card, both shapes on it, and all of it back. */
static inline int
rp_draw(struct rp *r)
{
	uint32_t x, y;
	int error;

	if ((error = rp_wait(r, RP_BACK)) != 0)
		return (error);
	for (y = 0; y < RP_PIC; y++)
		for (x = 0; x < RP_PIC; x++)
			r->p[RP_BACK][rp_at(x, y)] = rp_ground(x, y);
	r->n = 0;
	rp_copy(r, RP_BACK, RP_PICTURE, RP_PIC_BYTES);
	if ((error = rp_run(r)) != 0 || (error = rp_wait(r, RP_BACK)) != 0)
		return (error);
	memset(r->p[RP_BACK], 0xa5, RP_PIC_BYTES);
	rp_shapes(r);
	rp_copy(r, RP_PICTURE, RP_BACK, RP_PIC_BYTES);
	if ((error = rp_run(r)) != 0)
		return (error);
	return (rp_wait(r, RP_BACK));
}

/* Pixels that are wrong; *drawn: those of a shape. (Less than 2 pixels from
 * an edge of the triangle, either is right.) */
static inline uint32_t
rp_wrong(const struct rp *r, uint32_t *drawn)
{
	uint32_t x, y, wrong = 0, is, i, j;

	*drawn = 0;
	for (y = 0; y < RP_PIC; y++)
		for (x = 0; x < RP_PIC; x++) {
			bool deep = true, out = false;

			is = r->p[RP_BACK][rp_at(x, y)];
			if (x >= 16 && x < 144 && y >= 24 && y < 120) {
				(*drawn)++;
				wrong += is != rp_texel(x + 59, y + 17);
				continue;
			}
			for (i = 0; i < 3; i++) {
				double ex, ey, e;

				j = (i + 1) % 3;
				ex = (double)rp_tri[j][0] - rp_tri[i][0];
				ey = (double)rp_tri[j][1] - rp_tri[i][1];
				e = ex * (y + 0.5 - rp_tri[i][1]) -
				    ey * (x + 0.5 - rp_tri[i][0]);
				if (e * e < 4 * (ex * ex + ey * ey))
					deep = false;
				else if (e < 0)
					out = true;
			}
			if (out)
				wrong += is != rp_ground(x, y);
			else if (deep) {
				(*drawn)++;
				wrong += is != rp_texel(x - 93, y - 101);
			} else
				wrong += is != rp_ground(x, y) &&
				    is != rp_texel(x - 93, y - 101);
		}
	return (wrong);
}

#endif
