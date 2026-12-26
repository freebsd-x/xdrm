/*
 * What radeon-copy asks of the card's copy engine, through xdrm_radeon's
 * ioctls as Mesa does: so that the tests can ask the same of the made-up
 * card.
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The FreeBSD-X Project
 */
#ifndef RADEON_COPIES_H
#define RADEON_COPIES_H

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <radeon_drm.h>

struct rc {
	int fd;
	int (*io)(int, unsigned long, void *);	/* 0 or an errno */
	void *(*map)(int, uint64_t, size_t);
	double (*now)(void);			/* seconds */
	int failed;
};

struct rc_buf {
	uint32_t handle;
	uint32_t *p;		/* NULL: on the card, not to be looked into */
	uint32_t bytes;
};

static inline int
rc_buf(struct rc *c, struct rc_buf *b, uint32_t bytes, int on_card)
{
	struct drm_radeon_gem_create g;
	struct drm_radeon_gem_mmap m;
	int error;

	memset(&g, 0, sizeof(g));
	g.size = bytes;
	g.alignment = 4096;
	g.initial_domain = on_card ? RADEON_GEM_DOMAIN_VRAM :
	    RADEON_GEM_DOMAIN_GTT;
	if ((error = c->io(c->fd, DRM_IOCTL_RADEON_GEM_CREATE, &g)) != 0)
		return (error);
	b->handle = g.handle;
	b->bytes = bytes;
	b->p = NULL;
	if (on_card)
		return (0);
	memset(&m, 0, sizeof(m));
	m.handle = g.handle;
	m.size = bytes;
	if ((error = c->io(c->fd, DRM_IOCTL_RADEON_GEM_MMAP, &m)) != 0)
		return (error);
	b->p = (uint32_t *)c->map(c->fd, m.addr_ptr, bytes);
	return (b->p == NULL ? ENOMEM : 0);
}

/* A job for the copy engine: each copy in it reads the next buffer of bufs,
 * and writes the one after. */
static inline int
rc_run(struct rc *c, uint32_t *w, uint32_t words, struct rc_buf **bufs,
    uint32_t nbufs)
{
	struct drm_radeon_cs_reloc relocs[32];	/* (no more than that) */
	struct drm_radeon_cs_chunk chunk[3];
	struct drm_radeon_cs cs;
	uint32_t flags[2] = { 0, RADEON_CS_RING_DMA };
	uint64_t chunks[3];
	uint32_t i;

	memset(relocs, 0, sizeof(relocs));
	for (i = 0; i < nbufs; i++) {
		relocs[i].handle = bufs[i]->handle;
		relocs[i].read_domains = relocs[i].write_domain =
		    bufs[i]->p == NULL ? RADEON_GEM_DOMAIN_VRAM :
		    RADEON_GEM_DOMAIN_GTT;
	}
	memset(chunk, 0, sizeof(chunk));
	chunk[0].chunk_id = RADEON_CHUNK_ID_IB;
	chunk[0].length_dw = words;
	chunk[0].chunk_data = (uint64_t)(uintptr_t)w;
	chunk[1].chunk_id = RADEON_CHUNK_ID_RELOCS;
	chunk[1].length_dw = nbufs * 4;
	chunk[1].chunk_data = (uint64_t)(uintptr_t)relocs;
	chunk[2].chunk_id = RADEON_CHUNK_ID_FLAGS;
	chunk[2].length_dw = 2;
	chunk[2].chunk_data = (uint64_t)(uintptr_t)flags;
	for (i = 0; i < 3; i++)
		chunks[i] = (uint64_t)(uintptr_t)&chunk[i];
	memset(&cs, 0, sizeof(cs));
	cs.num_chunks = 3;
	cs.chunks = (uint64_t)(uintptr_t)chunks;
	return (c->io(c->fd, DRM_IOCTL_RADEON_CS, &cs));
}

/* Between buffers: by words (bytes: 0) or by bytes. */
static inline int
rc_plain(struct rc *c, struct rc_buf *from, uint32_t from_at,
    struct rc_buf *to, uint32_t to_at, uint32_t count, int bytes)
{
	uint32_t w[5] = { 3u << 28 | (bytes ? 0x40u : 0u) << 20 | count, to_at,
	    from_at, 0, 0 };
	struct rc_buf *bufs[2] = { from, to };

	return (rc_run(c, w, 5, bufs, 2));
}

/* A picture in tiles, of pixels of 4 bytes: as Mesa describes one. */
struct rc_tiles {
	uint32_t wide, high;	/* pixels */
	uint32_t mode;		/* 2: tiles one after another; 4: spread over
				 * the memory's banks */
	uint32_t banks;		/* 0: 2 of them ... 3: 16 */
};

