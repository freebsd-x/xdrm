/*
 * xdrm_intel — the display state the firmware (or another driver) left.
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The FreeBSD-X Project
 *
 * The first job of the driver: the firmware has already lit the panel at
 * its native mode, so find out what it set up and keep it, instead of
 * programming clocks, link and panel power again (Linux calls this
 * fastboot). Follows Linux's intel_*_get_hw_state / get_config (MIT).
 *
 * Registers of a pipe without power must not be read, so pipes B and C are
 * looked at only while power well 2 is on.
 */
#include "xi_readout.h"

static uint32_t
lo16(uint32_t v)
{

	return ((v & 0xffff) + 1);
}

static uint32_t
hi16(uint32_t v)
{

	return ((v >> 16) + 1);
}

/* DPLL_CTRL1 link rates, in kHz of DP symbol clock (half rate x 2). */
static uint32_t
link_rate_khz(unsigned code)
{
	static const uint32_t khz[] = { 540000, 270000, 162000, 324000,
	    216000, 432000 };

	return (code < sizeof(khz) / sizeof(khz[0]) ? khz[code] : 0);
}

static unsigned
bpc_of(unsigned code)
{
	static const uint8_t bpc[] = { 8, 10, 6, 12 };

	return (code < sizeof(bpc) ? bpc[code] : 0);
}

/* The pipe the eDP transcoder takes its picture from, or -1. */
static int
edp_pipe(uint32_t ctl)
{

	switch (XI_DDI_EDP_INPUT(ctl)) {
	case 0:			/* A, power well always on */
	case 4:			/* A */
		return (0);
	case 5:
		return (1);
	case 6:
		return (2);
	default:
		return (-1);
	}
}

static void
read_clock(xi_read_fn rd, void *arg, struct xi_pipe *p)
{
	uint32_t c1, c2, m, n;
	unsigned id;

	if ((p->mode != XI_DDI_MODE_DP_SST && p->mode != XI_DDI_MODE_DP_MST) ||
	    p->port > 4)
		return;		/* HDMI clocks come with full modesetting */
	c2 = rd(arg, XI_DPLL_CTRL2);
	if ((c2 & XI_CTRL2_OVERRIDE(p->port)) == 0)
		return;
	id = XI_CTRL2_DPLL(c2, p->port);
	c1 = rd(arg, XI_DPLL_CTRL1);
	if ((c1 & XI_CTRL1_HDMI(id)) != 0)
		return;
	p->link_khz = link_rate_khz(XI_CTRL1_RATE(c1, id));
	m = rd(arg, XI_LINK_M1(p->trans)) & XI_M_N_MASK;
	n = rd(arg, XI_LINK_N1(p->trans)) & XI_M_N_MASK;
	if (n == 0)
		return;
	p->dotclock_khz = (uint32_t)(((uint64_t)p->link_khz * m + n / 2) / n);
	p->refresh_mhz = (uint32_t)((uint64_t)p->dotclock_khz * 1000000 /
	    ((uint64_t)p->htotal * p->vtotal));
}

