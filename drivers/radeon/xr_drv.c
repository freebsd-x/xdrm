/*
 * xdrm_radeon — the display driver.
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The FreeBSD-X Project
 *
 * Takes over the screen as the firmware set it up (xr_readout.c): the mode
 * and the picture's layout stay, and only its address changes, and the
 * cursor.
 *
 * The display reads video memory only, and buffers are in system memory. So
 * there are two pictures of ours in video memory: each frame, what changed
 * is copied into the one not shown, and the display told to go over to it at
 * its next vblank. The one not shown is a frame behind, so each remembers
 * what it has missed.
 *
 * No interrupts: the scan position keeps the core's software vblank in step.
 * Off, and without a master (a VT switch), the screen shows the firmware's
 * picture, which is the console's. Register use follows Linux's radeon (MIT).
 */
#include "xr_drv.h"
#include "xr_readout.h"
#include "xr_wake.h"

/*
 * Where ours are, from the start of VRAM: the firmware's picture is at the
 * bottom, what the video BIOS keeps for itself at the top.
 */
#define PICTURES	2
#define PICTURE_BASE	0x2000000u
#define PICTURE_SIZE	0x2000000u
#define CURSOR_BASE	(PICTURE_BASE + PICTURES * PICTURE_SIZE)
#define CURSORS		4		/* moved on from at each new image */
#define CURSOR_DIM	64
#define CURSOR_BYTES	(CURSOR_DIM * CURSOR_DIM * 4)
#define OURS_END	(CURSOR_BASE + CURSORS * CURSOR_BYTES)
_Static_assert(OURS_END <= XR_VRAM_NOT_DISPLAY, "the 3D engine's part");

struct xr {
	struct xr_hw hw;
	unsigned c;			/* the CRTC */
	struct xr_crtc fw;		/* as the firmware left it */
	uint64_t vram_start;		/* the GPU's address of VRAM */
	uint32_t fw_flip_ctl, fw_update_mode;
	uint32_t vblank_line;		/* where the scan counter has it */
	uint32_t clock_khz;		/* measured */

	struct xdrm_crtc *crtc;
	struct xdrm_plane *primary, *cursor;

	bool showing;			/* ours, not the firmware's */
	unsigned now;			/* the picture last put on screen */
	struct xdrm_rect stale[PICTURES];	/* not yet copied there */

	bool cursor_on, cursor_loaded;
	unsigned cursor_now;
	uint32_t cursor_image[CURSOR_DIM * CURSOR_DIM];	/* what it shows */
	uint32_t cursor_new[CURSOR_DIM * CURSOR_DIM];

	struct {
		bool ours;		/* ours to change */
		bool off, changed;	/* changed: not the firmware's level */
		uint32_t full;		/* the level that is all of it */
		uint32_t level, fw_level, fw_switch;
	} light;

	bool was_dark;			/* when it went to sleep */
	struct xr_wake *wake;		/* NULL: sleep is refused */
	const char *no_wake;		/* and this is why */

	/* Where the time went since ours came on screen; ns. */
	uint64_t pictures, copied;	/* how many; bytes */
	uint64_t wait_ns, copy_ns, flush_ns, longest_ns;
};

/* An alpha channel would have nothing behind it to show. */
static const uint32_t primary_formats[] = {
	DRM_FORMAT_XRGB8888, DRM_FORMAT_ARGB8888,
};
static const uint32_t cursor_formats[] = { DRM_FORMAT_ARGB8888 };

static inline uint32_t
rd(struct xr *x, uint32_t reg)
{

	return (x->hw.rd(x->hw.arg, reg));
}

static inline void
wr(struct xr *x, uint32_t reg, uint32_t val)
{

	x->hw.wr(x->hw.arg, reg, val);
}

static void
say(struct xr *x, const char *line)
{

	if (x->hw.log != NULL)
		x->hw.log(x->hw.arg, line);
}

/* ── Video memory ────────────────────────────────────────────────────── */

/* What was written there: out of the CPU, then out of the host data path. */
static void
vram_flush(struct xr *x)
{

	__sync_synchronize();
	wr(x, XR_HDP_FLUSH, 1);
}

static uint32_t
picture_at(unsigned i)
{

	return (PICTURE_BASE + i * PICTURE_SIZE);
}

