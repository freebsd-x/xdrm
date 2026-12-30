/*
 * xdrm_intel — lighting an HDMI monitor.
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The FreeBSD-X Project
 *
 * On: the power wells (pipes B and C, the port's lanes), a clock from a
 * DPLL to the port and from there to the transcoder, the message about the
 * picture, the timings, the transcoder tied to the port, the pipe, and the
 * port's drivers last. Off the other way round. Register use and order
 * follow Linux's i915 (MIT).
 */
#include "xi_hdmi.h"
#include "xi_pll.h"
#include "xi_regs.h"

static inline uint32_t
rd(const struct xi_hw *hw, uint32_t reg)
{

	return (hw->rd(hw->arg, reg));
}

static inline void
wr(const struct xi_hw *hw, uint32_t reg, uint32_t val)
{

	hw->wr(hw->arg, reg, val);
}

static void
rmw(const struct xi_hw *hw, uint32_t reg, uint32_t clear, uint32_t set)
{

	wr(hw, reg, (rd(hw, reg) & ~clear) | set);
	(void)rd(hw, reg);
}

/* Until these bits read so; false if not within us. */
static bool
until(const struct xi_hw *hw, uint32_t reg, uint32_t bits, uint32_t want,
    unsigned us)
{
	unsigned t;

	for (t = 0; (rd(hw, reg) & bits) != want; t += 50) {
		if (t >= us)
			return (false);
		hw->delay_us(hw->arg, 50);
	}
	return (true);
}

/* ── What the monitor is told, and says ──────────────────────────────── */

void
xi_hdmi_sink(const uint8_t *edid, size_t len, struct xi_hdmi_sink *s)
{
	const uint8_t *b;
	size_t at;
	unsigned i, end, n, tag;

	s->hdmi = s->range = false;
	s->eld_len = 0;
	for (at = 128; at + 128 <= len; at += 128) {
		b = edid + at;
		if (b[0] != 0x02 || b[1] < 3)	/* a CTA-861 block */
			continue;
		end = b[2];			/* its data blocks end there */
		if (end > 127)
			continue;
		for (i = 4; i < end; i += n + 1) {
			n = b[i] & 0x1f;
			tag = b[i] >> 5;
			if (i + n >= end)
				break;
			/* HDMI's own block, by its number: 00-0C-03. */
			if (tag == 3 && n >= 5 && b[i + 1] == 0x03 &&
			    b[i + 2] == 0x0c && b[i + 3] == 0x00)
				s->hdmi = true;
			/* Video capabilities: RGB's range can be said. */
			if (tag == 7 && n >= 2 && b[i + 1] == 0)
				s->range = (b[i + 2] & 0x40) != 0;
		}
	}
	if (s->hdmi)
		s->eld_len = (uint8_t)xi_hdmi_eld(edid, len, s->eld);
}

size_t
xi_hdmi_eld(const uint8_t *edid, size_t len, uint8_t out[XI_ELD_MAX])
{
	const uint8_t *b = NULL, *d;
	size_t at;
	unsigned i, j, k, n, end, tag, name = 0, sads = 0, base;
	uint8_t speakers = 0;

	memset(out, 0, XI_ELD_MAX);
	if (edid == NULL || len < 256)
		return (0);
	for (at = 128; at + 128 <= len && b == NULL; at += 128)
		if (edid[at] == 0x02 && edid[at + 1] >= 3 && edid[at + 2] <= 127)
			b = edid + at;		/* the first CTA-861 block */
	if (b == NULL)
		return (0);
	/* Its name, from the first block's descriptors, up to its newline. */
	for (k = 0; k < 4 && name == 0; k++) {
		d = edid + 54 + 18 * k;
		if (d[0] != 0 || d[1] != 0 || d[3] != 0xfc)
			continue;
		for (j = 0; j < 13 && d[5 + j] != 0x0a && d[5 + j] != 0; j++)
			out[20 + j] = d[5 + j];
		while (j > 0 && out[20 + j - 1] == ' ')
			out[20 + --j] = 0;
		name = j;
	}
	/* The sounds it takes, three bytes each, and its speakers. */
	end = b[2];
	for (i = 4; i < end; i += n + 1) {
		n = b[i] & 0x1f;
		tag = b[i] >> 5;
		if (i + n >= end)
			break;
		if (tag == 1)
			for (j = 0; j + 3 <= n && sads < 15 &&
			    20 + name + 3 * (sads + 1) <= XI_ELD_MAX; j += 3) {
				if ((b[i + 1 + j] >> 3 & 0xf) == 0)
					continue;	/* (no such format) */
				memcpy(out + 20 + name + 3 * sads, b + i + 1 + j, 3);
				sads++;
			}
		if (tag == 4 && n >= 1)
			speakers = b[i + 1] & 0x7f;
	}
	/* "Basic audio" alone: two channels of PCM at 32, 44.1 and 48 kHz. */
	if (sads == 0) {
		if (!(b[3] & 0x40))
			return (0);
		out[20 + name] = 1 << 3 | 1;
		out[21 + name] = 0x07;
		out[22 + name] = 0x07;
		sads = 1;
	}
	base = 16 + name + 3 * sads;		/* from byte 4 on */
	out[0] = 2 << 3;			/* version 2 */
	out[2] = (uint8_t)((base + 3) / 4);	/* in dwords */
	out[4] = (uint8_t)((b[1] & 7) << 5 | name);
	out[5] = (uint8_t)(sads << 4);		/* HDMI, no HDCP said */
	out[7] = speakers != 0 ? speakers : 0x01;	/* front left and right */
	memcpy(out + 16, edid + 8, 4);		/* maker and product */
	return (4 + (size_t)out[2] * 4);
}