static void
read_pipe(xi_read_fn rd, void *arg, struct xi_pipe *p, unsigned pipe,
    unsigned trans, uint32_t ctl)
{
	uint32_t conf, v;

	conf = rd(arg, XI_TRANSCONF(trans));
	if ((conf & XI_CONF_ENABLE) == 0)
		return;
	p->active = true;
	p->trans = trans;
	/* The eDP transcoder is wired to DDI A; its port field is unused. */
	p->port = trans == XI_TRANS_EDP ? 0 : XI_DDI_PORT(ctl);
	p->mode = XI_DDI_MODE(ctl);
	p->lanes = XI_DDI_LANES(ctl);
	p->bpc = bpc_of(XI_DDI_BPC(ctl));
	p->interlaced = XI_CONF_INTERLACE(conf) != 0;

	v = rd(arg, XI_HTOTAL(trans));
	p->hdisplay = lo16(v);
	p->htotal = hi16(v);
	v = rd(arg, XI_HSYNC(trans));
	p->hsync_start = lo16(v);
	p->hsync_end = hi16(v);
	v = rd(arg, XI_VTOTAL(trans));
	p->vdisplay = lo16(v);
	p->vtotal = hi16(v);
	v = rd(arg, XI_VSYNC(trans));
	p->vsync_start = lo16(v);
	p->vsync_end = hi16(v);
	v = rd(arg, XI_PIPESRC(pipe));
	p->src_w = hi16(v);
	p->src_h = lo16(v);
	read_clock(rd, arg, p);

	p->plane_ctl = rd(arg, XI_PLANE_CTL(pipe));
	p->plane_on = (p->plane_ctl & XI_PLANE_ENABLE) != 0;
	if (p->plane_on) {
		p->ggtt = rd(arg, XI_PLANE_SURF(pipe)) & XI_SURF_MASK;
		v = rd(arg, XI_PLANE_SIZE(pipe));
		p->plane_w = lo16(v);
		p->plane_h = hi16(v);
		if (XI_PLANE_TILING(p->plane_ctl) == 0)
			p->stride = (rd(arg, XI_PLANE_STRIDE(pipe)) & 0xfff) *
			    64;
	}
	p->cursor_on = XI_CUR_MODE(rd(arg, XI_CURCNTR(pipe))) != 0;
	p->extra_planes = ((rd(arg, XI_PLANE2_CTL(pipe)) |
	    rd(arg, XI_PLANE3_CTL(pipe))) & XI_PLANE_ENABLE) != 0;
	v = rd(arg, XI_PS_CTRL(pipe, 0));
	p->scaler = (v & XI_PS_ENABLE) != 0;
	if (pipe < 2 && (rd(arg, XI_PS_CTRL(pipe, 1)) & XI_PS_ENABLE) != 0)
		p->scaler = true;
	else if (p->scaler && XI_PS_BINDING(v) == 0) {
		p->scaler = false;
		p->fit = true;
	}
	if (trans == XI_TRANS_EDP)
		p->psr = ((rd(arg, XI_PSR_CTL(trans)) |
		    rd(arg, XI_PSR2_CTL(trans))) & XI_ON) != 0;
	if (pipe == 0)	/* compression only works on pipe A */
		p->fbc = (rd(arg, XI_FBC_CTL) & XI_ON) != 0;
}

void
xi_readout(xi_read_fn rd, void *arg, struct xi_state *st)
{
	uint32_t ctl;
	unsigned i;
	int pipe;

	memset(st, 0, sizeof(*st));
	st->pw2 = (rd(arg, XI_PWR_WELL_CTL2) & XI_PW2_ON) != 0;

	ctl = rd(arg, XI_DDI_FUNC_CTL(XI_TRANS_EDP));
	if ((ctl & XI_DDI_ENABLE) != 0 && (pipe = edp_pipe(ctl)) >= 0 &&
	    (pipe == 0 || st->pw2))
		read_pipe(rd, arg, &st->pipe[pipe], (unsigned)pipe,
		    XI_TRANS_EDP, ctl);

	/* Transcoders A-C are all behind power well 2. */
	for (i = 0; st->pw2 && i < XI_PIPES; i++) {
		if (st->pipe[i].active)
			continue;
		ctl = rd(arg, XI_DDI_FUNC_CTL(i));
		if ((ctl & XI_DDI_ENABLE) != 0)
			read_pipe(rd, arg, &st->pipe[i], i, i, ctl);
	}
}

const char *
xi_takeover_blocker(const struct xi_pipe *p)
{

	if (!p->active)
		return ("the pipe is off");
	if (p->interlaced)
		return ("interlaced mode");
	if ((p->src_w != p->hdisplay || p->src_h != p->vdisplay) &&
	    (!p->fit || p->src_w > p->hdisplay || p->src_h > p->vdisplay))
		return ("the picture is scaled to the panel");
	if (p->refresh_mhz == 0)
		return ("unknown pixel clock");
	if (!p->plane_on)
		return ("the primary plane is off");
	if (p->plane_w != p->src_w || p->plane_h != p->src_h)
		return ("the primary plane does not cover the screen");
	if (XI_PLANE_TILING(p->plane_ctl) != 0)
		return ("tiled framebuffer");
	if (XI_PLANE_ROTATE(p->plane_ctl) != 0)
		return ("rotated framebuffer");
	if (XI_PLANE_FORMAT(p->plane_ctl) != XI_PLANE_FMT_8888)
		return ("framebuffer is not 32-bit RGB");
	if (p->extra_planes)
		return ("another plane is on");
	if (p->scaler)
		return ("a scaler is on");
	if (p->psr)
		return ("panel self-refresh is on");
	if (p->fbc)
		return ("framebuffer compression is on");
	return (NULL);
}