static struct xdrm_rect
whole(const struct xr *x)
{
	struct xdrm_rect r = { 0, 0, (int32_t)x->fw.hdisplay,
	    (int32_t)x->fw.vdisplay };

	return (r);
}

/* Screen coordinates, in any case: every picture has missed this much more. */
static void
damage(struct xr *x, struct xdrm_rect r)
{
	const struct xdrm_rect all = whole(x);
	struct xdrm_rect *s;
	unsigned i;

	if (r.x1 < 0)
		r.x1 = 0;
	if (r.y1 < 0)
		r.y1 = 0;
	if (r.x2 > all.x2)
		r.x2 = all.x2;
	if (r.y2 > all.y2)
		r.y2 = all.y2;
	if (r.x1 >= r.x2 || r.y1 >= r.y2)
		return;
	for (i = 0; i < PICTURES; i++) {
		s = &x->stale[i];
		if (s->x1 >= s->x2) {
			*s = r;
			continue;
		}
		if (r.x1 < s->x1)
			s->x1 = r.x1;
		if (r.y1 < s->y1)
			s->y1 = r.y1;
		if (r.x2 > s->x2)
			s->x2 = r.x2;
		if (r.y2 > s->y2)
			s->y2 = r.y2;
	}
}

/* Bring picture i up to date with what the primary plane shows. */
static void
copy(struct xr *x, unsigned i)
{
	const struct xdrm_plane_state *p = x->primary->state;
	const struct xdrm_framebuffer *fb = p->fb;
	struct xdrm_rect *r = &x->stale[i];
	const uint8_t *from = (const uint8_t *)fb->gem[0]->kva +
	    fb->offsets[0] + (size_t)(p->src_y >> 16) * fb->pitches[0] +
	    (size_t)(p->src_x >> 16) * 4;
	uint8_t *to = (uint8_t *)x->hw.vram + picture_at(i);
	int32_t y;

	for (y = r->y1; y < r->y2; y++)
		memcpy(to + ((size_t)y * x->fw.pitch + (size_t)r->x1) * 4,
		    from + (size_t)y * fb->pitches[0] + (size_t)r->x1 * 4,
		    (size_t)(r->x2 - r->x1) * 4);
	if (r->x2 > r->x1 && r->y2 > r->y1)
		x->copied += (uint64_t)(r->x2 - r->x1) *
		    (uint64_t)(r->y2 - r->y1) * 4;
	memset(r, 0, sizeof(*r));
}

/* ── Flips ───────────────────────────────────────────────────────────── */

/* Until the display has gone over to the address last written. */
static void
wait_flip(struct xr *x)
{
	int i;

	for (i = 0; i < 600; i++) {
		if ((rd(x, XR_GRPH_UPDATE(x->c)) & XR_SURFACE_PENDING) == 0)
			return;
		x->hw.delay_us(x->hw.arg, 100);
	}
	say(x, "the display did not take a new picture in 60 ms");
}

static void
scan_out(struct xr *x, uint64_t addr)
{

	/* The low half makes it count. */
	wr(x, XR_GRPH_SURFACE_HI(x->c), (uint32_t)(addr >> 32));
	wr(x, XR_GRPH_SURFACE(x->c), (uint32_t)addr);
	(void)rd(x, XR_GRPH_SURFACE(x->c));	/* post it */
}

static void
show_primary(struct xr *x)
{
	unsigned next = (x->now + 1) % PICTURES;
	uint64_t t0, t1, t2, t3;

	/* Until then the display still reads the one to be written. */
	t0 = xdrm_now_ns();
	wait_flip(x);
	t1 = xdrm_now_ns();
	copy(x, next);
	t2 = xdrm_now_ns();
	vram_flush(x);
	/* Reads a register back, which waits for all writes before it. */
	scan_out(x, x->vram_start + picture_at(next));
	t3 = xdrm_now_ns();
	x->now = next;

	x->pictures++;
	x->wait_ns += t1 - t0;
	x->copy_ns += t2 - t1;
	x->flush_ns += t3 - t2;
	if (t3 - t0 > x->longest_ns)
		x->longest_ns = t3 - t0;
}