/* The televisions' numbers for modes, those a monitor may offer. */
static unsigned
vic_of(const struct drm_mode_modeinfo *m)
{
	static const struct {
		uint16_t w, h, htotal, vtotal, hz;
		uint8_t vic;
	} tab[] = {
		{ 640, 480, 800, 525, 60, 1 },
		{ 720, 480, 858, 525, 60, 3 },
		{ 720, 576, 864, 625, 50, 18 },
		{ 1280, 720, 1650, 750, 60, 4 },
		{ 1280, 720, 1980, 750, 50, 19 },
		{ 1920, 1080, 2200, 1125, 60, 16 },
		{ 1920, 1080, 2640, 1125, 50, 31 },
		{ 1920, 1080, 2750, 1125, 24, 32 },
		{ 1920, 1080, 2640, 1125, 25, 33 },
		{ 1920, 1080, 2200, 1125, 30, 34 },
	};
	unsigned i, hz;

	if (m->htotal == 0 || m->vtotal == 0)
		return (0);
	hz = (m->clock * 1000u / m->htotal + m->vtotal / 2) / m->vtotal;
	for (i = 0; i < sizeof(tab) / sizeof(tab[0]); i++)
		if (tab[i].w == m->hdisplay && tab[i].h == m->vdisplay &&
		    tab[i].htotal == m->htotal && tab[i].vtotal == m->vtotal &&
		    tab[i].hz == hz)
			return (tab[i].vic);
	return (0);
}

void
xi_hdmi_avi(const struct drm_mode_modeinfo *m, bool range,
    uint8_t out[XI_AVI_SIZE])
{
	unsigned i, sum = 0, w = m->hdisplay, h = m->vdisplay;

	memset(out, 0, XI_AVI_SIZE);
	out[0] = 0x82;			/* AVI, version 2, 13 bytes */
	out[1] = 2;
	out[2] = 13;
	out[4] = 1 << 4 | 2;		/* RGB; the shape is said; no
					 * overscan, please */
	out[5] = (w * 9 == h * 16 ? 2 : w * 3 == h * 4 ? 1 : 0) << 4 | 8;
	out[6] = range ? 2 << 2 : 0;	/* 0 to 255 */
	out[7] = (uint8_t)vic_of(m);
	for (i = 0; i < XI_AVI_SIZE; i++)
		sum += out[i];
	out[3] = (uint8_t)(0u - sum);
}

/* ── On ──────────────────────────────────────────────────────────────── */

/*
 * How the port drives its wires (DDI_BUF_TRANS), by the firmware's level,
 * and the current boost that goes with it: Kaby Lake U and H.
 */
static const struct {
	uint32_t lo, hi;
	uint8_t boost;
} levels[] = {
	{ 0x00000018, 0x000000ac, 0 }, { 0x00005012, 0x0000009d, 0 },
	{ 0x00007011, 0x00000088, 0 }, { 0x00000018, 0x000000a1, 0 },
	{ 0x00000018, 0x00000098, 0 }, { 0x00004013, 0x00000088, 0 },
	{ 0x80006012, 0x000000cd, 1 }, { 0x00000018, 0x000000df, 0 },
	{ 0x80003015, 0x000000cd, 1 }, { 0x80003015, 0x000000c0, 1 },
	{ 0x80000018, 0x000000c0, 1 },
};
#define NLEVELS		(sizeof(levels) / sizeof(levels[0]))
#define LEVEL_DEFAULT	8

