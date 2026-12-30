/*
 * xdrm_intel — a monitor next to the panel: the second screen.
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The FreeBSD-X Project
 *
 * Pipe B with a plane and a cursor, on whichever HDMI socket a program
 * picks; one monitor at a time. The panel's side of it (sharing the display
 * buffer, no deep sleep) is in xi_drv.c, which calls this with the device's
 * lock held. Register use follows Linux's i915 (MIT).
 */
#include "xi_mon.h"
#include "xi_regs.h"

#define PIPE		1
#define PLL		1
#define CUR_BLOCKS	32

static inline uint32_t
rd(const struct xi_mon *m, uint32_t reg)
{

	return (m->hw->rd(m->hw->arg, reg));
}

static inline void
wr(const struct xi_mon *m, uint32_t reg, uint32_t val)
{

	m->hw->wr(m->hw->arg, reg, val);
}

/* Until what was written has been taken up at a vblank. */
static void
wait_frame(const struct xi_mon *m)
{
	uint32_t start = rd(m, XI_FRMCOUNT(PIPE));
	int i;

	for (i = 0; i < 100 && rd(m, XI_FRMCOUNT(PIPE)) == start; i++)
		m->hw->delay_us(m->hw->arg, 1000);
}

/* ── What programs see ───────────────────────────────────────────────── */

/* The display clock, kHz: no pipe can take pixels faster. */
static unsigned
cdclk(const struct xi_mon *m)
{

	return ((rd(m, XI_CDCLK_CTL) & 0x7ff) * 500 + 1000);
}

/*
 * The monitor's own mode was too fast for this socket (a 4K television at
 * 60 Hz): first, the one most like it of those left. As sharp as can be,
 * one its screen shows whole pixels of (1920x1080 on a 4K one, not
 * 2560x1440, which it would blur); at its rate, or near it; not a slow one.
 */
static void
put_first(struct drm_mode_modeinfo *kept, unsigned n,
    const struct drm_mode_modeinfo *own)
{
	struct drm_mode_modeinfo t;
	unsigned i, best = 0;
	uint64_t s, top = 0;

	if (n < 2)
		return;
	for (i = 0; i < n; i++) {
		const struct drm_mode_modeinfo *k = &kept[i];
		unsigned off = k->vrefresh > own->vrefresh ?
		    k->vrefresh - own->vrefresh : own->vrefresh - k->vrefresh;
		bool whole = k->hdisplay != 0 && k->vdisplay != 0 &&
		    own->hdisplay % k->hdisplay == 0 &&
		    own->vdisplay % k->vdisplay == 0;

		/* fast enough, whole pixels, size, rate, the slower clock */
		s = (uint64_t)(k->vrefresh >= 50) << 62 | (uint64_t)whole << 61 |
		    (uint64_t)k->hdisplay * k->vdisplay << 16 |
		    (uint64_t)(255 - (off < 255 ? off : 255)) << 8 |
		    (k->clock < own->clock ? 1 : 0);
		if (s > top) {
			top = s;
			best = i;
		}
	}
	t = kept[best];
	memmove(&kept[1], &kept[0], best * sizeof(kept[0]));
	kept[0] = t;
	for (i = 0; i < n; i++)
		kept[i].type &= ~DRM_MODE_TYPE_PREFERRED;
	kept[0].type |= DRM_MODE_TYPE_PREFERRED;
}

int
xi_mon_create(struct xi_mon *m)
{
	struct xdrm_encoder *enc;
	struct xdrm_connector *c;
	unsigned i;

	/* Read while the firmware's power well 2 is on: before deep sleep has
	 * ever turned it off (and the value with it). */
	if (rd(m, XI_PWR_WELL_CTL2) & XI_PW2_ON)
		m->aud_freq = rd(m, XI_AUD_FREQ);
	for (i = 0; i < m->ports->n; i++) {
		const struct xi_vbt_port *p = &m->ports->at[i].port;

		if (!p->hdmi || p->lspcon || p->ddc_pin == 0 ||
		    p->lanes_reversed || p->hpd_invert || m->nconns == 3)
			continue;
		if (m->crtc == NULL) {
			m->primary = xdrm_plane_create(m->dev,
			    DRM_PLANE_TYPE_PRIMARY, 1u << PIPE,
			    xi_primary_formats, 2);
			m->cursor = xdrm_plane_create(m->dev,
			    DRM_PLANE_TYPE_CURSOR, 1u << PIPE,
			    xi_cursor_formats, 1);
			if (m->primary == NULL || m->cursor == NULL)
				return (ENOMEM);
			m->primary->modifiers = xi_primary_modifiers;
			m->primary->nmodifiers = 2;
			m->crtc = xdrm_crtc_create(m->dev, m->primary,
			    m->cursor);
			if (m->crtc == NULL)
				return (ENOMEM);
		}
		enc = xdrm_encoder_create(m->dev, DRM_MODE_ENCODER_TMDS,
		    1u << PIPE);
		if (enc == NULL)
			return (ENOMEM);
		c = xdrm_connector_create(m->dev, DRM_MODE_CONNECTOR_HDMIA,
		    1u << enc->index);
		if (c == NULL)
			return (ENOMEM);
		c->status = XDRM_DISCONNECTED;
		m->conns[m->nconns].conn = c;
		m->conns[m->nconns++].at = i;
	}
	return (0);
}