/* What the pictures since the last time took, on average. */
static void
say_times(struct xr *x)
{
	uint64_t n = x->pictures, busy = x->copy_ns + x->flush_ns;
	char line[160];

	if (n == 0)
		return;
	snprintf(line, sizeof(line), "%ju pictures of %ju KB: wait %ju us, "
	    "copy %ju us, flush %ju us; longest %ju us; %ju MB/s",
	    (uintmax_t)n, (uintmax_t)(x->copied / n / 1024),
	    (uintmax_t)(x->wait_ns / n / 1000),
	    (uintmax_t)(x->copy_ns / n / 1000),
	    (uintmax_t)(x->flush_ns / n / 1000),
	    (uintmax_t)(x->longest_ns / 1000),
	    (uintmax_t)(busy == 0 ? 0 : x->copied * 1000 / busy));
	say(x, line);
	x->pictures = x->copied = 0;
	x->wait_ns = x->copy_ns = x->flush_ns = x->longest_ns = 0;
}

/* ── Cursor ──────────────────────────────────────────────────────────── */

static void
cursor_control(struct xr *x, uint32_t val)
{

	if (x->hw.wr_far != NULL) {
		x->hw.wr_far(x->hw.arg, XR_CUR_CONTROL(x->c), val);
		return;
	}
	wr(x, XR_MM_INDEX, XR_CUR_CONTROL(x->c));
	wr(x, XR_MM_DATA, val);
}

static void
hide_cursor(struct xr *x)
{

	if (!x->cursor_on)
		return;
	x->cursor_on = false;
	cursor_control(x, XR_CUR_ARGB);
}

/* A new image goes where the display is not reading. True: there was one. */
static bool
load_cursor(struct xr *x, const struct xdrm_framebuffer *fb)
{
	const uint8_t *from = (const uint8_t *)fb->gem[0]->kva +
	    fb->offsets[0];
	uint32_t y;

	memset(x->cursor_new, 0, sizeof(x->cursor_new));
	for (y = 0; y < fb->height; y++)
		memcpy(&x->cursor_new[y * CURSOR_DIM],
		    from + (size_t)y * fb->pitches[0], (size_t)fb->width * 4);
	if (x->cursor_loaded && memcmp(x->cursor_new, x->cursor_image,
	    sizeof(x->cursor_image)) == 0)
		return (false);
	memcpy(x->cursor_image, x->cursor_new, sizeof(x->cursor_image));
	x->cursor_loaded = true;
	x->cursor_now = (x->cursor_now + 1) % CURSORS;
	memcpy((uint8_t *)x->hw.vram + CURSOR_BASE + x->cursor_now *
	    CURSOR_BYTES, x->cursor_image, CURSOR_BYTES);
	vram_flush(x);
	return (true);
}

static void
show_cursor(struct xr *x)
{
	const struct xdrm_plane_state *s = x->cursor->state;
	uint64_t addr;
	uint32_t cx, cy, hx = 0, hy = 0, lock;
	bool loaded;

	if (s->fb == NULL || !s->visible) {
		hide_cursor(x);
		return;
	}
	loaded = load_cursor(x, s->fb);
	/* Off the left or top: start that far into the image. */
	if (s->crtc_x < 0)
		hx = (uint32_t)-s->crtc_x;
	if (s->crtc_y < 0)
		hy = (uint32_t)-s->crtc_y;
	cx = s->crtc_x < 0 ? 0 : (uint32_t)s->crtc_x;
	cy = s->crtc_y < 0 ? 0 : (uint32_t)s->crtc_y;

	/* Locked, so that all of it changes in the same frame. */
	lock = rd(x, XR_CUR_UPDATE(x->c));
	wr(x, XR_CUR_UPDATE(x->c), lock | XR_CUR_LOCK);
	if (loaded || !x->cursor_on) {
		addr = x->vram_start + CURSOR_BASE + x->cursor_now *
		    CURSOR_BYTES;
		wr(x, XR_CUR_SURFACE_HI(x->c), (uint32_t)(addr >> 32));
		wr(x, XR_CUR_SURFACE(x->c), (uint32_t)addr);
		wr(x, XR_CUR_SIZE(x->c), (CURSOR_DIM - 1) << 16 |
		    (CURSOR_DIM - 1));
	}
	wr(x, XR_CUR_POSITION(x->c), cx << 16 | cy);
	wr(x, XR_CUR_HOT_SPOT(x->c), hx << 16 | hy);
	if (!x->cursor_on)
		cursor_control(x, XR_CUR_ON | XR_CUR_ARGB);
	x->cursor_on = true;
	wr(x, XR_CUR_UPDATE(x->c), lock & ~XR_CUR_LOCK);
}

