/*
 * xdrm_try — exercise a DRM device the way a compositor does.
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The FreeBSD-X Project
 *
 *   xdrm_try [/dev/dri/cardN]            describe the device
 *   xdrm_try [/dev/dri/cardN] --show S   S seconds of test pattern: atomic
 *                                         modeset, page flips with events,
 *                                         a moving cursor; then restore
 *                                         (and as many seconds of each
 *                                         tiled layout the screen offers;
 *                                         then 3 s of a still picture and
 *                                         one flip: panel self refresh)
 *
 * Works on any DRM driver (xdrm_fb, i915, ...), so results can be compared.
 * Showing needs DRM master: run it from a text console, not under a
 * running compositor.
 */
#include <sys/mman.h>
#ifdef __FreeBSD__
#include <sys/sysctl.h>
#endif
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <xf86drm.h>
#include <xf86drmMode.h>
#include <drm_fourcc.h>

struct buf {
	uint32_t handle, pitch, fb;
	uint64_t size;
	uint32_t *px;
};

static int fd = -1;

static double
now(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (ts.tv_sec + ts.tv_nsec / 1e9);
}

static uint32_t
prop_id(uint32_t obj, uint32_t type, const char *name)
{
	drmModeObjectProperties *p = drmModeObjectGetProperties(fd, obj, type);
	uint32_t id = 0;

	for (uint32_t i = 0; p != NULL && i < p->count_props; i++) {
		drmModePropertyRes *pr = drmModeGetProperty(fd, p->props[i]);

		if (pr != NULL && strcmp(pr->name, name) == 0)
			id = pr->prop_id;
		drmModeFreeProperty(pr);
	}
	drmModeFreeObjectProperties(p);
	return (id);
}

static int
add(drmModeAtomicReq *r, uint32_t obj, uint32_t type, const char *name,
    uint64_t v)
{
	uint32_t id = prop_id(obj, type, name);

	if (id == 0) {
		fprintf(stderr, "no property %s on object %u\n", name, obj);
		return (-1);
	}
	return (drmModeAtomicAddProperty(r, obj, id, v) < 0 ? -1 : 0);
}

static int
make_buf(struct buf *b, uint32_t w, uint32_t h, uint32_t format)
{
	uint64_t off;
	uint32_t handles[4] = { 0 }, pitches[4] = { 0 }, offsets[4] = { 0 };

	if (drmModeCreateDumbBuffer(fd, w, h, 32, 0, &b->handle, &b->pitch,
	    &b->size) != 0 || drmModeMapDumbBuffer(fd, b->handle, &off) != 0)
		return (-1);
	b->px = mmap(NULL, b->size, PROT_READ | PROT_WRITE, MAP_SHARED, fd,
	    (off_t)off);
	if (b->px == MAP_FAILED)
		return (-1);
	handles[0] = b->handle;
	pitches[0] = b->pitch;
	return (drmModeAddFB2(fd, w, h, format, handles, pitches, offsets,
	    &b->fb, 0));
}

/* Colour bars, shifted by `phase` so flips are visible. */
static void
paint(struct buf *b, uint32_t w, uint32_t h, unsigned phase)
{
	static const uint32_t bars[] = { 0xffffff, 0xffff00, 0x00ffff,
	    0x00ff00, 0xff00ff, 0xff0000, 0x0000ff, 0x000000 };

	for (uint32_t y = 0; y < h; y++)
		for (uint32_t x = 0; x < w; x++)
			b->px[y * (b->pitch / 4) + x] =
			    bars[((x * 8 / w) + phase) % 8];
}