void
xi_mon_seen(struct xi_mon *m)
{
	struct drm_mode_modeinfo modes[XDRM_MAX_MODES];
	unsigned i, k, n;

	for (i = 0; i < m->nconns; i++) {
		struct xdrm_connector *c = m->conns[i].conn;
		const struct xi_monitor *mon =
		    &m->ports->at[m->conns[i].at].mon;
		bool same = mon->edid_len == m->conns[i].told &&
		    (mon->edid_len == 0 || (c->edid != NULL &&
		    memcmp(c->edid->data, mon->edid, mon->edid_len) == 0));

		c->status = mon->plugged ? XDRM_CONNECTED : XDRM_DISCONNECTED;
		if (same && (mon->edid_len > 0 || mon->plugged ==
		    (c->nmodes > 0)))
			continue;
		m->failed = false;	/* another one: worth a try */
		m->conns[i].told = mon->edid_len;
		(void)xdrm_connector_set_edid(m->dev, c,
		    mon->edid_len > 0 ? mon->edid : NULL, mon->edid_len);
		c->nmodes = 0;
		n = mon->edid_len > 0 ? xdrm_edid_modes(mon->edid,
		    mon->edid_len, modes, XDRM_MAX_MODES) : 0;
		for (k = 0; k < n; k++)
			if (xi_hdmi_check(&modes[k]) == NULL &&
			    modes[k].clock <= cdclk(m))
				c->modes[c->nmodes++] = modes[k];
		if (n > 0 && (c->nmodes == 0 ||
		    memcmp(&c->modes[0], &modes[0], sizeof(modes[0])) != 0))
			put_first(c->modes, c->nmodes, &modes[0]);
		if (c->nmodes == 0 && mon->plugged) {
			/* It doesn't say: what every one can. */
			struct drm_mode_modeinfo *v = &c->modes[0];

			xdrm_mode_simple(v, 640, 480, 60);
			v->clock = 25175;
			v->hsync_start = 656;
			v->hsync_end = 752;
			v->htotal = 800;
			v->vsync_start = 490;
			v->vsync_end = 492;
			v->vtotal = 525;
			v->flags = DRM_MODE_FLAG_NHSYNC | DRM_MODE_FLAG_NVSYNC;
			c->nmodes = 1;
		}
	}
}

/* ── Checks ──────────────────────────────────────────────────────────── */

static void
wm_plane(const struct xi_mon *m, const struct drm_mode_modeinfo *mode,
    uint32_t width, uint64_t mod, struct xi_wm_plane *p)
{

	*p = (struct xi_wm_plane){
		.width = width, .cpp = 4, .htotal = mode->htotal,
		.pixel_khz = mode->clock,
		.x_tiled = mod == I915_FORMAT_MOD_X_TILED,
		.y_tiled = mod == I915_FORMAT_MOD_Y_TILED,
		.ipc = (rd(m, XI_DISP_ARB_CTL2) & XI_IPC_ENABLE) != 0,
	};
}

/* The one connector on it, as an index of ours; or -1. */
static int
its_connector(const struct xi_mon *m, uint32_t mask)
{
	unsigned i;

	for (i = 0; i < m->nconns; i++)
		if (mask == 1u << m->conns[i].conn->index)
			return ((int)i);
	return (-1);
}