/* ── The panel's light ───────────────────────────────────────────────── */

/*
 * As the iMac's video BIOS does it, less what it sets that is set already:
 * the period stays, and the screen goes on being sent in the dark.
 */
static const char *
light_blocker(struct xr *x)
{
	uint32_t period = rd(x, XR_PWM_PERIOD), duty = rd(x, XR_PWM_DUTY);
	uint32_t sw = rd(x, XR_LIGHT_SWITCH);

	if ((duty & XR_PWM_ON) == 0)
		return ("backlight left alone: not dimmed by this card");
	if (XR_PWM_BITS(period) != 12 || XR_PWM_TICKS(period) < 64 ||
	    XR_PWM_TICKS(period) > 0xfff ||
	    (duty & XR_PWM_LEVEL) > XR_PWM_TICKS(period) << 4)
		return ("backlight left alone: its dimming is not as expected");
	if ((sw & (XR_LIGHT_BY_HAND | XR_LIGHT_ON)) == XR_LIGHT_BY_HAND)
		return ("backlight left alone: off, and yet the screen is on");
	x->light.ours = true;
	x->light.full = XR_PWM_TICKS(period) << 4;
	x->light.level = x->light.fw_level = duty & XR_PWM_LEVEL;
	x->light.fw_switch = sw;
	return (NULL);
}

static void
light_level(struct xr *x, uint32_t level)
{
	bool lock;
	int i;

	/* The last one is taken at the end of a period, 5 ms. */
	for (i = 0; i < 100 &&
	    (rd(x, XR_PWM_LOCK) & XR_PWM_PENDING) != 0; i++)
		x->hw.delay_us(x->hw.arg, 100);
	lock = (rd(x, XR_LIGHT_CLOCK) & XR_LIGHT_NO_LOCK) == 0;
	if (lock)
		wr(x, XR_PWM_LOCK, rd(x, XR_PWM_LOCK) | XR_PWM_LOCKED);
	wr(x, XR_PWM_DUTY, (rd(x, XR_PWM_DUTY) & ~XR_PWM_LEVEL) | level);
	if (lock)
		wr(x, XR_PWM_LOCK, rd(x, XR_PWM_LOCK) & ~XR_PWM_LOCKED);
	x->light.level = level;
	x->light.changed = true;
}

static void
light_off(struct xr *x)
{

	if (!x->light.ours || x->light.off)
		return;
	x->light.off = true;
	wr(x, XR_LIGHT_SWITCH, (rd(x, XR_LIGHT_SWITCH) & ~XR_LIGHT_ON) |
	    XR_LIGHT_BY_HAND);
	x->hw.delay_us(x->hw.arg, 1000);
}

static void
light_on(struct xr *x)
{

	if (!x->light.off)
		return;
	x->light.off = false;
	wr(x, XR_LIGHT_SWITCH, x->light.fw_switch);
}

/* The least is still enough to see by. */
static uint32_t
light_min(const struct xr *x)
{

	return (x->light.full / 50);
}

static int
xr_brightness(struct xdrm_device *dev)
{
	struct xr *x = dev->priv;
	uint32_t min = light_min(x), range = x->light.full - min;
	int percent = -1;

	xdrm_lock_lock(dev->lock);
	if (x->light.ours)
		percent = x->light.level <= min ? 0 :
		    (int)(((x->light.level - min) * 100 + range / 2) / range);
	xdrm_lock_unlock(dev->lock);
	return (percent);
}

static int
xr_set_brightness(struct xdrm_device *dev, unsigned percent)
{
	struct xr *x = dev->priv;
	uint32_t min = light_min(x), range = x->light.full - min;

	if (!x->light.ours)
		return (ENXIO);
	if (percent > 100)
		percent = 100;
	xdrm_lock_lock(dev->lock);
	light_level(x, min + (range * percent + 50) / 100);
	xdrm_lock_unlock(dev->lock);
	return (0);
}

/* ── Whose screen it is ──────────────────────────────────────────────── */