static void
describe(void)
{
	drmVersion *v = drmGetVersion(fd);
	drmModeRes *res;
	drmModePlaneRes *pr;
	uint64_t cap;

	printf("driver: %s %d.%d.%d (%s)\n", v->name, v->version_major,
	    v->version_minor, v->version_patchlevel, v->desc);
	drmFreeVersion(v);
	if (drmGetCap(fd, DRM_CAP_DUMB_BUFFER, &cap) == 0)
		printf("dumb buffers: %ju\n", (uintmax_t)cap);
	drmSetClientCap(fd, DRM_CLIENT_CAP_UNIVERSAL_PLANES, 1);
	drmSetClientCap(fd, DRM_CLIENT_CAP_ATOMIC, 1);
	res = drmModeGetResources(fd);
	if (res == NULL) {
		perror("GETRESOURCES");
		return;
	}
	printf("crtcs %d, encoders %d, connectors %d, size %ux%u..%ux%u\n",
	    res->count_crtcs, res->count_encoders, res->count_connectors,
	    res->min_width, res->min_height, res->max_width, res->max_height);
	for (int i = 0; i < res->count_connectors; i++) {
		drmModeConnector *c = drmModeGetConnector(fd, res->connectors[i]);

		printf("connector %u: type %u-%u, %s, %ux%u mm, %d modes",
		    c->connector_id, c->connector_type, c->connector_type_id,
		    c->connection == DRM_MODE_CONNECTED ? "connected" :
		    "not connected", c->mmWidth, c->mmHeight, c->count_modes);
		if (c->count_modes > 0)
			printf(" (first %s @%u)", c->modes[0].name,
			    c->modes[0].vrefresh);
		printf("\n");
		drmModeFreeConnector(c);
	}
	pr = drmModeGetPlaneResources(fd);
	for (uint32_t i = 0; pr != NULL && i < pr->count_planes; i++) {
		drmModePlane *p = drmModeGetPlane(fd, pr->planes[i]);

		printf("plane %u: %u formats, crtcs 0x%x\n", p->plane_id,
		    p->count_formats, p->possible_crtcs);
		drmModeFreePlane(p);
	}
	drmModeFreePlaneResources(pr);
	drmModeFreeResources(res);
}

static int flips_done;

static void
on_flip(int f, unsigned seq, unsigned sec, unsigned usec, unsigned crtc,
    void *data)
{
	(void)f; (void)seq; (void)sec; (void)usec; (void)crtc; (void)data;
	flips_done++;
}

/* ── Tiles (Intel's: 4 KB, X 512 bytes by 8 rows, Y 128 by 32) ─────── */

static bool
offers(uint32_t plane, uint64_t mod)
{
	drmModeObjectProperties *p = drmModeObjectGetProperties(fd, plane,
	    DRM_MODE_OBJECT_PLANE);
	bool yes = false;

	for (uint32_t i = 0; p != NULL && i < p->count_props; i++) {
		drmModePropertyRes *pr = drmModeGetProperty(fd, p->props[i]);

		if (pr != NULL && strcmp(pr->name, "IN_FORMATS") == 0) {
			drmModePropertyBlobRes *b = drmModeGetPropertyBlob(fd,
			    (uint32_t)p->prop_values[i]);
			drmModeFormatModifierIterator it = { 0 };

			while (b != NULL &&
			    drmModeFormatModifierBlobIterNext(b, &it))
				if (it.fmt == DRM_FORMAT_XRGB8888 &&
				    it.mod == mod)
					yes = true;
			drmModeFreePropertyBlob(b);
		}
		drmModeFreeProperty(pr);
	}
	drmModeFreeObjectProperties(p);
	return (yes);
}

static int
make_tiled(struct buf *b, uint32_t w, uint32_t h, uint64_t mod)
{
	uint32_t tw = mod == I915_FORMAT_MOD_X_TILED ? 512 : 128;
	uint32_t th = mod == I915_FORMAT_MOD_X_TILED ? 8 : 32;
	uint32_t pitch = (w * 4 + tw - 1) / tw * tw;
	uint32_t handles[4] = { 0 }, pitches[4] = { 0 }, offsets[4] = { 0 };
	uint64_t mods[4] = { mod }, off;

	if (drmModeCreateDumbBuffer(fd, pitch / 4, (h + th - 1) / th * th, 32,
	    0, &b->handle, &b->pitch, &b->size) != 0 ||
	    drmModeMapDumbBuffer(fd, b->handle, &off) != 0)
		return (-1);
	b->pitch = pitch;
	b->px = mmap(NULL, b->size, PROT_READ | PROT_WRITE, MAP_SHARED, fd,
	    (off_t)off);
	if (b->px == MAP_FAILED)
		return (-1);
	handles[0] = b->handle;
	pitches[0] = pitch;
	return (drmModeAddFB2WithModifiers(fd, w, h, DRM_FORMAT_XRGB8888,
	    handles, pitches, offsets, mods, &b->fb, DRM_MODE_FB_MODIFIERS));
}

