/*
 * xdrm — EDID: what a monitor says about itself.
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The FreeBSD-X Project
 */
#include "xdrm_internal.h"

#define BLOCK	128
#define NEXT	126	/* byte of block 0: how many blocks follow it */

static uint8_t
block_sum(const uint8_t *b)
{
	uint8_t sum = 0;
	unsigned i;

	for (i = 0; i < BLOCK; i++)
		sum += b[i];
	return (sum);
}

size_t
xdrm_edid_fix(uint8_t *edid, size_t len)
{
	static const uint8_t magic[8] = { 0, 255, 255, 255, 255, 255, 255, 0 };
	size_t good = BLOCK, want;

	if (len < BLOCK || memcmp(edid, magic, sizeof(magic)) != 0 ||
	    block_sum(edid) != 0)
		return (0);
	want = ((size_t)edid[NEXT] + 1) * BLOCK;
	while (good < want && good + BLOCK <= len &&
	    block_sum(edid + good) == 0)
		good += BLOCK;
	if (good != want) {	/* promise only what is there */
		uint8_t next = (uint8_t)(good / BLOCK - 1);

		edid[BLOCK - 1] += edid[NEXT] - next;
		edid[NEXT] = next;
	}
	return (good);
}

/* The text of the first display descriptor with this tag. */
static bool
text(const uint8_t *edid, uint8_t tag, char *buf, size_t size)
{
	unsigned at, i, n;

	for (at = 54; at <= 108; at += 18) {
		const uint8_t *d = edid + at;

		if (d[0] != 0 || d[1] != 0 || d[2] != 0 || d[3] != tag)
			continue;
		for (i = 5, n = 0; i < 18 && d[i] != '\n' && n + 1 < size; i++)
			buf[n++] = d[i] >= ' ' && d[i] < 0x7f ? (char)d[i] : '?';
		while (n > 0 && buf[n - 1] == ' ')
			n--;
		buf[n] = '\0';
		if (n > 0)
			return (true);
	}
	return (false);
}

void
xdrm_edid_name(const uint8_t *edid, char *buf, size_t size)
{
	unsigned v = (unsigned)edid[8] << 8 | edid[9];
	char name[14];

	/* A monitor's name; laptop panels often have just some text. */
	if (!text(edid, 0xfc, name, sizeof(name)) &&
	    !text(edid, 0xfe, name, sizeof(name)))
		snprintf(name, sizeof(name), "%04x",
		    (unsigned)edid[11] << 8 | edid[10]);
	snprintf(buf, size, "%c%c%c %s", (int)('@' + ((v >> 10) & 31)),
	    (int)('@' + ((v >> 5) & 31)), (int)('@' + (v & 31)), name);
}

/* ── Modes ───────────────────────────────────────────────────────────── */

static unsigned
hz_of(const struct drm_mode_modeinfo *m)
{
	uint32_t total = (uint32_t)m->htotal * m->vtotal;

	return ((unsigned)(((uint64_t)m->clock * 1000 + total / 2) / total));
}

/* False if there is no room. One that is there already is not added. */
static bool
mode_add(struct drm_mode_modeinfo *out, unsigned *n, unsigned max,
    const struct drm_mode_modeinfo *m)
{
	unsigned i;

	for (i = 0; i < *n; i++)
		if (out[i].hdisplay == m->hdisplay &&
		    out[i].vdisplay == m->vdisplay &&
		    out[i].vrefresh == m->vrefresh)
			return (true);
	if (*n >= max)
		return (false);
	out[(*n)++] = *m;
	return (true);
}

