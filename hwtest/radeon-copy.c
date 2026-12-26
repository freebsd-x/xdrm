/*
 * Has a Radeon's copy engine copy through xdrm_radeon's ioctls, as Mesa does
 * (docs/radeon.md, step 13): between buffers, and between a picture in rows
 * and one in tiles; what comes out is looked at word by word. And copies
 * that reach outside their buffers, which must be refused.
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The FreeBSD-X Project
 *
 *   cc -O2 $(pkg-config --cflags libdrm) -o radeon-copy radeon-copy.c
 *   radeon-copy [device]		(as radeon-gl.sh runs it)
 */
#include <sys/ioctl.h>
#include <sys/mman.h>

#include <fcntl.h>
#include <time.h>
#include <unistd.h>

#include <xf86drm.h>

#include "radeon_copies.h"

static int
io(int fd, unsigned long req, void *arg)
{
	int r;

	do
		r = ioctl(fd, req, arg);
	while (r == -1 && (errno == EINTR || errno == EAGAIN));
	return (r == 0 ? 0 : errno);
}

static void *
map(int fd, uint64_t offset, size_t size)
{
	void *p = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd,
	    (off_t)offset);

	return (p == MAP_FAILED ? NULL : p);
}

static double
now(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return ((double)t.tv_sec + (double)t.tv_nsec / 1e9);
}

int
main(int argc, char **argv)
{
	const char *dev = argc > 1 ? argv[1] : "/dev/dri/renderD128";
	struct drm_version v;
	char name[32] = "";
	struct rc c;
	int failed;

	setvbuf(stdout, NULL, _IOLBF, 0);
	memset(&c, 0, sizeof(c));
	c.fd = open(dev, O_RDWR | O_CLOEXEC);
	if (c.fd < 0) {
		printf("%s: %s\n", dev, strerror(errno));
		return (1);
	}
	c.io = io;
	c.map = map;
	c.now = now;
	memset(&v, 0, sizeof(v));
	v.name = name;
	v.name_len = sizeof(name) - 1;
	if (io(c.fd, DRM_IOCTL_VERSION, &v) != 0 || strcmp(name, "radeon") != 0) {
		printf("%s isn't a radeon with engines for programs (\"%s\")\n",
		    dev, name);
		return (1);
	}
	failed = rc_all(&c);
	printf("%s\n", failed ? "copies by programs: NOT PASSED" :
	    "copies by programs: PASSED");
	return (failed);
}