/* The same bars as paint(), laid out in tiles. */
static void
paint_tiled(struct buf *b, uint32_t w, uint32_t h, unsigned phase,
    uint64_t mod)
{
	static const uint32_t bars[] = { 0xffffff, 0xffff00, 0x00ffff,
	    0x00ff00, 0xff00ff, 0xff0000, 0x0000ff, 0x000000 };

	for (uint32_t y = 0; y < h; y++)
		for (uint32_t x = 0; x < w; x++) {
			uint32_t bx = x * 4, at;

			if (mod == I915_FORMAT_MOD_X_TILED)
				at = (y / 8 * (b->pitch / 512) + bx / 512) *
				    4096 + y % 8 * 512 + bx % 512;
			else
				at = (y / 32 * (b->pitch / 128) + bx / 128) *
				    4096 + bx % 128 / 16 * 512 + y % 32 * 16 +
				    bx % 16;
			b->px[at / 4] = bars[((x * 8 / w) + phase) % 8];
		}
}

/* Flip between two tiled pictures for `seconds`. */
static int
show_tiled(uint32_t crtc, const drmModeModeInfo *mode, uint64_t mod,
    const char *name, double seconds)
{
	drmEventContext ev = { .version = 3, .page_flip_handler2 = on_flip };
	struct buf b[2];
	unsigned frame = 0;
	double t0;

	if (make_tiled(&b[0], mode->hdisplay, mode->vdisplay, mod) != 0 ||
	    make_tiled(&b[1], mode->hdisplay, mode->vdisplay, mod) != 0) {
		printf("tiles %s: WRONG, no framebuffer: %s\n", name,
		    strerror(errno));
		return (1);
	}
	flips_done = 0;
	t0 = now();
	while (now() - t0 < seconds) {
		struct buf *next = &b[(frame + 1) % 2];
		struct pollfd p = { fd, POLLIN, 0 };

		paint_tiled(next, mode->hdisplay, mode->vdisplay, frame / 30,
		    mod);
		if (drmModePageFlip(fd, crtc, next->fb,
		    DRM_MODE_PAGE_FLIP_EVENT, NULL) != 0) {
			printf("tiles %s: WRONG, flip: %s\n", name,
			    strerror(errno));
			return (1);
		}
		if (poll(&p, 1, 1000) != 1) {
			printf("tiles %s: WRONG, no flip event within 1 s\n",
			    name);
			return (1);
		}
		drmHandleEvent(fd, &ev);
		frame++;
	}
	printf("tiles %s: %d flips in %.2f s: right\n", name, flips_done,
	    now() - t0);
	return (0);
}

/* What the driver says of panel self refresh and deep sleep, if it says. */
static void
say_psr(const char *when)
{
#ifdef __FreeBSD__
	char buf[160];
	size_t len = sizeof(buf);

	if (sysctlbyname("dev.drmn.0.psr", buf, &len, NULL, 0) == 0)
		printf("psr %s: %.*s\n", when, (int)len, buf);
	len = sizeof(buf);
	if (sysctlbyname("dev.drmn.0.dc", buf, &len, NULL, 0) == 0)
		printf("dc %s: %.*s\n", when, (int)len, buf);
#else
	(void)when;
#endif
}

/*
 * A still picture for 3 s (the panel may refresh itself), then a flip:
 * the screen must wake for it.
 */
static void
still(uint32_t crtc, struct buf *shown, struct buf *next)
{
	drmEventContext ev = { .version = 3, .page_flip_handler2 = on_flip };
	struct pollfd p = { fd, POLLIN, 0 };
	double t0;

	/* Back to a linear picture (tiles may have been shown last). */
	if (drmModePageFlip(fd, crtc, shown->fb, DRM_MODE_PAGE_FLIP_EVENT,
	    NULL) == 0 && poll(&p, 1, 1000) == 1)
		drmHandleEvent(fd, &ev);
	drmModeSetCursor(fd, crtc, 0, 0, 0);	/* nothing moves */
	say_psr("before");
	usleep(3000000);
	say_psr("still 3 s");
	flips_done = 0;
	t0 = now();
	if (drmModePageFlip(fd, crtc, next->fb, DRM_MODE_PAGE_FLIP_EVENT,
	    NULL) != 0 || poll(&p, 1, 1000) != 1) {
		printf("after a still picture: WRONG, no flip\n");
		return;
	}
	drmHandleEvent(fd, &ev);
	printf("after a still picture: a flip in %.1f ms: right\n",
	    (now() - t0) * 1000);
	say_psr("after");
}

