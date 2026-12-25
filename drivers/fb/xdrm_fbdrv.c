/*
 * xdrm_fb — the framebuffer driver (the screen the firmware set up).
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The FreeBSD-X Project
 *
 * Like Linux's simpledrm: the firmware (UEFI GOP, VESA) left a framebuffer
 * at a fixed size and format, and this driver offers it as a DRM device. One
 * CRTC with the one native mode, a primary plane, a cursor plane, one
 * connector. Userspace renders into dumb buffers in system memory; every
 * commit copies what changed (damage clips when given) onto the screen,
 * converting the pixel format and blending the cursor in software. Vblank is
 * the core's software vblank at 60 Hz.
 */
#include "xdrm_fbdrv.h"

#define MAX_RECTS	32

struct fbdrv {
	struct xdrm_fb_scanout so;
	bool showing;		/* the CRTC owns the screen */
	struct xdrm_crtc *crtc;
	struct xdrm_plane *primary, *cursor;
	struct xdrm_connector *conn;
	uint32_t *row;			/* one line in XRGB8888 */
	bool native;			/* scanout is XRGB8888 itself */
	unsigned rshift, gshift, bshift, rbits, gbits, bbits;
};

static const uint32_t primary_formats[] = {
	DRM_FORMAT_XRGB8888, DRM_FORMAT_ARGB8888,
	DRM_FORMAT_XBGR8888, DRM_FORMAT_ABGR8888,
	DRM_FORMAT_RGB565,
};
static const uint32_t cursor_formats[] = { DRM_FORMAT_ARGB8888 };

static void
mask_bits(uint32_t mask, unsigned *shift, unsigned *bits)
{
	*shift = 0;
	*bits = 0;
	if (mask == 0)
		return;
	while (!(mask & 1)) {
		mask >>= 1;
		(*shift)++;
	}
	while (mask & 1) {
		mask >>= 1;
		(*bits)++;
	}
}

/* ── Pixels ──────────────────────────────────────────────────────────── */

/* Read n pixels of fb at (x, y) as XRGB8888. */
static void
fetch_row(const struct xdrm_framebuffer *fb, uint32_t x, uint32_t y,
    uint32_t n, uint32_t *out)
{
	const uint8_t *s = (const uint8_t *)fb->gem[0]->kva + fb->offsets[0] +
	    (size_t)y * fb->pitches[0];
	uint32_t i;

	switch (fb->format) {
	case DRM_FORMAT_XRGB8888:
	case DRM_FORMAT_ARGB8888:
		memcpy(out, s + (size_t)x * 4, (size_t)n * 4);
		break;
	case DRM_FORMAT_XBGR8888:
	case DRM_FORMAT_ABGR8888: {
		const uint32_t *p = (const uint32_t *)(const void *)(s + (size_t)x * 4);

		for (i = 0; i < n; i++) {
			uint32_t v = p[i];

			out[i] = (v & 0xff00ff00) | ((v & 0xff) << 16) |
			    ((v >> 16) & 0xff);
		}
		break;
	}
	case DRM_FORMAT_RGB565: {
		const uint16_t *p = (const uint16_t *)(const void *)(s + (size_t)x * 2);

		for (i = 0; i < n; i++) {
			uint32_t v = p[i];
			uint32_t r = (v >> 11) & 0x1f, g = (v >> 5) & 0x3f,
			    b = v & 0x1f;

			out[i] = ((r << 3 | r >> 2) << 16) |
			    ((g << 2 | g >> 4) << 8) | (b << 3 | b >> 2);
		}
		break;
	}
	default:
		memset(out, 0, (size_t)n * 4);
	}
}

/* Premultiplied ARGB over XRGB. */
static inline uint32_t
blend(uint32_t dst, uint32_t src)
{
	uint32_t a = src >> 24, ia = 255 - a;
	uint32_t r, g, b;

	if (a == 255)
		return (src & 0xffffff);
	if (a == 0 && (src & 0xffffff) == 0)
		return (dst);
	r = ((src >> 16) & 0xff) + (((dst >> 16) & 0xff) * ia + 127) / 255;
	g = ((src >> 8) & 0xff) + (((dst >> 8) & 0xff) * ia + 127) / 255;
	b = (src & 0xff) + ((dst & 0xff) * ia + 127) / 255;
	if (r > 255) r = 255;
	if (g > 255) g = 255;
	if (b > 255) b = 255;
	return (r << 16 | g << 8 | b);
}

static inline uint32_t
scale(uint32_t c8, unsigned bits)
{
	return (bits >= 8 ? c8 << (bits - 8) : c8 >> (8 - bits));
}

