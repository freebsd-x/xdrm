/*
 * xdrm — FreeBSD: the text console in a picture of the driver's.
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The FreeBSD-X Project
 *
 * vt(4) starts out drawing into the picture the firmware left (efifb, vbefb).
 * A driver that has the display gives vt a picture of its own here, and vt
 * draws there until the driver goes; then it has the firmware's again.
 *
 * Which picture is on the screen is the driver's business: the program that
 * had it gives it up on a window switch (xdrm_driver.master_changed). Only
 * after a crash is there no program left to do that: then the driver is asked.
 *
 * Off unless hw.xdrm.fbcon=1 (loader.conf, or kenv before loading): without
 * it nothing here runs and the console stays where the firmware put it.
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/kernel.h>
#include <sys/fbio.h>
#include <sys/limits.h>
#include <sys/lock.h>
#include <sys/malloc.h>
#include <sys/mutex.h>
#include <sys/sx.h>
#include <sys/cons.h>

#include <dev/vt/vt.h>
#include <dev/vt/hw/fb/vt_fb.h>
#include <dev/vt/colors/vt_termcolors.h>

#include "xdrm/xdrm.h"

struct xdrm_fbcon {
	struct fb_info info;		/* vt's softc while attached */
	void (*crash)(void *arg);
	void *arg;
};

/*
 * vt wants its window on the screen: after a window switch (nothing to do
 * then, see above), and in a crash, before it draws the message. The kernel
 * debugger is not a crash: the desktop goes on after it.
 */
static int
fbcon_enter(void *priv)
{
	struct xdrm_fbcon *con = priv;

	if (KERNEL_PANICKED() && con->crash != NULL)
		con->crash(con->arg);
	return (0);
}

bool
xdrm_fbcon_wanted(void)
{
	int on = 0;

	TUNABLE_INT_FETCH("hw.xdrm.fbcon", &on);
	return (on != 0);
}

struct xdrm_fbcon *
xdrm_fbcon_attach(const struct xdrm_fbcon_picture *pic)
{
	struct xdrm_fbcon *con;
	struct fb_info *info;
	int error;

	if (!xdrm_fbcon_wanted())
		return (NULL);
	if (pic->vaddr == NULL || pic->rmask == 0 || pic->gmask == 0 ||
	    pic->bmask == 0 || pic->stride < pic->width * (pic->bpp / 8) ||
	    (uint64_t)pic->stride * pic->height > INT_MAX)
		return (NULL);
	con = xdrm_zalloc(sizeof(*con));
	if (con == NULL)
		return (NULL);
	info = &con->info;
	info->fb_type = FBTYPE_EFIFB;
	info->fb_name = "xdrm";
	info->fb_width = pic->width;
	info->fb_height = pic->height;
	info->fb_stride = pic->stride;
	info->fb_bpp = info->fb_depth = pic->bpp;
	info->fb_size = pic->stride * pic->height;
	info->fb_vbase = (vm_offset_t)pic->vaddr;
	con->crash = pic->crash;
	con->arg = pic->arg;
	info->enter = fbcon_enter;
	info->fb_priv = con;
	info->fb_flags = FB_FLAG_NOMMAP;	/* never a program's */
	vt_config_cons_colors(info, COLOR_FORMAT_RGB,
	    pic->rmask >> (ffs(pic->rmask) - 1), ffs(pic->rmask) - 1,
	    pic->gmask >> (ffs(pic->gmask) - 1), ffs(pic->gmask) - 1,
	    pic->bmask >> (ffs(pic->bmask) - 1), ffs(pic->bmask) - 1);
	info->fb_cmsize = NCOLORS;

	error = vt_fb_attach(info);
	if (error != 0) {
		printf("xdrm: the console stays where it is (error %d)\n",
		    error);
		xdrm_free(con);
		return (NULL);
	}
	return (con);
}

/* vt kept one of ours: its fb_info is this module's, so it stays loaded. */
static bool kept;

bool
xdrm_fbcon_kept(void)
{

	return (kept);
}

/*
 * vt has the firmware's picture again. False: it would not let go (another
 * driver took the console over from this one), and the picture must stay
 * mapped for good, as vt may come back to it.
 */
bool
xdrm_fbcon_detach(struct xdrm_fbcon *con)
{
	int error;

	if (con == NULL)
		return (true);
	error = vt_fb_detach(&con->info);
	if (error != 0) {
		con->info.enter = NULL;		/* the driver may go away */
		kept = true;
		printf("xdrm: the console kept the driver's picture "
		    "(error %d)\n", error);
		return (false);
	}
	xdrm_free(con);
	return (true);
}
