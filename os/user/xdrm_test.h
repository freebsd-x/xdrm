/*
 * xdrm — userspace build for tests.
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The FreeBSD-X Project
 *
 * The test harness API. Deliberately free of DRM headers, so tests can use
 * libdrm's own headers next to it.
 */
#ifndef XDRM_TEST_H
#define XDRM_TEST_H

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

struct xdrm_test_screen {
	void *pixels;
	uint32_t width, height, stride, bpp;
	uint32_t rmask, gmask, bmask;
};

/* Create an xdrm_fb device on a fake screen (pixels owned by the caller). */
int xdrm_test_fb_device(const struct xdrm_test_screen *s);
/* Use this device (made by the test) instead. */
struct xdrm_device;
void xdrm_test_set_device(struct xdrm_device *d);
struct xdrm_device *xdrm_test_device(void);
/* How often xdrm_fb gave the screen back to the console. */
unsigned xdrm_test_console_restores(void);
void xdrm_test_destroy_device(void);
/* Open the device: a real fd whose ioctl()/read() go to xdrm. -1 on error. */
int xdrm_test_open(void);
int xdrm_test_open_render(void);
/* (Plain close() does it too, for these and for dma-bufs and the like.) */
void xdrm_test_close(int fd);
/* mmap of a dumb buffer offset; NULL unless the fd may map it. */
void *xdrm_test_mmap(int fd, uint64_t offset, size_t size);

/* The fake monotonic clock. */
uint64_t xdrm_test_now(void);
void xdrm_test_advance(uint64_t ns);	/* fires due timers */
void xdrm_test_set_privileged(bool root);
/* Called when something sleeps on what only another process would change. */
void xdrm_test_on_sleep(void (*fn)(void));
/* Workers work at the end of each ioctl; if held, only when something sleeps
 * or work() is called (did they?). */
void xdrm_test_hold_workers(bool hold);
bool xdrm_test_work(void);
unsigned xdrm_test_hotplugs(void);	/* times programs were told */
void xdrm_test_ioctl_over(void);
unsigned xdrm_test_wakeups(void);	/* so far */
unsigned xdrm_test_flushes(void);	/* of memory, so far */
/* Live allocations of the core (leak checks). */
long xdrm_test_allocations(void);

#ifdef __cplusplus
}
#endif

#endif