/* Write n XRGB8888 pixels to the screen at (x, y). */
static void
store_row(struct fbdrv *d, uint32_t x, uint32_t y, uint32_t n,
    const uint32_t *in)
{
	uint8_t *o = (uint8_t *)d->so.vaddr + (size_t)y * d->so.stride;
	uint32_t i;

	if (d->native) {
		memcpy(o + (size_t)x * 4, in, (size_t)n * 4);
		return;
	}
	for (i = 0; i < n; i++) {
		uint32_t v = in[i];
		uint32_t p = scale((v >> 16) & 0xff, d->rbits) << d->rshift |
		    scale((v >> 8) & 0xff, d->gbits) << d->gshift |
		    scale(v & 0xff, d->bbits) << d->bshift;

		switch (d->so.bpp) {
		case 32:
			((uint32_t *)(void *)o)[x + i] = p;
			break;
		case 24:
			o[(x + i) * 3] = p & 0xff;
			o[(x + i) * 3 + 1] = (p >> 8) & 0xff;
			o[(x + i) * 3 + 2] = (p >> 16) & 0xff;
			break;
		case 16:
			((uint16_t *)(void *)o)[x + i] = (uint16_t)p;
			break;
		}
	}
}

static bool
rect_clip(struct xdrm_rect *r, const struct xdrm_rect *by)
{
	if (r->x1 < by->x1) r->x1 = by->x1;
	if (r->y1 < by->y1) r->y1 = by->y1;
	if (r->x2 > by->x2) r->x2 = by->x2;
	if (r->y2 > by->y2) r->y2 = by->y2;
	return (r->x1 < r->x2 && r->y1 < r->y2);
}

/* Redraw a screen rectangle from the current primary and cursor states. */
static void
redraw(struct fbdrv *d, struct xdrm_rect r)
{
	const struct xdrm_rect screen = { 0, 0, (int32_t)d->so.width,
	    (int32_t)d->so.height };
	const struct xdrm_plane_state *p = d->primary->state;
	const struct xdrm_plane_state *c = d->cursor->state;
	bool pv = p->visible && p->fb != NULL;
	bool cv = c->visible && c->fb != NULL;
	int32_t y;

	if (!rect_clip(&r, &screen))
		return;
	for (y = r.y1; y < r.y2; y++) {
		uint32_t *row = d->row + r.x1;
		uint32_t w = (uint32_t)(r.x2 - r.x1);

		memset(row, 0, (size_t)w * 4);
		if (pv && y >= p->dst.y1 && y < p->dst.y2) {
			int32_t x1 = r.x1 > p->dst.x1 ? r.x1 : p->dst.x1;
			int32_t x2 = r.x2 < p->dst.x2 ? r.x2 : p->dst.x2;

			if (x1 < x2)
				fetch_row(p->fb,
				    (uint32_t)((p->src.x1 >> 16) + (x1 - p->dst.x1)),
				    (uint32_t)((p->src.y1 >> 16) + (y - p->dst.y1)),
				    (uint32_t)(x2 - x1), d->row + x1);
		}
		if (cv && y >= c->dst.y1 && y < c->dst.y2) {
			int32_t x1 = r.x1 > c->dst.x1 ? r.x1 : c->dst.x1;
			int32_t x2 = r.x2 < c->dst.x2 ? r.x2 : c->dst.x2;
			uint32_t cur[256];

			if (x1 < x2 && x2 - x1 <= 256) {
				int32_t i;

				fetch_row(c->fb,
				    (uint32_t)((c->src.x1 >> 16) + (x1 - c->dst.x1)),
				    (uint32_t)((c->src.y1 >> 16) + (y - c->dst.y1)),
				    (uint32_t)(x2 - x1), cur);
				for (i = 0; i < x2 - x1; i++)
					d->row[x1 + i] = blend(d->row[x1 + i],
					    cur[i]);
			}
		}
		store_row(d, (uint32_t)r.x1, (uint32_t)y, w, row);
	}
}

/* ── Damage ──────────────────────────────────────────────────────────── */

struct damage {
	unsigned n;
	bool full;
	struct xdrm_rect r[MAX_RECTS];
};

static void
damage_add(struct damage *dm, struct xdrm_rect r)
{
	unsigned i;

	if (dm->full || r.x1 >= r.x2 || r.y1 >= r.y2)
		return;
	if (dm->n < MAX_RECTS) {
		dm->r[dm->n++] = r;
		return;
	}
	/* Too many: merge everything into one box. */
	for (i = 0; i < dm->n; i++) {
		if (dm->r[i].x1 < r.x1) r.x1 = dm->r[i].x1;
		if (dm->r[i].y1 < r.y1) r.y1 = dm->r[i].y1;
		if (dm->r[i].x2 > r.x2) r.x2 = dm->r[i].x2;
		if (dm->r[i].y2 > r.y2) r.y2 = dm->r[i].y2;
	}
	dm->n = 1;
	dm->r[0] = r;
}