/* A detailed timing, 18 bytes. False: something else, or not for us. */
static bool
detailed(const uint8_t *d, struct drm_mode_modeinfo *m)
{
	unsigned w = d[2] | (d[4] & 0xf0u) << 4, hb = d[3] | (d[4] & 0x0fu) << 8;
	unsigned h = d[5] | (d[7] & 0xf0u) << 4, vb = d[6] | (d[7] & 0x0fu) << 8;
	unsigned hso = d[8] | (d[11] & 0xc0u) << 2;
	unsigned hsw = d[9] | (d[11] & 0x30u) << 4;
	unsigned vso = d[10] >> 4 | (d[11] & 0x0cu) << 2;
	unsigned vsw = (d[10] & 0x0fu) | (d[11] & 0x03u) << 4;

	if ((d[0] == 0 && d[1] == 0) || w == 0 || h == 0 ||
	    hsw == 0 || vsw == 0 || hso + hsw > hb || vso + vsw > vb ||
	    (d[17] & 0x80) != 0 ||		/* interlaced */
	    (d[17] & 0x18) != 0x18)		/* no sync wires of its own */
		return (false);
	xdrm_mode_simple(m, w, h, 0);
	m->type = DRM_MODE_TYPE_DRIVER;
	m->clock = (d[0] | (unsigned)d[1] << 8) * 10;
	m->hsync_start = (uint16_t)(w + hso);
	m->hsync_end = (uint16_t)(w + hso + hsw);
	m->htotal = (uint16_t)(w + hb);
	m->vsync_start = (uint16_t)(h + vso);
	m->vsync_end = (uint16_t)(h + vso + vsw);
	m->vtotal = (uint16_t)(h + vb);
	m->flags = (d[17] & 2 ? DRM_MODE_FLAG_PHSYNC : DRM_MODE_FLAG_NHSYNC) |
	    (d[17] & 4 ? DRM_MODE_FLAG_PVSYNC : DRM_MODE_FLAG_NVSYNC);
	m->vrefresh = hz_of(m);
	return (true);
}

/* The televisions' modes (CTA-861), whole frames, a pixel a clock. */
static const struct vic {
	uint8_t vic;
	bool high;			/* the syncs */
	uint32_t khz;
	uint16_t h[4], v[4];		/* picture, sync, its end, all */
} vics[] = {
	{ 1, false, 25175, { 640, 656, 752, 800 }, { 480, 490, 492, 525 } },
	{ 2, false, 27000, { 720, 736, 798, 858 }, { 480, 489, 495, 525 } },
	{ 3, false, 27000, { 720, 736, 798, 858 }, { 480, 489, 495, 525 } },
	{ 4, true, 74250, { 1280, 1390, 1430, 1650 }, { 720, 725, 730, 750 } },
	{ 16, true, 148500, { 1920, 2008, 2052, 2200 },
	    { 1080, 1084, 1089, 1125 } },
	{ 17, false, 27000, { 720, 732, 796, 864 }, { 576, 581, 586, 625 } },
	{ 18, false, 27000, { 720, 732, 796, 864 }, { 576, 581, 586, 625 } },
	{ 19, true, 74250, { 1280, 1720, 1760, 1980 }, { 720, 725, 730, 750 } },
	{ 31, true, 148500, { 1920, 2448, 2492, 2640 },
	    { 1080, 1084, 1089, 1125 } },
	{ 32, true, 74250, { 1920, 2558, 2602, 2750 },
	    { 1080, 1084, 1089, 1125 } },
	{ 33, true, 74250, { 1920, 2448, 2492, 2640 },
	    { 1080, 1084, 1089, 1125 } },
	{ 34, true, 74250, { 1920, 2008, 2052, 2200 },
	    { 1080, 1084, 1089, 1125 } },
	{ 63, true, 297000, { 1920, 2008, 2052, 2200 },
	    { 1080, 1084, 1089, 1125 } },
	{ 64, true, 297000, { 1920, 2448, 2492, 2640 },
	    { 1080, 1084, 1089, 1125 } },
	/* 4K: at 24, 25 and 30 Hz most HDMI 1.4 sockets can send it. */
	{ 93, true, 297000, { 3840, 5116, 5204, 5500 },
	    { 2160, 2168, 2178, 2250 } },
	{ 94, true, 297000, { 3840, 4896, 4984, 5280 },
	    { 2160, 2168, 2178, 2250 } },
	{ 95, true, 297000, { 3840, 4016, 4104, 4400 },
	    { 2160, 2168, 2178, 2250 } },
	{ 96, true, 594000, { 3840, 4896, 4984, 5280 },
	    { 2160, 2168, 2178, 2250 } },
	{ 97, true, 594000, { 3840, 4016, 4104, 4400 },
	    { 2160, 2168, 2178, 2250 } },
	{ 98, true, 297000, { 4096, 5116, 5204, 5500 },
	    { 2160, 2168, 2178, 2250 } },
	{ 99, true, 297000, { 4096, 5064, 5152, 5280 },
	    { 2160, 2168, 2178, 2250 } },
	{ 100, true, 297000, { 4096, 4184, 4272, 4400 },
	    { 2160, 2168, 2178, 2250 } },
};