/* `rows` rows from row y on: into the tiles from rows, or out of them. */
static inline int
rc_tiled(struct rc *c, const struct rc_tiles *t, struct rc_buf *tiles,
    struct rc_buf *rows, uint32_t rows_at, uint32_t y, uint32_t n, int detile)
{
	uint32_t w[9] = {
		3u << 28 | 0x08u << 20 | n * t->wide,
		0,
		(detile ? 1u << 31 : 0) | t->mode << 27 | 2u << 24,
		(t->wide / 8 - 1) | (t->high - 1) << 16,
		t->wide * t->high / 64 - 1,
		0,
		y | (t->mode == 4 ? 4u << 21 | t->banks << 25 : 0),
		rows_at,
		0,
	};
	struct rc_buf *bufs[2] = { detile ? tiles : rows, detile ? rows : tiles };

	return (rc_run(c, w, 9, bufs, 2));
}

static inline void
rc_say(struct rc *c, const char *what, int ok, const char *more)
{

	if (!ok)
		c->failed = 1;
	printf("%s: %s%s%s\n", what, ok ? "ok" : "NOT as it should be",
	    more[0] != 0 ? ", " : "", more);
}

static inline uint32_t
rc_word(uint32_t i)
{

	return (i * 2654435761u ^ 0x5a17c0deu);
}

/* A picture in rows goes into tiles and comes back the same; and a part of
 * it comes back as that part. */
static inline void
rc_round_trip(struct rc *c, const char *what, const struct rc_tiles *t)
{
	const uint32_t pixels = t->wide * t->high, part = 16;
	struct rc_buf rows, tiles, back;
	char more[160] = "";
	uint32_t i, x, y, plain = 0, moved = 0;
	int error;

	if (rc_buf(c, &rows, pixels * 4, 0) != 0 ||
	    rc_buf(c, &tiles, pixels * 4, 0) != 0 ||
	    rc_buf(c, &back, pixels * 4, 0) != 0) {
		rc_say(c, what, 0, "no buffers");
		return;
	}
	for (i = 0; i < pixels; i++)
		rows.p[i] = rc_word(i);
	memset(tiles.p, 0, pixels * 4);
	memset(back.p, 0, pixels * 4);
	if ((error = rc_tiled(c, t, &tiles, &rows, 0, 0, t->high, 0)) != 0 ||
	    (error = rc_tiled(c, t, &tiles, &back, 0, 0, t->high, 1)) != 0) {
		snprintf(more, sizeof(more), "not run: %s", strerror(error));
		rc_say(c, what, 0, more);
		return;
	}
	/* Where the pixels are in the tiles: 8 by 8, one tile after another? */
	for (y = 0; y < t->high; y++)
		for (x = 0; x < t->wide; x++) {
			i = ((y / 8) * (t->wide / 8) + x / 8) * 64 + y % 8 * 8 +
			    x % 8;
			plain += tiles.p[i] == rows.p[y * t->wide + x];
			moved += tiles.p[y * t->wide + x] !=
			    rows.p[y * t->wide + x];
		}
	snprintf(more, sizeof(more), "%u of %u pixels elsewhere in the tiles, "
	    "%u where tiles of 8 by 8 in a row would have them", moved, pixels,
	    plain);
	rc_say(c, what, memcmp(rows.p, back.p, pixels * 4) == 0 && moved != 0,
	    more);
	/* Some rows from the middle: after them nothing is written. */
	memset(back.p, 0, pixels * 4);
	error = rc_tiled(c, t, &tiles, &back, 4096, t->high / 2, part, 1);
	snprintf(more, sizeof(more), "%s", error != 0 ? strerror(error) : "");
	rc_say(c, " and some of its rows", error == 0 && memcmp(back.p + 1024,
	    rows.p + t->high / 2 * t->wide, part * t->wide * 4) == 0 &&
	    back.p[1023] == 0 && back.p[1024 + part * t->wide] == 0, more);
	/* One row more than the picture has; and a picture its buffer is too
	 * small for. Neither may be run. */
	error = rc_tiled(c, t, &tiles, &back, 0, t->high - part + 8, part, 1);
	rc_say(c, " rows past the picture's end are refused", error == EINVAL,
	    error == 0 ? "they were run" : strerror(error));
	{
		struct rc_tiles larger = *t;

		larger.high *= 2;
		error = rc_tiled(c, &larger, &tiles, &back, 0, 0, part, 0);
		rc_say(c, " a picture larger than its buffer is refused",
		    error == EINVAL, error == 0 ? "it was run" :
		    strerror(error));
	}
}