const char *
xi_hdmi_check(const struct drm_mode_modeinfo *m)
{
	struct xi_pll pll;

	if (m->flags & (DRM_MODE_FLAG_INTERLACE | DRM_MODE_FLAG_DBLSCAN |
	    DRM_MODE_FLAG_DBLCLK))
		return ("not a mode of whole frames");
	if (m->hdisplay < 64 || m->hdisplay > 4096 || m->vdisplay < 64 ||
	    m->vdisplay > 4096 || m->htotal > 8192 || m->vtotal > 8192 ||
	    m->hsync_start < m->hdisplay || m->hsync_end <= m->hsync_start ||
	    m->htotal < m->hsync_end || m->vsync_start < m->vdisplay ||
	    m->vsync_end <= m->vsync_start || m->vtotal < m->vsync_end ||
	    m->htotal == m->hdisplay || m->vtotal == m->vdisplay)
		return ("timings that can't be");
	if (!xi_pll_hdmi(m->clock, &pll))
		return ("a pixel clock HDMI can't have here");
	return (NULL);
}

static bool
power_on(const struct xi_hw *hw, const struct xi_hdmi *h)
{
	unsigned lanes = XI_PW_DDI_A_E + h->port;

	rmw(hw, XI_PWR_WELL_CTL2, 0, XI_PW_REQ(XI_PW_2));
	if (!until(hw, XI_PWR_WELL_CTL2, XI_PW2_ON, XI_PW2_ON, 1000) ||
	    !until(hw, XI_FUSE_STATUS, XI_FUSE_PG(2), XI_FUSE_PG(2), 1000))
		return (false);
	rmw(hw, XI_PWR_WELL_CTL2, 0, XI_PW_REQ(lanes));
	return (until(hw, XI_PWR_WELL_CTL2, XI_PW_STATE(lanes),
	    XI_PW_STATE(lanes), 1000));
}

/* The lanes' power, then the pipes'; the panel needs neither. */
static void
power_off(const struct xi_hw *hw, const struct xi_hdmi *h)
{

	rmw(hw, XI_PWR_WELL_CTL2, XI_PW_REQ(XI_PW_DDI_A_E + h->port), 0);
	rmw(hw, XI_PWR_WELL_CTL2, XI_PW_REQ(XI_PW_2), 0);
}

static void
say_avi(const struct xi_hw *hw, const struct xi_hdmi *h,
    const struct drm_mode_modeinfo *m)
{
	uint8_t avi[XI_AVI_SIZE], raw[XI_DIP_SIZE];
	unsigned t = h->pipe, i;

	wr(hw, XI_DIP_CTL(t), 0);
	(void)rd(hw, XI_DIP_CTL(t));
	if (!h->sink.hdmi)
		return;
	xi_hdmi_avi(m, h->sink.range, avi);
	/* Three bytes, one the hardware fills in, then the rest. All of the
	 * space, or its error codes are wrong; the header goes last. */
	memset(raw, 0, sizeof(raw));
	memcpy(raw, avi, 3);
	memcpy(raw + 4, avi + 3, XI_AVI_SIZE - 3);
	for (i = XI_DIP_SIZE; i > 0; i -= 4)
		wr(hw, XI_DIP_AVI(t) + i - 4, (uint32_t)raw[i - 4] |
		    (uint32_t)raw[i - 3] << 8 | (uint32_t)raw[i - 2] << 16 |
		    (uint32_t)raw[i - 1] << 24);
	wr(hw, XI_DIP_CTL(t), XI_DIP_AVI_ON);
	(void)rd(hw, XI_DIP_CTL(t));
}

static void
timings(const struct xi_hw *hw, unsigned t, const struct drm_mode_modeinfo *m)
{

	wr(hw, XI_PIPESRC(t), (m->hdisplay - 1u) << 16 | (m->vdisplay - 1u));
	wr(hw, XI_PIPE_MISC(t), 0);		/* 8 bits a colour */
	wr(hw, XI_VSYNCSHIFT(t), 0);
	wr(hw, XI_HTOTAL(t), (m->htotal - 1u) << 16 | (m->hdisplay - 1u));
	wr(hw, XI_HBLANK(t), (m->htotal - 1u) << 16 | (m->hdisplay - 1u));
	wr(hw, XI_HSYNC(t), (m->hsync_end - 1u) << 16 | (m->hsync_start - 1u));
	wr(hw, XI_VTOTAL(t), (m->vtotal - 1u) << 16 | (m->vdisplay - 1u));
	wr(hw, XI_VBLANK(t), (m->vtotal - 1u) << 16 | (m->vdisplay - 1u));
	wr(hw, XI_VSYNC(t), (m->vsync_end - 1u) << 16 | (m->vsync_start - 1u));
	wr(hw, XI_TRANS_MULT(t), 0);		/* each pixel once */
	/* A line's time, in eighths of a microsecond. */
	wr(hw, XI_LINETIME(t), (m->htotal * 8000u + m->clock / 2) / m->clock);
}