static int
show(double seconds)
{
	drmModeRes *res = drmModeGetResources(fd);
	drmModeConnector *c = NULL;
	drmModeCrtc *saved;
	drmModePlaneRes *pr;
	uint32_t crtc, primary = 0, blob;
	struct buf b[2], cur;
	drmModeModeInfo mode;
	drmEventContext ev = { .version = 3, .page_flip_handler2 = on_flip };
	drmModeAtomicReq *r;
	unsigned frame = 0;
	double t0, t, t1, t2, t3, t4;
	double paint_s = 0, flip_s = 0, event_s = 0, cursor_s = 0;
	int ret;

	if (drmSetMaster(fd) != 0) {
		perror("drmSetMaster (run from a text console)");
		return (1);
	}
	for (int i = 0; res != NULL && i < res->count_connectors; i++) {
		c = drmModeGetConnector(fd, res->connectors[i]);
		if (c->connection == DRM_MODE_CONNECTED && c->count_modes > 0)
			break;
		drmModeFreeConnector(c);
		c = NULL;
	}
	if (c == NULL) {
		fprintf(stderr, "no connected connector\n");
		return (1);
	}
	mode = c->modes[0];
	crtc = res->crtcs[0];
	saved = drmModeGetCrtc(fd, crtc);
	pr = drmModeGetPlaneResources(fd);
	for (uint32_t i = 0; i < pr->count_planes; i++) {
		drmModeObjectProperties *p = drmModeObjectGetProperties(fd,
		    pr->planes[i], DRM_MODE_OBJECT_PLANE);

		for (uint32_t k = 0; k < p->count_props; k++) {
			drmModePropertyRes *pp = drmModeGetProperty(fd,
			    p->props[k]);

			if (strcmp(pp->name, "type") == 0 &&
			    p->prop_values[k] == DRM_PLANE_TYPE_PRIMARY &&
			    (drmModeGetPlane(fd, pr->planes[i])->possible_crtcs & 1))
				primary = pr->planes[i];
			drmModeFreeProperty(pp);
		}
		drmModeFreeObjectProperties(p);
	}
	if (primary == 0 || make_buf(&b[0], mode.hdisplay, mode.vdisplay,
	    DRM_FORMAT_XRGB8888) != 0 || make_buf(&b[1], mode.hdisplay,
	    mode.vdisplay, DRM_FORMAT_XRGB8888) != 0) {
		fprintf(stderr, "setup failed: %s\n", strerror(errno));
		return (1);
	}
	paint(&b[0], mode.hdisplay, mode.vdisplay, 0);
	drmModeCreatePropertyBlob(fd, &mode, sizeof(mode), &blob);
	r = drmModeAtomicAlloc();
	add(r, c->connector_id, DRM_MODE_OBJECT_CONNECTOR, "CRTC_ID", crtc);
	add(r, crtc, DRM_MODE_OBJECT_CRTC, "MODE_ID", blob);
	add(r, crtc, DRM_MODE_OBJECT_CRTC, "ACTIVE", 1);
	add(r, primary, DRM_MODE_OBJECT_PLANE, "FB_ID", b[0].fb);
	add(r, primary, DRM_MODE_OBJECT_PLANE, "CRTC_ID", crtc);
	add(r, primary, DRM_MODE_OBJECT_PLANE, "SRC_X", 0);
	add(r, primary, DRM_MODE_OBJECT_PLANE, "SRC_Y", 0);
	add(r, primary, DRM_MODE_OBJECT_PLANE, "SRC_W", (uint64_t)mode.hdisplay << 16);
	add(r, primary, DRM_MODE_OBJECT_PLANE, "SRC_H", (uint64_t)mode.vdisplay << 16);
	add(r, primary, DRM_MODE_OBJECT_PLANE, "CRTC_X", 0);
	add(r, primary, DRM_MODE_OBJECT_PLANE, "CRTC_Y", 0);
	add(r, primary, DRM_MODE_OBJECT_PLANE, "CRTC_W", mode.hdisplay);
	add(r, primary, DRM_MODE_OBJECT_PLANE, "CRTC_H", mode.vdisplay);
	ret = drmModeAtomicCommit(fd, r, DRM_MODE_ATOMIC_ALLOW_MODESET, NULL);
	drmModeAtomicFree(r);
	if (ret != 0) {
		fprintf(stderr, "modeset failed: %s\n", strerror(errno));
		return (1);
	}
	/* 64x64 cursor: white square with a dark border. */
	if (make_buf(&cur, 64, 64, DRM_FORMAT_ARGB8888) == 0) {
		for (int y = 0; y < 64; y++)
			for (int x = 0; x < 64; x++)
				cur.px[y * (cur.pitch / 4) + x] =
				    (x < 4 || y < 4 || x > 59 || y > 59) ?
				    0xff202020 : 0xffffffff;
		if (drmModeSetCursor(fd, crtc, cur.handle, 64, 64) != 0)
			perror("cursor");
	}

	t0 = now();
	while ((t = now()) - t0 < seconds) {
		struct buf *next = &b[(frame + 1) % 2];
		struct pollfd p = { fd, POLLIN, 0 };

		t1 = now();
		paint(next, mode.hdisplay, mode.vdisplay, frame / 30);
		t2 = now();
		if (drmModePageFlip(fd, crtc, next->fb, DRM_MODE_PAGE_FLIP_EVENT,
		    NULL) != 0) {
			fprintf(stderr, "flip: %s\n", strerror(errno));
			break;
		}
		t3 = now();
		if (poll(&p, 1, 1000) != 1) {
			fprintf(stderr, "no flip event within 1 s\n");
			break;
		}
		drmHandleEvent(fd, &ev);
		t4 = now();
		drmModeMoveCursor(fd, crtc,
		    (int)((t - t0) * 200) % mode.hdisplay, mode.vdisplay / 2);
		paint_s += t2 - t1;
		flip_s += t3 - t2;
		event_s += t4 - t3;
		cursor_s += now() - t4;
		frame++;
	}
	printf("%d flips in %.2f s = %.1f Hz (mode %s @%u)\n", flips_done,
	    now() - t0, flips_done / (now() - t0), mode.name, mode.vrefresh);
	if (frame > 0)
		printf("each, in ms: paint %.2f, flip call %.2f, "
		    "event after %.2f, cursor call %.2f\n",
		    paint_s * 1000 / frame, flip_s * 1000 / frame,
		    event_s * 1000 / frame, cursor_s * 1000 / frame);
	/* Said, not failed on: the desktop does not need them (yet). */
	if (offers(primary, I915_FORMAT_MOD_X_TILED))
		(void)show_tiled(crtc, &mode, I915_FORMAT_MOD_X_TILED, "X",
		    seconds < 3 ? seconds : 3);
	if (offers(primary, I915_FORMAT_MOD_Y_TILED))
		(void)show_tiled(crtc, &mode, I915_FORMAT_MOD_Y_TILED, "Y",
		    seconds < 3 ? seconds : 3);

	still(crtc, &b[frame % 2], &b[(frame + 1) % 2]);

	drmModeSetCursor(fd, crtc, 0, 0, 0);
	if (saved != NULL && saved->mode_valid)
		drmModeSetCrtc(fd, crtc, saved->buffer_id, saved->x, saved->y,
		    &c->connector_id, 1, &saved->mode);
	else
		drmModeSetCrtc(fd, crtc, 0, 0, 0, NULL, 0, NULL);
	drmDropMaster(fd);
	return (0);
}

int
main(int argc, char **argv)
{
	const char *path = "/dev/dri/card0";
	double seconds = 0;
	int i;

	for (i = 1; i < argc; i++) {
		if (strcmp(argv[i], "--show") == 0 && i + 1 < argc)
			seconds = atof(argv[++i]);
		else
			path = argv[i];
	}
	fd = open(path, O_RDWR | O_CLOEXEC);
	if (fd < 0) {
		perror(path);
		return (1);
	}
	describe();
	return (seconds > 0 ? show(seconds) : 0);
}
