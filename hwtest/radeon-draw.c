/*
 * Draws on a Radeon through xdrm_radeon's ioctls, as a program would
 * (docs/radeon.md, step 11): a rectangle and a triangle into a picture on
 * the card, looked at pixel by pixel; commands that reach outside, which must
 * be refused; and one that hangs the engine, after which it must draw again.
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The FreeBSD-X Project
 *
 *   cc -O2 -I../drivers/radeon $(pkg-config --cflags libdrm) \
 *       -o radeon-draw radeon-draw.c
 *   radeon-draw [device]		(as radeon-draw.sh runs it)
 */
#include <sys/ioctl.h>
#include <sys/mman.h>

#include <fcntl.h>
#include <stdio.h>
#include <time.h>
#include <unistd.h>

#include <radeon_drm.h>

#include "radeon_program.h"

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

static int failed;

static void
expect(const char *what, int got, int want)
{

	printf("%s: %s (%d%s)\n", what, got == want ? "ok" : "NOT as it should "
	    "be", got, got == want ? "" : got == 0 ? ", it was let through" : "");
	if (got != want)
		failed = 1;
}

static void
draw(struct rp *r, const char *what)
{
	uint32_t drawn = 0, wrong;
	double t = now();
	int error = rp_draw(r);

	t = now() - t;
	if (error != 0) {
		printf("%s: NOT drawn: %s\n", what, strerror(error));
		failed = 1;
		return;
	}
	wrong = rp_wrong(r, &drawn);
	printf("%s: %u pixels drawn, %u wrong, in %.1f ms\n", what, drawn,
	    wrong, t * 1e3);
	if (wrong != 0 || drawn < 15000)
		failed = 1;
}

int
main(int argc, char **argv)
{
	const char *dev = argc > 1 ? argv[1] : "/dev/dri/renderD128";
	struct drm_version v;
	char name[32] = "";
	static struct rp r, other;
	double t;
	int i, error;

	setvbuf(stdout, NULL, _IOLBF, 0);
	memset(&r, 0, sizeof(r));
	r.fd = open(dev, O_RDWR | O_CLOEXEC);
	if (r.fd < 0) {
		printf("%s: %s\n", dev, strerror(errno));
		return (1);
	}
	r.io = io;
	r.map = map;
	memset(&v, 0, sizeof(v));
	v.name = name;
	v.name_len = sizeof(name) - 1;
	if (io(r.fd, DRM_IOCTL_VERSION, &v) != 0 || strcmp(name, "radeon") != 0) {
		printf("%s isn't a radeon with a 3D engine for programs (\"%s\")\n",
		    dev, name);
		return (1);
	}
	printf("%s: radeon %d.%d\n", dev, v.version_major, v.version_minor);
	if ((error = rp_start(&r)) != 0) {
		printf("no buffers: %s\n", strerror(error));
		return (1);
	}
	draw(&r, "first drawing");
	draw(&r, "second drawing");

	/* A second program between the first one's. */
	other = r;
	memset(other.handle, 0, sizeof(other.handle));
	other.fd = open(dev, O_RDWR | O_CLOEXEC);
	if (other.fd < 0 || rp_start(&other) != 0) {
		printf("no second program\n");
		failed = 1;
	} else {
		draw(&other, "another program's");
		draw(&r, "the first one's again");
	}

	/* What must be refused. */
	r.n = 0;
	rp_copy(&r, RP_BACK, RP_THINGS, RP_PIC_BYTES);	/* 256 KB into 8 KB */
	expect("a copy past the end of a buffer", rp_run(&r), EINVAL);
	r.n = 0;
	rp_reg(&r, 0x8020, 1);				/* the engine's reset */
	expect("a register that isn't for programs", rp_run(&r), EINVAL);
	r.n = 0;
	rp_op(&r, 0x32, 3);				/* commands elsewhere */
	rp_put(&r, 0);
	rp_put(&r, 0);
	rp_put(&r, 16);
	rp_buf(&r, RP_THINGS);
	expect("commands that weren't looked at", rp_run(&r), EINVAL);
	r.n = 0;
	rp_reg(&r, 0x28c60, 0x00ffffff);		/* a picture anywhere */
	expect("an address without a buffer", rp_run(&r), EINVAL);
	draw(&r, "after those");

	/* Many small jobs: more than the driver keeps at a time. */
	t = now();
	for (i = 0, error = 0; i < 500 && error == 0; i++) {
		r.n = 0;
		rp_copy(&r, RP_TEXTURE, RP_BACK, 4096);
		error = rp_run(&r);
	}
	if (error == 0)
		error = rp_wait(&r, RP_BACK);
	t = now() - t;
	printf("500 small jobs: %s, %.0f a second\n", error == 0 ? "ok" :
	    strerror(error), 500 / t);
	if (error != 0)
		failed = 1;

	/* One that never ends: a wait for a word nobody writes. */
	r.p[RP_THINGS][RP_NEVER / 4] = 0;
	r.n = 0;
	rp_op(&r, 0x3c, 6);
	rp_put(&r, 0x13);
	rp_put(&r, RP_NEVER);
	rp_put(&r, 0);
	rp_put(&r, 1);
	rp_put(&r, 0xffffffff);
	rp_put(&r, 10);
	rp_buf(&r, RP_THINGS);
	t = now();
	error = rp_run(&r);
	if (error == 0)
		error = rp_wait(&r, RP_THINGS);
	t = now() - t;
	printf("a job that hangs: %s, ended after %.1f s\n", error == 0 ?
	    "ok" : strerror(error), t);
	if (error != 0 || t < 1 || t > 30)
		failed = 1;
	draw(&r, "after the hang");
	if (other.fd >= 0)
		draw(&other, "the other program's after it");
	printf("%s\n", failed ? "drawing by programs: NOT PASSED" :
	    "drawing by programs: PASSED");
	return (failed);
}