/* ── For resume ──────────────────────────────────────────────────────── */

#define DDI_BUF_TRANS(port)	(0x64e00u + (uint32_t)(port) * 0x60)
#define DDI_BUF_TRANS_WORDS	20	/* 10 levels, two words each */

static void
take(struct xi_record *r, xi_read_fn rd, void *arg, uint32_t reg)
{

	if (r->n < XI_RECORD_MAX) {
		r->reg[r->n] = reg;
		r->val[r->n] = rd(arg, reg);
		r->n++;
	}
}

void
xi_record_take(xi_read_fn rd, void *arg, const struct xi_pipe *p,
    unsigned pipe, struct xi_record *r)
{
	static const uint32_t core[] = {
		0x46408,	/* NDE_RSTWRN_OPT: PCH reset handshake */
		0x46010,	/* LCPLL1_CTL: DPLL0, behind CDCLK */
		XI_DPLL_CTRL1,	/* DPLL0's link rate too (eDP's clock) */
		0x46000,	/* CDCLK_CTL */
		0x45008,	/* DBUF_CTL */
		XI_DPLL_CTRL2,	/* which DPLL clocks which port */
		XI_PP_ON_DELAYS, XI_PP_OFF_DELAYS,
		0xc7210,	/* PP_DIVISOR */
		XI_PWM_CTL2, XI_PWM_CTL1,
	};
	static const uint32_t timing[] = {	/* the transcoder's */
		0x60000, 0x60004, 0x60008,	/* H total, blank, sync */
		0x6000c, 0x60010, 0x60014,	/* V total, blank, sync */
		0x60028,			/* V sync shift */
		0x60030, 0x60034,		/* data M/N */
		0x60040, 0x60044,		/* link M/N */
		0x60410,			/* MSA misc */
		0x60400,			/* DDI function */
		0x70008,			/* TRANSCONF */
	};
	unsigned i;

	r->n = 0;
	for (i = 0; i < sizeof(core) / sizeof(core[0]); i++)
		take(r, rd, arg, core[i]);
	for (i = 0; i < DDI_BUF_TRANS_WORDS; i++)
		take(r, rd, arg, DDI_BUF_TRANS(p->port) + i * 4);
	take(r, rd, arg, XI_DDI_BUF_CTL(p->port));
	for (i = 0; i < sizeof(timing) / sizeof(timing[0]); i++)
		take(r, rd, arg, XI_TRANS(p->trans, timing[i]));
	take(r, rd, arg, XI_PIPESRC(pipe));
	/* Not written back as they are: the driver works from them. */
	take(r, rd, arg, 0x45400);	/* the firmware's power well requests */
	take(r, rd, arg, 0x45404);	/* and a driver's, if any */
	take(r, rd, arg, XI_PLANE_BUF_CFG(pipe));
	for (i = 0; i < 8; i++)
		take(r, rd, arg, XI_PLANE_WM(pipe, i));
	take(r, rd, arg, XI_PLANE_WM_TRANS(pipe));
	take(r, rd, arg, XI_CUR_BUF_CFG(pipe));
	for (i = 0; i < 8; i++)
		take(r, rd, arg, XI_CUR_WM(pipe, i));
	take(r, rd, arg, XI_CUR_WM_TRANS(pipe));
	take(r, rd, arg, XI_DE_PIPE_IMR(pipe));	/* the interrupts it masked */
}

bool
xi_record_get(const struct xi_record *r, uint32_t reg, uint32_t *val)
{
	unsigned i;

	for (i = 0; i < r->n; i++)
		if (r->reg[i] == reg) {
			*val = r->val[i];
			return (true);
		}
	return (false);
}