/* Back to the firmware's picture, for the console. */
static void
show_firmware(struct xr *x)
{
	uint32_t y;

	if (!x->showing)
		return;
	x->showing = false;
	hide_cursor(x);
	for (y = 0; y < x->fw.vdisplay; y++)
		memset((uint8_t *)x->hw.vram + x->fw.vram_off +
		    (size_t)y * x->fw.pitch * 4, 0, (size_t)x->fw.hdisplay * 4);
	vram_flush(x);
	wait_flip(x);
	scan_out(x, x->fw.surface);
	wait_flip(x);
	wr(x, XR_GRPH_FLIP_CTL(x->c), x->fw_flip_ctl);
	wr(x, XR_MASTER_UPDATE(x->c), x->fw_update_mode);
	say_times(x);
	if (x->hw.console_restore != NULL)
		x->hw.console_restore(x->hw.arg);
}

/* st: what changed, or NULL for all of it. */
static void
show(struct xdrm_device *dev, const struct xdrm_atomic_state *st)
{
	struct xr *x = dev->priv;
	const struct xdrm_plane_state *p = x->primary->state, *new, *old;
	const struct drm_mode_rect *clips;
	struct xdrm_rect r;
	unsigned i, n;
	bool all;

	if (dev->master == NULL)
		return;		/* the screen is the console's */
	if (!x->crtc->state->active) {
		/* Only if it was on: not for a client that has yet to start. */
		if (x->showing)
			light_off(x);
		show_firmware(x);
		return;
	}
	all = st == NULL || !x->showing;
	if (!x->showing) {
		wr(x, XR_GRPH_FLIP_CTL(x->c), 0);
		wr(x, XR_MASTER_UPDATE(x->c), 0);
		x->showing = true;
	}
	/* With a cursor the core brings along every plane on the CRTC, changed
	 * or not: to copy the picture for that would cost a whole frame. */
	if (all)
		new = p;
	else
		new = st->legacy_cursor ? NULL : st->planes[x->primary->index];
	if (new != NULL) {
		old = all ? NULL : st->old_planes[x->primary->index];
		clips = xdrm_plane_damage(p, &n);
		if (old == NULL || old->fb == NULL || clips == NULL ||
		    old->src_x != p->src_x || old->src_y != p->src_y)
			damage(x, whole(x));
		else
			for (i = 0; i < n; i++) {
				r.x1 = clips[i].x1 - (int32_t)(p->src_x >> 16);
				r.y1 = clips[i].y1 - (int32_t)(p->src_y >> 16);
				r.x2 = clips[i].x2 - (int32_t)(p->src_x >> 16);
				r.y2 = clips[i].y2 - (int32_t)(p->src_y >> 16);
				damage(x, r);
			}
		show_primary(x);
	}
	if (all || st->planes[x->cursor->index] != NULL)
		show_cursor(x);
	if (x->light.off) {
		wait_flip(x);	/* not with the console's picture */
		light_on(x);
	}
}

/* ── Driver hooks ────────────────────────────────────────────────────── */

static bool
one_to_one(const struct xdrm_plane_state *s)
{

	return (s->src_w == s->crtc_w << 16 && s->src_h == s->crtc_h << 16 &&
	    (s->src_x & 0xffff) == 0 && (s->src_y & 0xffff) == 0);
}

static int
xr_check(struct xdrm_device *dev, struct xdrm_atomic_state *st)
{
	struct xr *x = dev->priv;
	const struct xdrm_crtc_state *cs = st->crtcs[0] ? st->crtcs[0] :
	    x->crtc->state;
	const struct xdrm_plane_state *p = st->planes[x->primary->index] ?
	    st->planes[x->primary->index] : x->primary->state;
	const struct xdrm_plane_state *c = st->planes[x->cursor->index] ?
	    st->planes[x->cursor->index] : x->cursor->state;

	/* The one mode. */
	if (cs->enable && (cs->mode.hdisplay != x->fw.hdisplay ||
	    cs->mode.vdisplay != x->fw.vdisplay))
		return (EINVAL);
	if (cs->active && (!p->visible || p->crtc_x != 0 || p->crtc_y != 0 ||
	    p->crtc_w != x->fw.hdisplay || p->crtc_h != x->fw.vdisplay ||
	    !one_to_one(p)))
		return (EINVAL);
	if (c->fb != NULL && (c->fb->width > CURSOR_DIM ||
	    c->fb->height > CURSOR_DIM || c->src_x != 0 || c->src_y != 0 ||
	    c->crtc_w != c->fb->width || c->crtc_h != c->fb->height ||
	    !one_to_one(c)))
		return (EINVAL);
	return (0);
}

static void
xr_commit(struct xdrm_device *dev, struct xdrm_atomic_state *st)
{

	show(dev, st);
}

