/*
 * xr_dump — show the Radeon display state, read only.
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The FreeBSD-X Project
 *
 *   sudo xr_dump          (root: maps the GPU's registers read-only)
 *
 * The mapping has no write permission, so it cannot change the display.
 * Prints the decoded state, then every register read, for use in tests.
 *
 *   cc -Idrivers/radeon tools/xr_dump.c drivers/radeon/xr_readout.c -o xr_dump
 */
#include <sys/types.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/pciio.h>
#include <machine/specialreg.h>

#include <err.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "xr_readout.h"

static const volatile uint8_t *mmio;
static struct { uint32_t reg, val; } seen[512];
static unsigned nseen;

static uint32_t
peek(uint32_t reg)
{

	return (*(const volatile uint32_t *)(mmio + reg));
}

static uint32_t
rd(void *arg, uint32_t reg)
{
	uint32_t v = peek(reg);
	unsigned i;

	(void)arg;
	for (i = 0; i < nseen; i++)
		if (seen[i].reg == reg)
			return (v);
	if (nseen < sizeof(seen) / sizeof(seen[0])) {
		seen[nseen].reg = reg;
		seen[nseen++].val = v;
	}
	return (v);
}

static double
now(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ((double)ts.tv_sec + (double)ts.tv_nsec / 1e9);
}

/* Wait for the next frame; its number, or -1 if none comes in 0.5 s. */
static int64_t
next_frame(unsigned c)
{
	uint32_t f, was = peek(XR_CRTC_FRAMES(c)) & XR_FRAMES_MASK;
	double end = now() + 0.5;

	while (now() < end) {
		f = peek(XR_CRTC_FRAMES(c)) & XR_FRAMES_MASK;
		if (f != was)
			return (f);
		usleep(50);
	}
	return (-1);
}

/* Counted against the clock: the PLL's settings are not decoded yet. */
static double
measure_hz(unsigned c)
{
	int64_t f0, f1;
	double t0, t1;

	if ((f0 = next_frame(c)) < 0)
		return (0);
	t0 = now();
	sleep(2);
	if ((f1 = next_frame(c)) < 0)
		return (0);
	t1 = now();
	return ((double)((f1 - f0) & XR_FRAMES_MASK) / (t1 - t0));
}

static const char *
mode_name(unsigned mode)
{

	switch (mode) {
	case XR_MODE_DP: return ("DisplayPort");
	case XR_MODE_LVDS: return ("LVDS");
	case XR_MODE_DVI: return ("DVI");
	case XR_MODE_HDMI: return ("HDMI");
	case XR_MODE_DP_MST: return ("DisplayPort MST");
	default: return ("unknown mode");
	}
}

static void
show(const struct xr_crtc *p, unsigned c)
{
	const char *why = xr_takeover_blocker(p);
	double hz;

	if (!p->active) {
		printf("CRTC %u: off\n", c);
		return;
	}
	hz = measure_hz(c);
	printf("CRTC %u: %ux%u (total %ux%u), %.2f Hz measured, dot clock "
	    "about %.1f MHz%s%s\n", c, p->hdisplay, p->vdisplay, p->htotal,
	    p->vtotal, hz, hz * p->htotal * p->vtotal / 1e6,
	    p->blanked ? ", blanked" : "", p->vga ? ", VGA" : "");
	printf("  hsync %u-%u %s, vsync %u-%u %s%s\n", p->hsync_start,
	    p->hsync_end, p->hsync_neg ? "-" : "+", p->vsync_start,
	    p->vsync_end, p->vsync_neg ? "-" : "+",
	    p->interlaced ? ", interlaced" : "");
	printf("  viewport %ux%u at %u,%u\n", p->view_w, p->view_h, p->view_x,
	    p->view_y);
	if (p->plane_on)
		printf("  picture ctl 0x%08x swap 0x%x, %ux%u, pitch %u "
		    "pixels, GPU address 0x%jx (%s 0x%jx)\n", p->grph_ctl,
		    p->grph_swap, p->plane_w, p->plane_h, p->pitch,
		    (uintmax_t)p->surface, p->in_vram ? "VRAM +" :
		    "NOT in VRAM,", (uintmax_t)p->vram_off);
	else
		printf("  picture off\n");
	if (p->be < 0)
		printf("  output: no digital output found\n");
	else if (p->lanes != 0)
		printf("  output: DIG %d, link %d, %s, %u lanes, %u bpc\n",
		    p->fe, p->be, mode_name(p->mode), p->lanes, p->bpc);
	else
		printf("  output: DIG %d, link %d, %s\n", p->fe, p->be,
		    mode_name(p->mode));
	printf("  takeover: %s\n", why != NULL ? why : "possible");
}