/* All of it. 0: as it should be. */
static inline int
rc_all(struct rc *c)
{
	const uint32_t mb = 1u << 20;
	struct drm_radeon_info info;
	struct rc_buf a, b, card, big[2];
	struct rc_tiles t;
	uint32_t tiling = 0, i, wrong;
	char more[160];
	double from;
	int error;

	c->failed = 0;
	if (rc_buf(c, &a, mb, 0) != 0 || rc_buf(c, &b, mb, 0) != 0 ||
	    rc_buf(c, &card, mb, 1) != 0) {
		printf("no buffers\n");
		return (1);
	}
	for (i = 0; i < mb / 4; i++) {
		a.p[i] = rc_word(i);
		b.p[i] = 0;
	}
	/* By words: all of one into the other. */
	error = rc_plain(c, &a, 0, &b, 0, mb / 4, 0);
	rc_say(c, "a megabyte, by words", error == 0 &&
	    memcmp(a.p, b.p, mb) == 0, error != 0 ? strerror(error) : "");
	/* By bytes, from and to odd places: what is beside stays. */
	memset(b.p, 0, mb);
	error = rc_plain(c, &a, 4097, &b, 8195, 70001, 1);
	rc_say(c, "70001 bytes, from and to odd places", error == 0 &&
	    memcmp((char *)a.p + 4097, (char *)b.p + 8195, 70001) == 0 &&
	    ((char *)b.p)[8194] == 0 && ((char *)b.p)[8195 + 70001] == 0,
	    error != 0 ? strerror(error) : "");
	/* To the card's own memory and back, in one job. */
	{
		uint32_t w[10] = { 3u << 28 | mb / 4, 0, 0, 0, 0,
		    3u << 28 | mb / 4, 0, 0, 0, 0 };
		struct rc_buf *bufs[4] = { &a, &card, &card, &b };

		memset(b.p, 0, mb);
		error = rc_run(c, w, 10, bufs, 4);
		rc_say(c, "to the card's memory and back, in one job",
		    error == 0 && memcmp(a.p, b.p, mb) == 0, error != 0 ?
		    strerror(error) : "");
	}
	/* What reaches outside is not run. */
	memset(b.p, 0, mb);
	error = rc_plain(c, &a, 4, &b, 0, mb / 4, 0);
	rc_say(c, "a word past the end of what is read is refused",
	    error == EINVAL, error == 0 ? "it was run" : strerror(error));
	error = rc_plain(c, &a, 0, &b, 4, mb / 4, 0);
	rc_say(c, "a word past the end of what is written is refused",
	    error == EINVAL, error == 0 ? "it was run" : strerror(error));
	{
		uint32_t w[4] = { 2u << 28 | 1, 0, 0, 0x12345678 };
		struct rc_buf *bufs[2] = { &a, &b };

		error = rc_run(c, w, 4, bufs, 2);
		rc_say(c, "a write of words is refused", error == EINVAL,
		    error == 0 ? "it was run" : strerror(error));
	}
	for (wrong = 0, i = 0; i < mb / 4; i++)
		wrong += b.p[i] != 0;
	rc_say(c, "and nothing of those was written", wrong == 0, "");

	/* Pictures in tiles. */
	memset(&info, 0, sizeof(info));
	info.request = RADEON_INFO_TILING_CONFIG;
	info.value = (uint64_t)(uintptr_t)&tiling;
	(void)c->io(c->fd, DRM_IOCTL_RADEON_INFO, &info);
	t.wide = t.high = 256;
	t.mode = 2;
	/* (The card's answer counts from 4 banks; the command from 2.) */
	t.banks = ((tiling >> 4) & 3) < 2 ? ((tiling >> 4) & 3) + 1 : 3;
	rc_round_trip(c, "256 by 256 into tiles and back", &t);
	t.mode = 4;
	rc_round_trip(c, "the same, spread over the memory's banks", &t);

	/* How fast (16 MB at a time, as 16 copies in a job). */
	if (rc_buf(c, &big[0], 16 * mb, 0) == 0 &&
	    rc_buf(c, &big[1], 16 * mb, 0) == 0) {
		uint32_t w[16 * 5];
		struct rc_buf *bufs[32];

		for (i = 0; i < 4 * mb; i++)
			big[0].p[i] = rc_word(i);
		for (i = 0; i < 16; i++) {
			w[i * 5] = 3u << 28 | mb / 4;
			w[i * 5 + 1] = w[i * 5 + 2] = i * mb;
			w[i * 5 + 3] = w[i * 5 + 4] = 0;
			bufs[i * 2] = &big[0];
			bufs[i * 2 + 1] = &big[1];
		}
		memset(big[1].p, 0, 16 * mb);
		from = c->now();
		for (error = 0, i = 0; i < 8 && error == 0; i++)
			error = rc_run(c, w, 16 * 5, bufs, 32);
		from = c->now() - from;
		snprintf(more, sizeof(more), "8 times in %.1f ms: %.0f MB a "
		    "second", from * 1e3, 8 * 16 / (from > 0 ? from : 1));
		rc_say(c, "16 megabytes", error == 0 &&
		    memcmp(big[0].p, big[1].p, 16 * mb) == 0, more);
	} else
		rc_say(c, "16 megabytes", 0, "no buffers");
	return (c->failed);
}

#endif