/* Without a master nobody draws: on a VT switch, say. */
static void
xr_master(struct xdrm_device *dev, bool there)
{

	if (there)
		show(dev, NULL);
	else {
		show_firmware(dev->priv);
		light_on(dev->priv);
	}
}

/* Drawn into what is shown: the display has a copy, so a new one. */
static void
xr_dirty(struct xdrm_device *dev, struct xdrm_framebuffer *fb,
    const struct drm_clip_rect *clips, unsigned n)
{
	struct xr *x = dev->priv;
	const struct xdrm_plane_state *p = x->primary->state;
	struct xdrm_rect r;
	unsigned i;

	if (!x->showing)
		return;
	if (x->cursor->state->fb == fb)
		show_cursor(x);
	if (p->fb != fb)
		return;
	if (n == 0)
		damage(x, whole(x));
	for (i = 0; i < n; i++) {
		r.x1 = clips[i].x1 - (int32_t)(p->src_x >> 16);
		r.y1 = clips[i].y1 - (int32_t)(p->src_y >> 16);
		r.x2 = clips[i].x2 - (int32_t)(p->src_x >> 16);
		r.y2 = clips[i].y2 - (int32_t)(p->src_y >> 16);
		damage(x, r);
	}
	show_primary(x);
}

static uint64_t
xr_vblank_elapsed(struct xdrm_device *dev, struct xdrm_crtc *c)
{
	struct xr *x = dev->priv;
	uint32_t pos = rd(x, XR_CRTC_POSITION(x->c));
	uint32_t line = XR_START(pos);

	(void)c;
	if (line >= x->fw.vtotal)
		return (UINT64_MAX);
	line = (line + x->fw.vtotal - x->vblank_line) % x->fw.vtotal;
	return (((uint64_t)line * x->fw.htotal + XR_END(pos)) * 1000000 /
	    x->clock_khz);
}

static void
xr_release(struct xdrm_device *dev)
{
	struct xr *x = dev->priv;

	if (x != NULL) {
		show_firmware(x);
		light_on(x);
		if (x->light.changed)
			light_level(x, x->light.fw_level);
		if (x->wake != NULL)
			xdrm_free(x->wake);
		xdrm_free(x);
	}
}

/* ── Sleep ───────────────────────────────────────────────────────────── */

static void
say_why(struct xr *x, const char *what, const char *why)
{
	char line[128];

	snprintf(line, sizeof(line), "%s: %s", what, why);
	say(x, line);
}

int
xr_display_suspend(struct xdrm_device *dev)
{
	struct xr *x = dev->priv;
	const char *why = x->no_wake;

	xdrm_lock_lock(dev->lock);
	if (why == NULL)
		why = xr_wake_ask(x->wake);
	if (why == NULL) {
		hide_cursor(x);
		x->was_dark = x->light.off;
		if (x->light.ours)
			light_off(x);
		else
			xr_wake_light(x->wake, false);
		xr_wake_down(x->wake);
	}
	xdrm_lock_unlock(dev->lock);
	if (why == NULL)
		return (0);
	say_why(x, "sleep refused", why);
	return (EOPNOTSUPP);
}

/* The card forgot everything, its memory's contents too. */
int
xr_display_resume(struct xdrm_device *dev)
{
	struct xr *x = dev->priv;
	const char *why;
	bool ours;

	xdrm_lock_lock(dev->lock);
	why = x->wake != NULL ? xr_wake_up(x->wake) : x->no_wake;
	if (why == NULL) {
		x->cursor_on = x->cursor_loaded = false;
		cursor_control(x, XR_CUR_ARGB);
		x->now = 0;
		if (x->light.ours)
			light_level(x, x->light.level);
		/* The console's first, as on giving the screen back: its
		 * registers are what the driver starts from. */
		ours = x->showing;
		x->showing = true;
		x->pictures = 0;
		show_firmware(x);
		if (ours)
			show(dev, NULL);	/* and lights it */
		if (!x->light.ours)
			xr_wake_light(x->wake, true);
		else if (!x->was_dark)
			light_on(x);
	}
	xdrm_lock_unlock(dev->lock);
	if (why == NULL)
		return (0);
	say_why(x, "wake", why);
	return (EIO);
}

