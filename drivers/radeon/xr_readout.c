/*
 * xdrm_radeon — the display state the firmware (or another driver) left.
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The FreeBSD-X Project
 *
 * The same first step as xdrm_intel's: the firmware has lit the panel, so
 * find out what it set up, to keep it. Follows Linux's radeon driver (MIT):
 * radeon_card_posted, dce4_crtc_do_set_base, evergreen_mc_program,
 * evergreen_is_dp_sst_stream_enabled.
 */
#include "xr_readout.h"

bool
xr_supported(uint16_t vendor, uint16_t device)
{

	/* Turks. Caicos and Barts are close, but not looked at yet. */
	return (vendor == 0x1002 && device >= 0x6740 && device <= 0x675f);
}

static uint32_t
vga_control(unsigned c)
{

	if (c < 2)
		return (c == 0 ? XR_D1VGA_CONTROL : XR_D2VGA_CONTROL);
	return (XR_D3VGA_CONTROL + (c - 2) * 4);
}

static void
read_timings(xr_read_fn rd, void *arg, struct xr_crtc *p, unsigned c)
{
	uint32_t blank, sync;

	p->htotal = XR_START(rd(arg, XR_CRTC_H_TOTAL(c))) + 1;
	blank = rd(arg, XR_CRTC_H_BLANK(c));
	sync = rd(arg, XR_CRTC_H_SYNC(c));
	if (XR_START(blank) > XR_END(blank) && XR_END(blank) <= p->htotal) {
		p->hdisplay = XR_START(blank) - XR_END(blank);
		p->hsync_start = p->htotal - XR_END(blank) + XR_START(sync);
		p->hsync_end = p->htotal - XR_END(blank) + XR_END(sync);
	}
	p->vtotal = XR_START(rd(arg, XR_CRTC_V_TOTAL(c))) + 1;
	blank = rd(arg, XR_CRTC_V_BLANK(c));
	sync = rd(arg, XR_CRTC_V_SYNC(c));
	if (XR_START(blank) > XR_END(blank) && XR_END(blank) <= p->vtotal) {
		p->vdisplay = XR_START(blank) - XR_END(blank);
		p->vsync_start = p->vtotal - XR_END(blank) + XR_START(sync);
		p->vsync_end = p->vtotal - XR_END(blank) + XR_END(sync);
	}
	p->hsync_neg = (rd(arg, XR_CRTC_H_SYNC_CNTL(c)) & XR_SYNC_NEG) != 0;
	p->vsync_neg = (rd(arg, XR_CRTC_V_SYNC_CNTL(c)) & XR_SYNC_NEG) != 0;
	p->interlaced = (rd(arg, XR_CRTC_INTERLACE(c)) & 1) != 0;
}

static void
read_plane(xr_read_fn rd, void *arg, const struct xr_state *st,
    struct xr_crtc *p, unsigned c)
{
	uint32_t v;

	v = rd(arg, XR_VIEWPORT_START(c));
	p->view_x = v >> 16;
	p->view_y = v & 0xffff;
	v = rd(arg, XR_VIEWPORT_SIZE(c));
	p->view_w = v >> 16;
	p->view_h = v & 0xffff;
	p->overlay = (rd(arg, XR_OVL_ENABLE(c)) & 1) != 0;
	p->cursor_on = (rd(arg, XR_CUR_CONTROL(c)) & 1) != 0;

	p->plane_on = (rd(arg, XR_GRPH_ENABLE(c)) & 1) != 0;
	if (!p->plane_on)
		return;
	p->grph_ctl = rd(arg, XR_GRPH_CONTROL(c));
	p->grph_swap = rd(arg, XR_GRPH_SWAP(c));
	p->surface = (uint64_t)(rd(arg, XR_GRPH_SURFACE_HI(c)) & 0xff) << 32 |
	    (rd(arg, XR_GRPH_SURFACE(c)) & XR_SURFACE_MASK);
	p->in_vram = p->surface >= st->vram_start &&
	    p->surface <= st->vram_end;
	if (p->in_vram)
		p->vram_off = p->surface - st->vram_start;
	p->pitch = rd(arg, XR_GRPH_PITCH(c)) & 0x7fff;
	p->plane_x = rd(arg, XR_GRPH_X_START(c)) & 0x7fff;
	p->plane_y = rd(arg, XR_GRPH_Y_START(c)) & 0x7fff;
	v = rd(arg, XR_GRPH_X_END(c)) & 0x7fff;
	p->plane_w = v > p->plane_x ? v - p->plane_x : 0;
	v = rd(arg, XR_GRPH_Y_END(c)) & 0x7fff;
	p->plane_h = v > p->plane_y ? v - p->plane_y : 0;
}