/* fb coordinates → screen coordinates for a 1:1 plane. */
static struct xdrm_rect
fb_to_screen(const struct xdrm_plane_state *p, int32_t x1, int32_t y1,
    int32_t x2, int32_t y2)
{
	struct xdrm_rect r;
	int32_t dx = p->dst.x1 - (p->src.x1 >> 16);
	int32_t dy = p->dst.y1 - (p->src.y1 >> 16);

	r.x1 = x1 + dx;
	r.y1 = y1 + dy;
	r.x2 = x2 + dx;
	r.y2 = y2 + dy;
	(void)rect_clip(&r, &p->dst);
	return (r);
}

static bool
same_src(const struct xdrm_plane_state *a, const struct xdrm_plane_state *b)
{
	return (a->visible == b->visible && a->src_x == b->src_x &&
	    a->src_y == b->src_y && a->src_w == b->src_w &&
	    a->src_h == b->src_h && a->crtc_x == b->crtc_x &&
	    a->crtc_y == b->crtc_y);
}

/* ── Driver hooks ────────────────────────────────────────────────────── */

/* Turned off: black, as Linux's sysfb drivers do. */
static void
clear(struct fbdrv *d)
{
	uint32_t y;

	for (y = 0; y < d->so.height; y++)
		memset((uint8_t *)d->so.vaddr + (size_t)y * d->so.stride, 0,
		    (size_t)d->so.width * (d->so.bpp / 8));
}

/* The screen is the console's again: let it repaint. */
static void
give_back(struct fbdrv *d)
{

	if (d->so.console_restore != NULL)
		d->so.console_restore(d->so.console_arg);
}

static int
fbdrv_check(struct xdrm_device *dev, struct xdrm_atomic_state *st)
{
	struct fbdrv *d = dev->priv;
	const struct xdrm_crtc_state *cs = st->crtcs[0] ? st->crtcs[0] :
	    d->crtc->state;
	const struct xdrm_plane_state *p, *c;

	if (cs->enable && (cs->mode.hdisplay != d->so.width ||
	    cs->mode.vdisplay != d->so.height))
		return (EINVAL);
	p = st->planes[d->primary->index] ? st->planes[d->primary->index] :
	    d->primary->state;
	c = st->planes[d->cursor->index] ? st->planes[d->cursor->index] :
	    d->cursor->state;
	if (cs->active) {
		/* The primary covers the screen 1:1 at whole-pixel offsets. */
		if (!p->visible || p->crtc_x != 0 || p->crtc_y != 0 ||
		    p->crtc_w != d->so.width || p->crtc_h != d->so.height)
			return (EINVAL);
		if (p->src_w != p->crtc_w << 16 || p->src_h != p->crtc_h << 16 ||
		    (p->src_x & 0xffff) || (p->src_y & 0xffff))
			return (EINVAL);
	}
	if (c->fb != NULL && (c->src_w != c->crtc_w << 16 ||
	    c->src_h != c->crtc_h << 16 || (c->src_x & 0xffff) ||
	    (c->src_y & 0xffff)))
		return (EINVAL);
	return (0);
}

static void
fbdrv_commit(struct xdrm_device *dev, struct xdrm_atomic_state *st)
{
	struct fbdrv *d = dev->priv;
	const struct xdrm_crtc_state *cs = d->crtc->state;
	const struct xdrm_crtc_state *ncs = st->crtcs[0];
	const struct xdrm_plane_state *np = st->planes[d->primary->index];
	const struct xdrm_plane_state *op = st->old_planes[d->primary->index];
	const struct xdrm_plane_state *nc = st->planes[d->cursor->index];
	const struct xdrm_plane_state *oc = st->old_planes[d->cursor->index];
	struct damage dm;
	unsigned i, n;

	/* Off: leave the memory alone (the console may be using it). */
	if (!cs->active) {
		if (d->showing) {
			d->showing = false;
			clear(d);
			give_back(d);
		}
		return;
	}
	d->showing = true;
	memset(&dm, 0, sizeof(dm));
	if (ncs != NULL && (ncs->mode_changed || ncs->active_changed))
		dm.full = true;
	if (np != NULL && !dm.full) {
		const struct drm_mode_rect *clips = xdrm_plane_damage(np, &n);

		if (op == NULL || op->fb == NULL || !same_src(op, np) ||
		    clips == NULL)
			dm.full = true;
		else
			for (i = 0; i < n; i++)
				damage_add(&dm, fb_to_screen(np, clips[i].x1,
				    clips[i].y1, clips[i].x2, clips[i].y2));
	}
	if (nc != NULL && !dm.full) {
		if (oc != NULL && oc->visible)
			damage_add(&dm, oc->dst);
		if (nc->visible)
			damage_add(&dm, nc->dst);
	}
	if (dm.full) {
		struct xdrm_rect all = { 0, 0, (int32_t)d->so.width,
		    (int32_t)d->so.height };

		redraw(d, all);
		return;
	}
	for (i = 0; i < dm.n; i++)
		redraw(d, dm.r[i]);
}