static const struct xdrm_driver xr_driver = {
	.name = "xdrm_radeon",
	.desc = "FreeBSD-X Radeon display driver",
	.date = "20261215",
	.major = 1,
	.minor = 0,
	.patchlevel = 0,
	.atomic_check = xr_check,
	.atomic_commit = xr_commit,
	.master_changed = xr_master,
	.vblank_elapsed = xr_vblank_elapsed,
	.dirty = xr_dirty,
	.brightness = xr_brightness,
	.set_brightness = xr_set_brightness,
	.release = xr_release,
};

/* ── Setting up ──────────────────────────────────────────────────────── */

/*
 * Where the scan is, in pixels since the frame counter was 0, and when. Only
 * from the upper half of the picture: the counter goes on somewhere in the
 * blanking, so there it belongs to the line read. False: it does not move.
 */
static bool
scan_at(struct xr *x, uint32_t *frame, uint32_t *pixel, uint64_t *when)
{
	uint32_t first = x->vblank_line - x->fw.vdisplay, pos;
	int i;

	for (i = 0; i < 1000; i++) {
		pos = rd(x, XR_CRTC_POSITION(x->c));
		*when = xdrm_now_ns();
		if (XR_START(pos) >= first &&
		    XR_START(pos) < first + x->fw.vdisplay / 2) {
			*frame = rd(x, XR_CRTC_FRAMES(x->c)) & XR_FRAMES_MASK;
			*pixel = XR_START(pos) * x->fw.htotal + XR_END(pos);
			return (true);
		}
		x->hw.delay_us(x->hw.arg, 100);
	}
	return (false);
}

/* The pixel clock, against the system's: what the PLL says is not read. */
static const char *
measure_clock(struct xr *x)
{
	uint64_t t0, t1, pixels;
	uint32_t f0, f1, p0, p1, hz;

	if (!scan_at(x, &f0, &p0, &t0))
		return ("the screen does not scan");
	x->hw.delay_us(x->hw.arg, 250000);
	if (!scan_at(x, &f1, &p1, &t1))
		return ("the screen does not scan");
	pixels = (uint64_t)((f1 - f0) & XR_FRAMES_MASK) * x->fw.htotal *
	    x->fw.vtotal + p1 - p0;
	x->clock_khz = (uint32_t)(pixels * 1000000 / (t1 - t0));
	hz = (uint32_t)((uint64_t)x->clock_khz * 1000 /
	    ((uint64_t)x->fw.htotal * x->fw.vtotal));
	if (hz < 20 || hz > 250)
		return ("the screen's refresh rate makes no sense");
	return (NULL);
}

static void
fill_mode(struct drm_mode_modeinfo *m, const struct xr *x)
{
	const struct xr_crtc *p = &x->fw;
	uint32_t total = p->htotal * p->vtotal;

	xdrm_mode_simple(m, p->hdisplay, p->vdisplay,
	    (uint32_t)(((uint64_t)x->clock_khz * 1000 + total / 2) / total));
	m->clock = x->clock_khz;
	m->hsync_start = (uint16_t)p->hsync_start;
	m->hsync_end = (uint16_t)p->hsync_end;
	m->htotal = (uint16_t)p->htotal;
	m->vsync_start = (uint16_t)p->vsync_start;
	m->vsync_end = (uint16_t)p->vsync_end;
	m->vtotal = (uint16_t)p->vtotal;
}

static uint32_t
connector_type(const struct xr_crtc *p)
{

	if (p->be < 0)
		return (DRM_MODE_CONNECTOR_Unknown);
	switch (p->mode) {
	case XR_MODE_DP:
	case XR_MODE_DP_MST:
		return (DRM_MODE_CONNECTOR_DisplayPort);
	case XR_MODE_LVDS:
		return (DRM_MODE_CONNECTOR_LVDS);
	case XR_MODE_DVI:
		return (DRM_MODE_CONNECTOR_DVID);
	case XR_MODE_HDMI:
		return (DRM_MODE_CONNECTOR_HDMIA);
	default:
		return (DRM_MODE_CONNECTOR_Unknown);
	}
}

/* Is there room for our pictures, clear of the firmware's? */
static const char *
memory_blocker(const struct xr_hw *hw, const struct xr_state *st,
    const struct xr_crtc *p)
{
	uint64_t bytes = (uint64_t)p->pitch * p->vdisplay * 4;

	if (hw->vram_size < OURS_END ||
	    (uint64_t)st->vram_mb << 20 < OURS_END)
		return ("too little video memory");
	if (bytes > PICTURE_SIZE)
		return ("the screen is too big");
	if (p->vram_off + bytes > PICTURE_BASE)
		return ("the firmware's framebuffer is in our way");
	return (NULL);
}