int
xi_mon_check(const struct xi_mon *m, const struct xdrm_atomic_state *st)
{
	const struct xdrm_crtc_state *cs;
	const struct xdrm_plane_state *p, *c;
	struct xi_wm_level lv[XI_WM_NLEVELS];
	struct xi_wm_plane wp;
	uint32_t blocks = m->blocks - CUR_BLOCKS;

	if (m->crtc == NULL)
		return (0);
	cs = st->crtcs[m->crtc->index] ? st->crtcs[m->crtc->index] :
	    m->crtc->state;
	p = st->planes[m->primary->index] ? st->planes[m->primary->index] :
	    m->primary->state;
	c = st->planes[m->cursor->index] ? st->planes[m->cursor->index] :
	    m->cursor->state;
	if (cs->enable && (xi_hdmi_check(&cs->mode) != NULL ||
	    cs->mode.clock > cdclk(m) ||
	    its_connector(m, cs->connector_mask) < 0))
		return (EINVAL);
	if (cs->active && !xi_covers(p, cs->mode.hdisplay, cs->mode.vdisplay))
		return (EINVAL);
	if (p->fb != NULL && !xi_picture_ok(p))
		return (EINVAL);
	if (c->fb != NULL && !xi_cursor_ok(c))
		return (EINVAL);
	if (cs->active && p->fb != NULL) {
		wm_plane(m, &cs->mode, cs->mode.hdisplay, p->fb->modifier, &wp);
		if (xi_wm_levels(&wp, m->lat, blocks, lv) == 0 ||
		    lv[0].blocks + (cs->mode.hdisplay * 4u + 511) / 512 > blocks)
			return (EINVAL);
	}
	return (0);
}

bool
xi_mon_wanted(const struct xi_mon *m)
{

	return (m->crtc != NULL && m->crtc->state->active &&
	    m->primary->state->fb != NULL &&
	    its_connector(m, m->crtc->state->connector_mask) >= 0);
}

static unsigned
wanted_port(const struct xi_mon *m)
{
	int i = its_connector(m, m->crtc->state->connector_mask);

	return ((unsigned)(m->ports->at[m->conns[i].at].port.ddi - 'A'));
}

/* The same picture timings on the same socket (names and such aside). */
static bool
as_wanted(const struct xi_mon *m)
{
	const struct drm_mode_modeinfo *a = &m->mode, *b = &m->crtc->state->mode;

	return (a->clock == b->clock && a->hdisplay == b->hdisplay &&
	    a->hsync_start == b->hsync_start && a->hsync_end == b->hsync_end &&
	    a->htotal == b->htotal && a->vdisplay == b->vdisplay &&
	    a->vsync_start == b->vsync_start && a->vsync_end == b->vsync_end &&
	    a->vtotal == b->vtotal && a->flags == b->flags &&
	    m->h.port == wanted_port(m));
}

int
xi_mon_asleep_at(const struct xi_mon *m)
{
	int i;

	if (m->crtc == NULL || m->crtc->state->active)
		return (-1);
	i = its_connector(m, m->crtc->state->connector_mask);
	return (i < 0 ? -1 : (int)m->conns[i].at);
}

bool
xi_mon_stale(const struct xi_mon *m)
{

	return (m->lit && (!xi_mon_wanted(m) || !as_wanted(m)));
}

bool
xi_mon_in(const struct xi_mon *m, const struct xdrm_atomic_state *st)
{
	unsigned i;

	if (m->crtc == NULL)
		return (false);
	if (st == NULL || st->crtcs[m->crtc->index] != NULL ||
	    st->planes[m->primary->index] != NULL ||
	    st->planes[m->cursor->index] != NULL)
		return (true);
	for (i = 0; i < m->nconns; i++)
		if (st->conns[m->conns[i].conn->index] != NULL)
			return (true);
	return (false);
}

/* ── On and off ──────────────────────────────────────────────────────── */

/*
 * A television takes its own modes to use 16 to 235 for black to white,
 * unless it can be told otherwise: the pipe makes it so then.
 */
static void
colours(struct xi_mon *m)
{
	uint8_t avi[XI_AVI_SIZE];
	unsigned i;

	xi_hdmi_avi(&m->mode, m->h.sink.range, avi);
	m->squeeze = m->h.sink.hdmi && !m->h.sink.range && avi[7] > 1;
	if (!m->squeeze)
		return;
	for (i = 0; i < 3; i++) {
		wr(m, XI_CSC_PREOFF(PIPE, i), 0);
		/* Each colour from itself alone, times 219/255... */
		wr(m, XI_CSC_COEFF(PIPE, i * 2), i == 0 ?
		    XI_CSC_219 << 16 : i == 1 ? XI_CSC_219 : 0);
		wr(m, XI_CSC_COEFF(PIPE, i * 2 + 1), i == 2 ?
		    XI_CSC_219 << 16 : 0);
	}
	for (i = 0; i < 3; i++)
		wr(m, XI_CSC_POSTOFF(PIPE, i), XI_CSC_16);	/* ...and 16 */
	wr(m, XI_CSC_MODE(PIPE), 0);		/* arms */
}