static void
fbdrv_dirty(struct xdrm_device *dev, struct xdrm_framebuffer *fb,
    const struct drm_clip_rect *clips, unsigned n)
{
	struct fbdrv *d = dev->priv;
	const struct xdrm_plane_state *p = d->primary->state;
	const struct xdrm_plane_state *c = d->cursor->state;
	unsigned i;

	if (!d->crtc->state->active)
		return;
	if (c->fb == fb && c->visible)
		redraw(d, c->dst);
	if (p->fb != fb || !p->visible)
		return;
	if (n == 0) {
		redraw(d, p->dst);
		return;
	}
	for (i = 0; i < n; i++)
		redraw(d, fb_to_screen(p, clips[i].x1, clips[i].y1,
		    clips[i].x2, clips[i].y2));
}

static void
fbdrv_release(struct xdrm_device *dev)
{
	struct fbdrv *d = dev->priv;

	if (d != NULL) {
		if (d->showing)
			give_back(d);
		xdrm_free(d->row);
		xdrm_free(d);
	}
}

static const struct xdrm_driver fbdrv_driver = {
	.name = "xdrm_fb",
	.desc = "FreeBSD-X framebuffer driver",
	.date = "20261209",
	.major = 1,
	.minor = 0,
	.patchlevel = 0,
	.atomic_check = fbdrv_check,
	.atomic_commit = fbdrv_commit,
	.dirty = fbdrv_dirty,
	.release = fbdrv_release,
};

int
xdrm_fbdrv_create(const struct xdrm_fb_scanout *so, struct xdrm_device **out)
{
	struct xdrm_device *dev;
	struct xdrm_encoder *enc;
	struct fbdrv *d;
	int error;

	/* The firmware's picture isn't shown once another driver has it. */
	if (xdrm_has_device())
		return (EBUSY);
	if (so->width == 0 || so->height == 0 || so->width > 16384 ||
	    so->height > 16384 || so->stride < so->width * (so->bpp / 8) ||
	    (so->bpp != 16 && so->bpp != 24 && so->bpp != 32) ||
	    (uint64_t)so->stride * so->height > so->size)
		return (EINVAL);
	d = xdrm_zalloc(sizeof(*d));
	if (d == NULL)
		return (ENOMEM);
	d->so = *so;
	d->row = xdrm_zalloc((size_t)so->width * 4);
	if (d->row == NULL) {
		xdrm_free(d);
		return (ENOMEM);
	}
	d->native = so->bpp == 32 && so->rmask == 0xff0000 &&
	    so->gmask == 0xff00 && so->bmask == 0xff;
	mask_bits(so->rmask, &d->rshift, &d->rbits);
	mask_bits(so->gmask, &d->gshift, &d->gbits);
	mask_bits(so->bmask, &d->bshift, &d->bbits);

	dev = xdrm_device_alloc(&fbdrv_driver, d);
	if (dev == NULL) {
		xdrm_free(d->row);
		xdrm_free(d);
		return (ENOMEM);
	}
	dev->max_width = dev->max_height = 8192;
	error = ENOMEM;
	d->primary = xdrm_plane_create(dev, DRM_PLANE_TYPE_PRIMARY, 1,
	    primary_formats, XDRM_ARRAY_SIZE(primary_formats));
	d->cursor = xdrm_plane_create(dev, DRM_PLANE_TYPE_CURSOR, 1,
	    cursor_formats, XDRM_ARRAY_SIZE(cursor_formats));
	if (d->primary == NULL || d->cursor == NULL)
		goto fail;
	d->crtc = xdrm_crtc_create(dev, d->primary, d->cursor);
	enc = xdrm_encoder_create(dev, DRM_MODE_ENCODER_NONE, 1);
	d->conn = xdrm_connector_create(dev, DRM_MODE_CONNECTOR_Unknown, 1);
	if (d->crtc == NULL || enc == NULL || d->conn == NULL)
		goto fail;
	d->conn->status = XDRM_CONNECTED;
	/* The firmware does not say how big the screen is: assume 96 dpi. */
	d->conn->mm_width = so->width * 254 / 960;
	d->conn->mm_height = so->height * 254 / 960;
	d->conn->nmodes = 1;
	xdrm_mode_simple(&d->conn->modes[0], so->width, so->height, 60);
	error = xdrm_device_init(dev);
	if (error != 0)
		goto fail;
	*out = dev;
	return (0);
fail:
	xdrm_device_free(dev);	/* release frees d */
	return (error);
}
