/*
 * xdrm_off — a grey screen for 2 s, off for as long as asked, grey again.
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The FreeBSD-X Project
 *
 *   xdrm_off /dev/dri/cardN SECONDS
 *
 * The console gets the screen back when this ends, in any way.
 */
#include <sys/mman.h>

#include <err.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <xf86drm.h>
#include <xf86drmMode.h>

int
main(int argc, char **argv)
{
	drmModeRes *r;
	drmModeConnector *c;
	uint32_t handle, pitch, fb;
	uint64_t size, off;
	void *p;
	int fd;

	if (argc != 3)
		errx(1, "usage: xdrm_off /dev/dri/cardN SECONDS");
	if ((fd = open(argv[1], O_RDWR)) < 0)
		err(1, "%s", argv[1]);
	if ((r = drmModeGetResources(fd)) == NULL || r->count_crtcs < 1 ||
	    r->count_connectors < 1 ||
	    (c = drmModeGetConnector(fd, r->connectors[0])) == NULL ||
	    c->count_modes < 1)
		errx(1, "no screen");
	if (drmModeCreateDumbBuffer(fd, c->modes[0].hdisplay,
	    c->modes[0].vdisplay, 32, 0, &handle, &pitch, &size) != 0 ||
	    drmModeMapDumbBuffer(fd, handle, &off) != 0)
		err(1, "buffer");
	p = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd,
	    (off_t)off);
	if (p == MAP_FAILED)
		err(1, "mmap");
	memset(p, 0x80, size);
	if (drmModeAddFB(fd, c->modes[0].hdisplay, c->modes[0].vdisplay, 24,
	    32, pitch, handle, &fb) != 0 ||
	    drmModeSetCrtc(fd, r->crtcs[0], fb, 0, 0, r->connectors, 1,
	    &c->modes[0]) != 0)
		err(1, "on");
	sleep(2);
	if (drmModeSetCrtc(fd, r->crtcs[0], 0, 0, 0, NULL, 0, NULL) != 0)
		err(1, "off");
	printf("off\n");
	fflush(stdout);
	sleep((unsigned)atoi(argv[2]));
	if (drmModeSetCrtc(fd, r->crtcs[0], fb, 0, 0, r->connectors, 1,
	    &c->modes[0]) != 0)
		err(1, "on again");
	printf("on\n");
	sleep(2);
	return (0);
}