static void
watermarks(struct xi_mon *m, uint64_t mod)
{
	struct xi_wm_level lv[XI_WM_NLEVELS];
	struct xi_wm_plane p;
	unsigned l;

	wm_plane(m, &m->mode, m->mode.hdisplay, mod, &p);
	(void)xi_wm_levels(&p, m->lat, m->last - m->first + 1 - CUR_BLOCKS, lv);
	for (l = 0; l < XI_WM_NLEVELS; l++)
		wr(m, XI_PLANE_WM(PIPE, l), xi_wm_reg(&lv[l]));
	wr(m, XI_PLANE_WM_TRANS(PIPE), 0);
	m->wm_set = true;
	m->wm_mod = mod;
}

const char *
xi_mon_on(struct xi_mon *m, uint32_t first, uint32_t last)
{
	const struct xi_ports *ps = m->ports;
	struct xi_wm_level lv[XI_WM_NLEVELS];
	struct xi_wm_plane p;
	const char *why;
	unsigned l, i;

	i = m->conns[its_connector(m, m->crtc->state->connector_mask)].at;
	m->mode = m->crtc->state->mode;
	m->h = (struct xi_hdmi){ .pipe = PIPE, .pll = PLL,
	    .port = wanted_port(m), .level = ps->at[i].port.hdmi_level,
	    .aud_freq = m->aud_freq };
	xi_hdmi_sink(ps->at[i].mon.edid, ps->at[i].mon.edid_len, &m->h.sink);
	why = xi_hdmi_on(m->hw, &m->h, &m->mode);
	m->failed = why != NULL;
	if (why != NULL)
		return (why);
	m->lit = true;
	m->first = first;
	m->last = last;
	m->wm_set = false;
	m->cursor_on = false;
	colours(m);
	/* The cursor's part is the end of it, as the panel's is. */
	wr(m, XI_PLANE_BUF_CFG(PIPE), XI_BUF_CFG(first, last - CUR_BLOCKS));
	wr(m, XI_CUR_BUF_CFG(PIPE), XI_BUF_CFG(last - CUR_BLOCKS + 1, last));
	wm_plane(m, &m->mode, 256, DRM_FORMAT_MOD_LINEAR, &p);
	(void)xi_wm_levels(&p, m->lat, CUR_BLOCKS, lv);
	for (l = 0; l < XI_WM_NLEVELS; l++)
		wr(m, XI_CUR_WM(PIPE, l), xi_wm_reg(&lv[l]));
	wr(m, XI_CUR_WM_TRANS(PIPE), 0);
	/* Running dry is noted, and interrupts nobody. */
	if (!(rd(m, XI_DE_PIPE_IER(PIPE)) & XI_PIPE_UNDERRUN)) {
		wr(m, XI_DE_PIPE_IMR(PIPE), ~XI_PIPE_UNDERRUN);
		wr(m, XI_DE_PIPE_IIR(PIPE), XI_PIPE_UNDERRUN);
	}
	return (NULL);
}

static void
show_primary(struct xi_mon *m)
{
	const struct xdrm_plane_state *s = m->primary->state;
	const struct xdrm_framebuffer *fb = s->fb;
	uint32_t addr, ctl = XI_PLANE_ENABLE | XI_PLANE_FMT_8888 << 24 |
	    XI_PLANE_NO_GAMMA;

	addr = xi_bind(m->hw, m->surf, XI_SURF_SLOTS, XI_MON_BASE,
	    XI_SURF_SLOT_SIZE, &m->surf_now, fb->gem[0],
	    (size_t)xi_fb_bytes(fb));
	if (fb->format == DRM_FORMAT_XBGR8888)
		ctl |= XI_PLANE_RGBX;
	if (fb->modifier == I915_FORMAT_MOD_X_TILED)
		ctl |= XI_PLANE_TILED_X;
	else if (fb->modifier == I915_FORMAT_MOD_Y_TILED)
		ctl |= XI_PLANE_TILED_Y;
	if (m->squeeze)
		ctl |= XI_PLANE_CSC;
	if (!m->wm_set || m->wm_mod != fb->modifier)
		watermarks(m, fb->modifier);
	wr(m, XI_PLANE_STRIDE(PIPE), fb->pitches[0] /
	    xi_stride_unit(fb->modifier));
	wr(m, XI_PLANE_POS(PIPE), 0);
	wr(m, XI_PLANE_SIZE(PIPE), (m->mode.vdisplay - 1u) << 16 |
	    (m->mode.hdisplay - 1u));
	wr(m, XI_PLANE_OFFSET(PIPE), (s->src_y >> 16) << 16 | s->src_x >> 16);
	wr(m, XI_PLANE_CTL(PIPE), ctl);
	wr(m, XI_PLANE_SURF(PIPE), addr);	/* arms all of it */
}