static void
port_on(const struct xi_hw *hw, const struct xi_hdmi *h)
{
	unsigned p = h->port;
	unsigned l = h->level >= 0 && h->level < (int)NLEVELS ?
	    (unsigned)h->level : LEVEL_DEFAULT;

	wr(hw, XI_DDI_TRANS_LO(p, 9), levels[l].lo);	/* 9 is HDMI's */
	wr(hw, XI_DDI_TRANS_HI(p, 9), levels[l].hi);
	rmw(hw, XI_BOOST, XI_BOOST_MASK(p) | XI_BOOST_OFF(p),
	    levels[l].boost ? (uint32_t)levels[l].boost << (8 + 3 * p) :
	    XI_BOOST_OFF(p));
	/* Workaround 1143: the new levels are taken only so. DDI B's bits
	 * are in transcoder A's register, and so on. */
	rmw(hw, XI_CHICKEN_TRANS(p - 1), 0, XI_TRAIN_OVERRIDE);
	hw->delay_us(hw->arg, 1);
	rmw(hw, XI_CHICKEN_TRANS(p - 1), XI_TRAIN_OVERRIDE, 0);
	/* (The lanes and the swing mean nothing to HDMI.) */
	wr(hw, XI_DDI_BUF_CTL(p), XI_BUF_ENABLE);
	(void)rd(hw, XI_DDI_BUF_CTL(p));
	hw->delay_us(hw->arg, 600);
}

/* ── Sound ─────────────────────────────────────────────────────────────── */

/* Until the pipe starts its next frame, or about two at 24 Hz. */
static void
next_frame(const struct xi_hw *hw, unsigned t)
{
	uint32_t was = rd(hw, XI_PIPEDSL(t)) & 0x1fff, now;
	unsigned us;

	for (us = 0; us < 100000; us += 100) {
		hw->delay_us(hw->arg, 100);
		now = rd(hw, XI_PIPEDSL(t)) & 0x1fff;
		if (now < was)
			return;
		was = now;
	}
}

/* The sound's clock goes by the picture's, told in steps up to 148.5 MHz;
 * above, and for others, the hardware's own (Linux's intel_audio.c). */
static uint32_t
sound_clock(unsigned khz)
{
	static const unsigned tab[] = { 25175, 25200, 27000, 27027, 54000,
	    54054, 74176, 74250, 148352, 148500 };
	unsigned i;

	for (i = 0; i < sizeof(tab) / sizeof(tab[0]); i++)
		if (tab[i] == khz)
			return (i << 16);
	return (1u << 16);			/* 25.2 MHz's, the default */
}

static void
sound_on(const struct xi_hw *hw, const struct xi_hdmi *h,
    const struct drm_mode_modeinfo *m)
{
	unsigned t = h->pipe, room, i;
	const uint8_t *e = h->sink.eld;
	uint32_t ctl;

	if (!h->sink.hdmi || h->sink.eld_len == 0)
		return;
	/* The sound clock's control, lost each time power well 2 was off (the
	 * panel alone, deep sleep): without it the TV hears nothing, though it
	 * and the sound chip see each other. */
	if (h->aud_freq != 0)
		wr(hw, XI_AUD_FREQ, h->aud_freq);
	/* The clock as the picture's; N worked out by the hardware. */
	rmw(hw, XI_AUD_CFG(t), XI_AUD_N_INDEX | XI_AUD_PIXEL_MASK |
	    XI_AUD_N_PROG, sound_clock(m->clock));
	rmw(hw, XI_AUD_M_CTS(t), XI_AUD_M_PROG, 0);
	/* On, then told what the monitor plays, then that it's so. */
	rmw(hw, XI_AUD_PIN, XI_AUD_ELD_OK(t), XI_AUD_OUT(t));
	next_frame(hw, t);
	ctl = rd(hw, XI_AUD_ELD_CTL(t));
	room = XI_AUD_ELD_ROOM(ctl);
	if (room == 0 || room > XI_ELD_MAX)
		room = XI_ELD_MAX;
	wr(hw, XI_AUD_ELD_CTL(t), ctl & ~XI_AUD_ELD_ADDR);
	for (i = 0; i + 4 <= h->sink.eld_len && i + 4 <= room; i += 4)
		wr(hw, XI_AUD_ELD_DATA(t), (uint32_t)e[i] |
		    (uint32_t)e[i + 1] << 8 | (uint32_t)e[i + 2] << 16 |
		    (uint32_t)e[i + 3] << 24);
	rmw(hw, XI_AUD_PIN, 0, XI_AUD_ELD_OK(t));
}

