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

#define MAX_FDS 1024

static struct xdrm_device *dev;
static struct xdrm_file *files[MAX_FDS];
/* dma-bufs and such */
static struct {
	const struct xdrm_fd_type *type;
	void *obj;
} others[MAX_FDS];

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

static int
real_close(int fd)
{
	static int (*real)(int);

	if (real == NULL)
		real = (int (*)(int))dlsym(RTLD_NEXT, "close");
	return (real(fd));
}

static int
null_fd(void)
{
	int fd = open("/dev/null", O_RDWR);

	if (fd >= MAX_FDS) {
		real_close(fd);
		return (-1);
	}
	return (fd);
}

int
xdrm_fd_create(const struct xdrm_fd_type *t, void *obj, bool writable,
    bool cloexec, int *fd)
{

	(void)writable;
	(void)cloexec;
	*fd = null_fd();
	if (*fd < 0)
		return (EMFILE);
	others[*fd].type = t;
	others[*fd].obj = obj;
	return (0);
}

void *
xdrm_fd_get(int fd, const struct xdrm_fd_type *t, void *arg)
{

	return (fd >= 0 && fd < MAX_FDS && others[fd].type == t ?
	    t->ref(others[fd].obj, arg) : NULL);
}

int
close(int fd)
{
	const struct xdrm_fd_type *t;

	if (fd >= 0 && fd < MAX_FDS) {
		if (files[fd] != NULL) {
			struct xdrm_file *f = files[fd];
			int i;

			/* (Closed with the last of its descriptors.) */
			files[fd] = NULL;
			for (i = 0; i < MAX_FDS && files[i] != f; i++)
				;
			if (i == MAX_FDS)
				xdrm_file_close(f);
		}
		t = others[fd].type;
		others[fd].type = NULL;
		if (t != NULL)
			t->close(others[fd].obj);
	}
	return (real_close(fd));
}

/* Another descriptor for a file of the device's, as Mesa's loader makes. */
static int
dup_ours(int fd)
{
	int to = null_fd();

	if (to >= 0)
		files[to] = files[fd];
	else
		errno = EMFILE;
	return (to);
}

int
dup(int fd)
{
	static int (*real)(int);

	if (fd >= 0 && fd < MAX_FDS && files[fd] != NULL)
		return (dup_ours(fd));
	if (real == NULL)
		real = (int (*)(int))dlsym(RTLD_NEXT, "dup");
	return (real(fd));
}

int
fcntl(int fd, int cmd, ...)
{
	static int (*real)(int, int, ...);
	va_list ap;
	long arg;

	va_start(ap, cmd);
	arg = va_arg(ap, long);
	va_end(ap);
	if ((cmd == F_DUPFD || cmd == F_DUPFD_CLOEXEC) && fd >= 0 &&
	    fd < MAX_FDS && files[fd] != NULL)
		return (dup_ours(fd));
	if (real == NULL)
		real = (int (*)(int, int, ...))dlsym(RTLD_NEXT, "fcntl");
	return (real(fd, cmd, arg));
}

off_t
lseek(int fd, off_t off, int whence)
{
	static off_t (*real)(int, off_t, int);
	uint64_t size, id;

	if (fd >= 0 && fd < MAX_FDS && others[fd].type != NULL &&
	    others[fd].type->info != NULL) {
		others[fd].type->info(others[fd].obj, &size, &id);
		return (whence == SEEK_END ? (off_t)size : 0);
	}
	if (real == NULL)
		real = (off_t (*)(int, off_t, int))dlsym(RTLD_NEXT, "lseek");
	return (real(fd, off, whence));
}

static int
test_open(bool render)
{
	int fd = null_fd();

	if (fd >= 0 && xdrm_file_open(dev, render, &files[fd]) != 0) {
		real_close(fd);
		return (-1);
	}
	return (fd);
}

int
xdrm_test_open(void)
{

	return (test_open(false));
}

int
xdrm_test_open_render(void)
{

	return (test_open(true));
}

void
xdrm_test_close(int fd)
{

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
	if (fd >= 0 && fd < MAX_FDS && others[fd].type != NULL) {
		error = others[fd].type->ioctl == NULL ? ENOTTY :
		    others[fd].type->ioctl(others[fd].obj, req, arg);
		if (error != 0) {
			errno = error;
			return (-1);
		}
		return (0);
	}
	if (f == NULL) {
		if (real == NULL)
			real = (int (*)(int, unsigned long, ...))dlsym(RTLD_NEXT,
			    "ioctl");
		return (real(fd, req, arg));
	}
	error = xdrm_ioctl(f, req, arg);
	xdrm_test_ioctl_over();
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

int
xdrm_test_is_ours(int fd)
{

	return (ours(fd) != NULL);
}