static void
show_cursor(struct xi_mon *m)
{
	const struct xdrm_plane_state *s = m->cursor->state;
	uint32_t addr, mode;

	if (s->fb == NULL || !s->visible) {
		if (!m->cursor_on)
			return;
		m->cursor_on = false;
		wr(m, XI_CURCNTR(PIPE), 0);
		wr(m, XI_CURPOS(PIPE), 0);
		wr(m, XI_CURBASE(PIPE), 0);
		return;
	}
	addr = xi_bind(m->hw, m->cur, XI_CUR_SLOTS, XI_MON_CUR_BASE,
	    XI_CUR_SLOT_SIZE, &m->cur_now, s->fb->gem[0],
	    (size_t)s->fb->pitches[0] * s->fb->height);
	mode = s->fb->width == 64 ? XI_CUR_64_ARGB :
	    s->fb->width == 128 ? XI_CUR_128_ARGB : XI_CUR_256_ARGB;
	wr(m, XI_CUR_FBC_CTL(PIPE), 0);
	wr(m, XI_CURCNTR(PIPE), mode | (m->squeeze ? XI_CUR_CSC : 0));
	wr(m, XI_CURPOS(PIPE), XI_CURPOS_FIELD(s->crtc_y) << 16 |
	    XI_CURPOS_FIELD(s->crtc_x));
	wr(m, XI_CURBASE(PIPE), addr);		/* arms */
	m->cursor_on = true;
}

unsigned
xi_mon_underruns(struct xi_mon *m)
{

	if (m->lit && (rd(m, XI_DE_PIPE_IIR(PIPE)) & XI_PIPE_UNDERRUN)) {
		wr(m, XI_DE_PIPE_IIR(PIPE), XI_PIPE_UNDERRUN);
		m->underruns++;
	}
	return (m->underruns);
}

void
xi_mon_show(struct xi_mon *m, const struct xdrm_atomic_state *st)
{

	if (!m->lit)
		return;
	(void)xi_mon_underruns(m);
	if (st == NULL || st->planes[m->primary->index] != NULL)
		show_primary(m);
	if (st == NULL || st->planes[m->cursor->index] != NULL)
		show_cursor(m);
}

void
xi_mon_off(struct xi_mon *m)
{
	unsigned i;

	if (!m->lit)
		return;
	m->lit = false;
	wr(m, XI_CURCNTR(PIPE), 0);
	wr(m, XI_CURBASE(PIPE), 0);
	wr(m, XI_PLANE_CTL(PIPE), 0);
	wr(m, XI_PLANE_SURF(PIPE), 0);
	wait_frame(m);			/* it reads nothing any more */
	wr(m, XI_PLANE_BUF_CFG(PIPE), 0);
	wr(m, XI_CUR_BUF_CFG(PIPE), 0);
	if (!xi_hdmi_off(m->hw, &m->h) && m->hw->log != NULL)
		m->hw->log(m->hw->arg, "the monitor's pipe did not stop in time");
	for (i = 0; i < XI_SURF_SLOTS; i++)
		xi_slot_clear(&m->surf[i]);
	for (i = 0; i < XI_CUR_SLOTS; i++)
		xi_slot_clear(&m->cur[i]);
}

uint64_t
xi_mon_vblank_elapsed(struct xi_mon *m)
{
	unsigned total = m->mode.vtotal, i;
	uint32_t dsl, line;

	if (!m->lit)
		return (UINT64_MAX);
	dsl = rd(m, XI_PIPEDSL(PIPE)) & XI_DSL_MASK;
	/* It can read 0 right before vblank: look again. */
	for (i = 0; dsl == 0 && i < 20; i++)
		dsl = rd(m, XI_PIPEDSL(PIPE)) & XI_DSL_MASK;
	if (dsl >= total)
		return (UINT64_MAX);
	/* The counter is a line behind (two on HDMI); vblank starts after
	 * the last line. */
	line = (dsl + 2 + total - m->mode.vdisplay) % total;
	return ((uint64_t)line * m->mode.htotal * 1000000 / m->mode.clock);
}