static void
by_number(const struct vic *t, struct drm_mode_modeinfo *m)
{

	xdrm_mode_simple(m, t->h[0], t->v[0], 0);
	m->type = DRM_MODE_TYPE_DRIVER;
	m->clock = t->khz;
	m->hsync_start = t->h[1];
	m->hsync_end = t->h[2];
	m->htotal = t->h[3];
	m->vsync_start = t->v[1];
	m->vsync_end = t->v[2];
	m->vtotal = t->v[3];
	m->flags = t->high ? DRM_MODE_FLAG_PHSYNC | DRM_MODE_FLAG_PVSYNC :
	    DRM_MODE_FLAG_NHSYNC | DRM_MODE_FLAG_NVSYNC;
	m->vrefresh = hz_of(m);
}

unsigned
xdrm_edid_modes(const uint8_t *edid, size_t len, struct drm_mode_modeinfo *out,
    unsigned max)
{
	struct drm_mode_modeinfo m;
	unsigned n = 0, i, j, k, end, blk;
	const uint8_t *b;
	size_t at;

	if (len < BLOCK)
		return (0);
	for (i = 54; i <= 108; i += 18)
		if (detailed(edid + i, &m))
			(void)mode_add(out, &n, max, &m);
	for (at = BLOCK; at + BLOCK <= len; at += BLOCK) {
		b = edid + at;
		if (b[0] != 0x02 || b[2] < 4 || b[2] > BLOCK - 1)
			continue;	/* not CTA-861, or it says nothing */
		end = b[2];
		for (i = end; i + 18 <= BLOCK - 1; i += 18)
			if (detailed(b + i, &m))
				(void)mode_add(out, &n, max, &m);
		for (i = 4; b[1] >= 3 && i < end; i += blk + 1) {
			blk = b[i] & 0x1f;
			if (i + blk >= end)
				break;
			if (b[i] >> 5 != 2)	/* video, by number */
				continue;
			for (j = i + 1; j <= i + blk; j++) {
				/* (the top bit: a mode it is made for) */
				unsigned v = b[j] >= 129 && b[j] <= 192 ?
				    b[j] & 0x7fu : b[j];

				for (k = 0; k < XDRM_ARRAY_SIZE(vics); k++)
					if (vics[k].vic == v) {
						by_number(&vics[k], &m);
						(void)mode_add(out, &n, max,
						    &m);
					}
			}
		}
	}
	if (n > 0)
		out[0].type |= DRM_MODE_TYPE_PREFERRED;
	return (n);
}

/* The property, once there is one (xdrm_device_init makes it). */
static void
edid_said(struct xdrm_device *dev, struct xdrm_connector *c)
{
	unsigned i;

	for (i = 0; i < c->base.nprops; i++)
		if (c->base.props[i] == dev->p.edid)
			c->base.values[i] = c->edid != NULL ?
			    c->edid->base.id : 0;
}

int
xdrm_connector_set_edid(struct xdrm_device *dev, struct xdrm_connector *c,
    const uint8_t *edid, size_t len)
{
	const uint8_t *d;		/* the preferred mode */
	struct xdrm_blob *b;
	uint32_t w = 0, h = 0;

	if (edid == NULL) {
		xdrm_blob_put(dev, c->edid);
		c->edid = NULL;
		edid_said(dev, c);
		return (0);
	}
	d = edid + 54;
	b = xdrm_blob_create(dev, edid, len);
	if (b == NULL)
		return (ENOMEM);
	xdrm_blob_put(dev, c->edid);
	c->edid = b;
	edid_said(dev, c);
	if (d[0] != 0 || d[1] != 0) {
		w = d[12] | (uint32_t)(d[14] & 0xf0) << 4;
		h = d[13] | (uint32_t)(d[14] & 0x0f) << 8;
	}
	if (w < 50 || h < 50) {		/* a shape, not a size: whole cm, then */
		w = edid[21] * 10u;
		h = edid[22] * 10u;
	}
	if (w >= 50 && h >= 50) {
		c->mm_width = w;
		c->mm_height = h;
	}
	return (0);
}