int
xr_create(const struct xr_hw *hw, struct xdrm_device **out, const char **why)
{
	struct xdrm_device *dev;
	struct xdrm_encoder *enc;
	struct xdrm_connector *conn;
	struct xr_state st;
	struct xr *x;
	const char *line;
	unsigned c = 0, i, n = 0;
	int error;

	*why = NULL;
	xr_readout(hw->rd, hw->arg, &st);
	for (i = 0; i < XR_CRTCS; i++)
		if (st.crtc[i].active) {
			c = i;
			n++;
		}
	if (!st.posted)
		*why = "the card was never set up";
	else if (n == 0)
		*why = "no screen is on";
	else if (n > 1)
		*why = "more than one screen is on";
	else if ((*why = xr_takeover_blocker(&st.crtc[c])) == NULL &&
	    (*why = memory_blocker(hw, &st, &st.crtc[c])) == NULL &&
	    (hw->rd(hw->arg, XR_GRPH_UPDATE(c)) & XR_GRPH_LOCK) != 0)
		*why = "the firmware left the picture locked";
	if (*why != NULL)
		return (ENODEV);

	x = xdrm_zalloc(sizeof(*x));
	if (x == NULL)
		return (ENOMEM);
	x->hw = *hw;
	x->c = c;
	x->fw = st.crtc[c];
	x->vram_start = st.vram_start;
	x->vblank_line = XR_START(rd(x, XR_CRTC_V_BLANK(c)));
	x->fw_flip_ctl = rd(x, XR_GRPH_FLIP_CTL(c));
	x->fw_update_mode = rd(x, XR_MASTER_UPDATE(c));
	if ((*why = measure_clock(x)) != NULL) {
		xdrm_free(x);
		return (ENODEV);
	}
	x->wake = xdrm_zalloc(sizeof(*x->wake));
	if (x->wake == NULL)
		x->no_wake = "no memory";
	else if ((x->no_wake = xr_wake_init(x->wake, &x->hw, &x->fw, c,
	    x->clock_khz)) != NULL) {
		xdrm_free(x->wake);
		x->wake = NULL;
	}
	if (hw->light && (line = light_blocker(x)) != NULL)
		say(x, line);

	dev = xdrm_device_alloc(&xr_driver, x);
	if (dev == NULL) {
		if (x->wake != NULL)
			xdrm_free(x->wake);
		xdrm_free(x);
		return (ENOMEM);
	}
	dev->max_width = dev->max_height = 8192;
	dev->cursor_width = dev->cursor_height = CURSOR_DIM;
	error = ENOMEM;
	x->primary = xdrm_plane_create(dev, DRM_PLANE_TYPE_PRIMARY, 1,
	    primary_formats, XDRM_ARRAY_SIZE(primary_formats));
	x->cursor = xdrm_plane_create(dev, DRM_PLANE_TYPE_CURSOR, 1,
	    cursor_formats, XDRM_ARRAY_SIZE(cursor_formats));
	if (x->primary == NULL || x->cursor == NULL)
		goto fail;
	x->cursor->max_w = x->cursor->max_h = CURSOR_DIM;
	x->crtc = xdrm_crtc_create(dev, x->primary, x->cursor);
	enc = xdrm_encoder_create(dev, x->fw.be >= 0 &&
	    x->fw.mode == XR_MODE_LVDS ? DRM_MODE_ENCODER_LVDS :
	    DRM_MODE_ENCODER_TMDS, 1);
	conn = xdrm_connector_create(dev, connector_type(&x->fw), 1);
	if (x->crtc == NULL || enc == NULL || conn == NULL)
		goto fail;
	conn->status = XDRM_CONNECTED;
	/* The panel has not been asked how big it is: assume 96 dpi. */
	conn->mm_width = x->fw.hdisplay * 254 / 960;
	conn->mm_height = x->fw.vdisplay * 254 / 960;
	conn->nmodes = 1;
	fill_mode(&conn->modes[0], x);
	error = xdrm_device_init(dev);
	if (error != 0)
		goto fail;
	*out = dev;
	return (0);
fail:
	xdrm_device_free(dev);	/* release frees x */
	return (error);
}