int
main(int argc, char **argv)
{
	/* For later stages. Not decoded; offsets from newer chips' lists. */
	static const uint32_t extra[] = {
		0x6464, 0x6468,			/* panel power sequencer */
		0x6478, 0x647c, 0x6480,		/* backlight on DCE 6 */
		0x063c, 0x6588, 0x6590, 0x6594, 0x6598, 0x659c, /* and here */
		0x65a0, 0x65a4, 0x65a8,
		0x0414, 0x0454,			/* PLL 1, 2 spread spectrum */
		0x1724, 0x1728, 0x172c, 0x1730,	/* video BIOS scratch 0-3 */
		0x1734, 0x1738, 0x173c, 0x1740,	/* 4-7 */
	};
	static struct pci_conf conf[255];
	struct pci_match_conf pat;
	struct pci_conf_io pc;
	struct pci_bar_mmap bm;
	struct xr_state st;
	const struct pci_conf *gpu = NULL;
	unsigned i;
	int fd;

	(void)argv;
	if (argc > 1)
		errx(1, "usage: xr_dump");
	if ((fd = open("/dev/pci", O_RDWR)) < 0)
		err(1, "/dev/pci (run as root)");
	memset(&pat, 0, sizeof(pat));
	pat.pc_vendor = 0x1002;
	pat.pc_class = 3;
	pat.flags = PCI_GETCONF_MATCH_VENDOR | PCI_GETCONF_MATCH_CLASS;
	memset(&pc, 0, sizeof(pc));
	pc.pat_buf_len = sizeof(pat);
	pc.num_patterns = 1;
	pc.patterns = &pat;
	pc.match_buf_len = sizeof(conf);
	pc.matches = conf;
	if (ioctl(fd, PCIOCGETCONF, &pc) != 0)
		err(1, "PCIOCGETCONF");
	for (i = 0; i < pc.num_matches && gpu == NULL; i++) {
		if (xr_supported(conf[i].pc_vendor, conf[i].pc_device))
			gpu = &conf[i];
		else
			warnx("1002:%04x: not a Turks GPU, left alone",
			    conf[i].pc_device);
	}
	if (gpu == NULL)
		errx(1, "no supported Radeon found");

	memset(&bm, 0, sizeof(bm));
	bm.pbm_sel = gpu->pc_sel;
	bm.pbm_reg = 0x18;			/* BAR 2: the registers */
	bm.pbm_memattr = PAT_UNCACHEABLE;
	if (ioctl(fd, PCIOCBARMMAP, &bm) != 0)	/* no _RW: read only */
		err(1, "PCIOCBARMMAP");
	if (bm.pbm_bar_length < XR_MMIO_SIZE)
		errx(1, "BAR 2 is too small");
	mmio = (const volatile uint8_t *)bm.pbm_map_base + bm.pbm_bar_off;

	xr_readout(rd, NULL, &st);
	printf("Radeon 1002:%04x (subsystem %04x:%04x) at pci%u:%u:%u:%u\n",
	    gpu->pc_device, gpu->pc_subvendor, gpu->pc_subdevice,
	    gpu->pc_sel.pc_domain, gpu->pc_sel.pc_bus, gpu->pc_sel.pc_dev,
	    gpu->pc_sel.pc_func);
	if (!st.posted)
		errx(1, "the card is off or was never set up (memory size "
		    "0x%08x)", peek(XR_CONFIG_MEMSIZE));
	printf("VRAM %u MB at GPU address 0x%jx-0x%jx\n", st.vram_mb,
	    (uintmax_t)st.vram_start, (uintmax_t)st.vram_end);
	for (i = 0; i < XR_CRTCS; i++)
		show(&st.crtc[i], i);
	for (i = 0; i < sizeof(extra) / sizeof(extra[0]); i++)
		(void)rd(NULL, extra[i]);
	printf("registers:\n");
	for (i = 0; i < nseen; i++)
		printf("  0x%05x 0x%08x\n", seen[i].reg, seen[i].val);
	return (0);
}