static void
sound_off(const struct xi_hw *hw, const struct xi_hdmi *h)
{
	unsigned t = h->pipe;

	if ((rd(hw, XI_AUD_PIN) & (XI_AUD_OUT(t) | XI_AUD_ELD_OK(t))) == 0)
		return;
	rmw(hw, XI_AUD_CFG(t), XI_AUD_N_INDEX | XI_AUD_N_MASK, XI_AUD_N_PROG);
	rmw(hw, XI_AUD_PIN, XI_AUD_ELD_OK(t), 0);
	next_frame(hw, t);
	next_frame(hw, t);
	rmw(hw, XI_AUD_PIN, XI_AUD_OUT(t), 0);
}

const char *
xi_hdmi_on(const struct xi_hw *hw, const struct xi_hdmi *h,
    const struct drm_mode_modeinfo *m)
{
	struct xi_pll pll;
	const char *why = xi_hdmi_check(m);
	unsigned t = h->pipe, i;
	uint32_t line;

	if (why != NULL)
		return (why);
	if (t < 1 || t > 2 || h->port < 1 || h->port > 3 ||
	    !xi_pll_hdmi(m->clock, &pll))
		return ("no such pipe or port");
	if (!power_on(hw, h)) {
		power_off(hw, h);
		return ("no power for the pipe or the port");
	}
	if (rd(hw, XI_TRANSCONF(t)) & XI_CONF_ENABLE ||
	    rd(hw, XI_DDI_BUF_CTL(h->port)) & XI_BUF_ENABLE)
		return ("the pipe or the port is in use");
	if (!xi_pll_on(hw, h->pll, &pll)) {
		power_off(hw, h);
		return ("its clock doesn't lock");
	}
	xi_pll_feed(hw, h->pll, h->port);
	wr(hw, XI_TRANS_CLK_SEL(t), XI_TRANS_CLK_PORT(h->port));
	say_avi(hw, h, m);
	timings(hw, t, m);
	wr(hw, XI_DDI_FUNC_CTL(t), XI_DDI_ENABLE | h->port << 28 |
	    (h->sink.hdmi ? XI_DDI_MODE_HDMI : XI_DDI_MODE_DVI) << 24 |
	    (m->flags & DRM_MODE_FLAG_PVSYNC ? XI_DDI_PVSYNC : 0) |
	    (m->flags & DRM_MODE_FLAG_PHSYNC ? XI_DDI_PHSYNC : 0));
	wr(hw, XI_TRANSCONF(t), XI_CONF_ENABLE);
	(void)rd(hw, XI_TRANSCONF(t));
	port_on(hw, h);
	/* It runs when its lines are counted. */
	line = rd(hw, XI_PIPEDSL(t));
	for (i = 0; i < 1000 && rd(hw, XI_PIPEDSL(t)) == line; i++)
		hw->delay_us(hw->arg, 50);
	if (i == 1000) {
		(void)xi_hdmi_off(hw, h);
		return ("the pipe doesn't run");
	}
	sound_on(hw, h, m);
	return (NULL);
}

bool
xi_hdmi_off(const struct xi_hw *hw, const struct xi_hdmi *h)
{
	unsigned t = h->pipe;
	bool ok;

	sound_off(hw, h);
	rmw(hw, XI_TRANSCONF(t), XI_CONF_ENABLE, 0);
	ok = until(hw, XI_TRANSCONF(t), XI_CONF_STATE, 0, 100000);
	rmw(hw, XI_DDI_FUNC_CTL(t), XI_DDI_ENABLE | XI_DDI_PORT_MASK |
	    XI_DDI_MODE_MASK, 0);
	wr(hw, XI_DIP_CTL(t), 0);
	wr(hw, XI_TRANS_CLK_SEL(t), 0);
	rmw(hw, XI_DDI_BUF_CTL(h->port), XI_BUF_ENABLE, 0);
	ok = until(hw, XI_DDI_BUF_CTL(h->port), XI_BUF_IDLE, XI_BUF_IDLE,
	    10000) && ok;
	xi_pll_unfeed(hw, h->port);
	xi_pll_off(hw, h->pll);
	power_off(hw, h);
	return (ok);
}
