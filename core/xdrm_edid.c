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

int
xdrm_connector_set_edid(struct xdrm_device *dev, struct xdrm_connector *c,
    const uint8_t *edid, size_t len)
{
	const uint8_t *d = edid + 54;	/* the preferred mode */
	struct xdrm_blob *b;
	uint32_t w = 0, h = 0;

	b = xdrm_blob_create(dev, edid, len);
	if (b == NULL)
		return (ENOMEM);
	xdrm_blob_put(dev, c->edid);
	c->edid = b;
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