/* Which digital output shows this CRTC: CRTC -> front end -> back end. */
static void
read_output(xr_read_fn rd, void *arg, struct xr_crtc *p, unsigned c)
{
	static const uint8_t bpc[] = { 6, 8, 10, 12 };
	uint32_t v;
	unsigned be, depth, fe;

	for (fe = 0; fe < XR_DIGS; fe++) {
		v = rd(arg, XR_DIG_FE_CNTL(fe));
		if ((v & XR_DIG_FE_ON) == 0 || XR_DIG_FE_CRTC(v) != c)
			continue;
		for (be = 0; be < XR_DIGS; be++) {
			v = rd(arg, XR_DIG_BE_CNTL(be));
			if ((XR_DIG_BE_FES(v) & (1u << fe)) == 0 ||
			    (rd(arg, XR_DIG_BE_EN(be)) & XR_DIG_BE_ENABLE) == 0)
				continue;
			p->fe = (int)fe;
			p->be = (int)be;
			p->mode = XR_DIG_BE_MODE(v);
			if (p->mode != XR_MODE_DP && p->mode != XR_MODE_DP_MST)
				return;
			p->lanes = XR_DP_LANES(rd(arg, XR_DP_CONFIG(fe)));
			depth = XR_DP_DEPTH(rd(arg, XR_DP_PIXEL_FORMAT(fe)));
			p->bpc = depth < sizeof(bpc) ? bpc[depth] : 0;
			return;
		}
	}
}

void
xr_readout(xr_read_fn rd, void *arg, struct xr_state *st)
{
	struct xr_crtc *p;
	uint32_t v;
	unsigned c;

	memset(st, 0, sizeof(*st));
	for (c = 0; c < XR_CRTCS; c++)
		st->crtc[c].fe = st->crtc[c].be = -1;
	/* 0: never set up. All ones: powered down or off the bus. */
	v = rd(arg, XR_CONFIG_MEMSIZE);
	if (v == 0 || v == 0xffffffff)
		return;
	st->posted = true;
	st->vram_mb = v;
	v = rd(arg, XR_MC_VM_FB_LOCATION);
	st->vram_start = (uint64_t)(v & 0xffff) << 24;
	st->vram_end = (uint64_t)(v >> 16) << 24 | 0xffffff;

	for (c = 0; c < XR_CRTCS; c++) {
		p = &st->crtc[c];
		if ((rd(arg, XR_CRTC_CONTROL(c)) & XR_CRTC_MASTER_EN) == 0)
			continue;
		p->active = true;
		p->blanked = (rd(arg, XR_CRTC_BLANK_CTL(c)) &
		    XR_CRTC_BLANK_DATA) != 0;
		p->vga = (rd(arg, vga_control(c)) & XR_VGA_MODE_ENABLE) != 0;
		read_timings(rd, arg, p, c);
		read_plane(rd, arg, st, p, c);
		read_output(rd, arg, p, c);
	}
}

const char *
xr_takeover_blocker(const struct xr_crtc *c)
{

	if (!c->active)
		return ("the CRTC is off");
	if (c->blanked)
		return ("the CRTC shows black");
	if (c->vga)
		return ("the VGA core drives the screen");
	if (c->interlaced)
		return ("interlaced mode");
	if (c->hdisplay == 0 || c->vdisplay == 0)
		return ("the timings make no sense");
	if (!c->plane_on)
		return ("the picture is off");
	if (c->view_x != 0 || c->view_y != 0 || c->view_w != c->hdisplay ||
	    /* An odd height is rounded up for the scaler. */
	    (c->view_h != c->vdisplay && c->view_h != c->vdisplay + 1))
		return ("the picture is scaled or moved");
	if (c->plane_x != 0 || c->plane_y != 0 || c->plane_w < c->hdisplay ||
	    c->plane_h < c->vdisplay || c->pitch < c->hdisplay)
		return ("the picture does not cover the screen");
	if (XR_GRPH_ARRAY(c->grph_ctl) > XR_GRPH_LINEAR_ALIGNED)
		return ("tiled framebuffer");
	if (XR_GRPH_DEPTH(c->grph_ctl) != XR_GRPH_DEPTH_32 ||
	    XR_GRPH_FORMAT(c->grph_ctl) != XR_GRPH_FORMAT_8888)
		return ("framebuffer is not 32-bit RGB");
	if (c->grph_swap != 0)
		return ("framebuffer bytes are swapped");
	if (!c->in_vram)
		return ("framebuffer is not in video memory");
	if (c->overlay)
		return ("the overlay is on");
	return (NULL);
}
