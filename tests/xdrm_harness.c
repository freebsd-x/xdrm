/*
 * xdrm — test harness.
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The FreeBSD-X Project
 *
 * Gives tests a real file descriptor for an xdrm device: ioctl() and read()
 * on it are interposed here (this file is linked into the test executable,
 * so libdrm's calls resolve to these first) and go to the xdrm core, exactly
 * as the kernel's cdev glue would hand them over.
 */
#include <sys/types.h>
#include <sys/ioccom.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdlib.h>
#include <unistd.h>

#include "xdrm/xdrm.h"
#include "../drivers/fb/xdrm_fbdrv.h"
#include "../os/user/xdrm_test.h"

#define MAX_FDS 64

static struct xdrm_device *dev;
static struct xdrm_file *files[MAX_FDS];

static unsigned console_restores;

static void
count_restore(void *arg)
{

	(void)arg;
	console_restores++;
}

int
xdrm_test_fb_device(const struct xdrm_test_screen *s)
{
	struct xdrm_fb_scanout so;

	memset(&so, 0, sizeof(so));
	so.vaddr = s->pixels;
	so.width = s->width;
	so.height = s->height;
	so.stride = s->stride;
	so.bpp = s->bpp;
	so.rmask = s->rmask;
	so.gmask = s->gmask;
	so.bmask = s->bmask;
	so.size = (uint64_t)s->stride * s->height;
	so.console_restore = count_restore;
	console_restores = 0;
	return (xdrm_fbdrv_create(&so, &dev));
}

void
xdrm_test_set_device(struct xdrm_device *d)
{

	dev = d;
}

struct xdrm_device *
xdrm_test_device(void)
{

	return (dev);
}

unsigned
xdrm_test_console_restores(void)
{

	return (console_restores);
}

void
xdrm_test_destroy_device(void)
{
	xdrm_device_free(dev);
	dev = NULL;
}

int
xdrm_test_open(void)
{
	int fd = open("/dev/null", O_RDWR);

	if (fd < 0 || fd >= MAX_FDS) {
		if (fd >= 0)
			close(fd);
		return (-1);
	}
	if (xdrm_file_open(dev, &files[fd]) != 0) {
		close(fd);
		return (-1);
	}
	return (fd);
}

void
xdrm_test_close(int fd)
{
	if (fd >= 0 && fd < MAX_FDS && files[fd] != NULL) {
		xdrm_file_close(files[fd]);
		files[fd] = NULL;
	}
	close(fd);
}

void *
xdrm_test_mmap(int fd, uint64_t offset, size_t size)
{
	struct xdrm_gem *g;
	void *p;

	if (fd < 0 || fd >= MAX_FDS || files[fd] == NULL)
		return (NULL);
	xdrm_lock_lock(dev->lock);
	g = xdrm_gem_lookup_mmap(files[fd], offset, size);
	p = g != NULL ? g->kva : NULL;
	if (g != NULL)
		xdrm_gem_put(g);
	xdrm_lock_unlock(dev->lock);
	return (p);
}

static struct xdrm_file *
ours(int fd)
{
	return (fd >= 0 && fd < MAX_FDS ? files[fd] : NULL);
}

int
ioctl(int fd, unsigned long req, ...)
{
	static int (*real)(int, unsigned long, ...);
	struct xdrm_file *f = ours(fd);
	va_list ap;
	void *arg;
	int error;

	va_start(ap, req);
	arg = va_arg(ap, void *);
	va_end(ap);
	if (f == NULL) {
		if (real == NULL)
			real = (int (*)(int, unsigned long, ...))dlsym(RTLD_NEXT,
			    "ioctl");
		return (real(fd, req, arg));
	}
	error = xdrm_ioctl(f, req, arg);
	if (error != 0) {
		errno = error;
		return (-1);
	}
	return (0);
}

ssize_t
read(int fd, void *buf, size_t len)
{
	static ssize_t (*real)(int, void *, size_t);
	struct xdrm_file *f = ours(fd);
	size_t done;
	int error;

	if (f == NULL) {
		if (real == NULL)
			real = (ssize_t (*)(int, void *, size_t))dlsym(RTLD_NEXT,
			    "read");
		return (real(fd, buf, len));
	}
	error = xdrm_file_read(f, buf, len, true, &done);
	if (error != 0) {
		errno = error == EWOULDBLOCK ? EAGAIN : error;
		return (-1);
	}
	return ((ssize_t)done);
}
