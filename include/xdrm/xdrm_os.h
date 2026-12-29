/*
 * xdrm — FreeBSD-X's DRM framework.
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The FreeBSD-X Project
 *
 * The services the core needs from the operating system. The core (core/)
 * and the drivers' portable parts are written only against this header, so
 * the same code builds into the kernel module (os/freebsd) and into the
 * userspace test library (os/user), where the tests drive it with real
 * libdrm.
 *
 * Errors are positive errno values, as in the FreeBSD kernel.
 */
#ifndef XDRM_OS_H
#define XDRM_OS_H

#ifdef _KERNEL
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <sys/queue.h>
#include <sys/stdint.h>
#else
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/queue.h>
#endif

#ifndef __printflike
#define __printflike(a, b) __attribute__((__format__(__printf__, a, b)))
#endif

#ifdef __cplusplus
extern "C" {
#endif

#ifdef _KERNEL
/*
 * FreeBSD (os/freebsd/xdrm_console.c). The screen is the console's again:
 * vt repaints all of it at its next flush (fits a driver's console_restore
 * hook; arg unused). And a drm-kmod driver that owns the display instead
 * (its module's name), or NULL: a driver does not attach then.
 */
void xdrm_console_restore(void *arg);
const char *xdrm_native_driver(void);

/*
 * FreeBSD (os/freebsd/xdrm_fbcon.c): the text console drawn into a picture
 * of the driver's instead of the firmware's. The picture stays mapped until
 * the console is detached.
 */
struct xdrm_fbcon;
struct xdrm_fbcon_picture {
	void *vaddr;
	uint32_t width, height;
	uint32_t stride;		/* bytes per line */
	uint32_t bpp;			/* 16, 24 or 32 */
	uint32_t rmask, gmask, bmask;
	/*
	 * The kernel has crashed: put this picture on the screen, for the
	 * message. Optional; called more than once. Nothing else runs any
	 * more and locks may be held for good: no locks, no sleeping, and
	 * if the screen cannot be had by writing registers, nothing.
	 */
	void (*crash)(void *arg);
	void *arg;
};
bool xdrm_fbcon_wanted(void);		/* hw.xdrm.fbcon */
/* NULL: switched off (hw.xdrm.fbcon), or the console stays where it is. */
struct xdrm_fbcon *xdrm_fbcon_attach(const struct xdrm_fbcon_picture *pic);
/* False: the picture must stay mapped for good. NULL is fine. */
bool xdrm_fbcon_detach(struct xdrm_fbcon *con);
bool xdrm_fbcon_kept(void);		/* one could not be: xdrm.ko stays */
#endif

/* Memory. May sleep; returns zeroed memory or NULL. */
void *xdrm_zalloc(size_t size);
void xdrm_free(void *p);

/*
 * Locks. A "sleep" lock may be held across sleeping (and is dropped by
 * xdrm_sleep); a "spin" lock may be taken from timer context and must not
 * be held while sleeping except through xdrm_sleep.
 */
struct xdrm_lock;
struct xdrm_lock *xdrm_lock_create(const char *name, bool sleepable);
void xdrm_lock_destroy(struct xdrm_lock *l);
void xdrm_lock_lock(struct xdrm_lock *l);
void xdrm_lock_unlock(struct xdrm_lock *l);
void xdrm_lock_assert_held(struct xdrm_lock *l);

/*
 * Sleep on chan, dropping l (held on entry and on return) until
 * xdrm_wakeup(chan), the deadline (monotonic ns; 0 = none) or a signal.
 * Returns 0 when woken, EWOULDBLOCK at the deadline, EINTR/ERESTART on a
 * signal (only when interruptible).
 */
int xdrm_sleep(void *chan, struct xdrm_lock *l, uint64_t deadline_ns,
    bool interruptible);
void xdrm_wakeup(void *chan);

/* Monotonic clock (CLOCK_MONOTONIC), nanoseconds. */
uint64_t xdrm_now_ns(void);

/* User memory. uptr is the user address as it appears in ioctl structs. */
int xdrm_copyin(uint64_t uptr, void *kaddr, size_t len);
int xdrm_copyout(const void *kaddr, uint64_t uptr, size_t len);

/* Whether the calling thread is privileged (root). */
bool xdrm_caller_privileged(void);

/*
 * A one-shot timer. fn runs in timer context with lock (a spin lock) held.
 * Arming re-arms (replaces any earlier deadline).
 */
struct xdrm_timer;
struct xdrm_timer *xdrm_timer_create(void (*fn)(void *), void *arg,
    struct xdrm_lock *lock);
void xdrm_timer_arm(struct xdrm_timer *t, uint64_t deadline_ns); /* lock held */
void xdrm_timer_cancel(struct xdrm_timer *t);			  /* lock held */
void xdrm_timer_destroy(struct xdrm_timer *t);	/* lock not held; waits */

/*
 * A thread of its own that calls fn, without locks, some time after each
 * kick (for several, maybe only once). destroy: after the last.
 */
struct xdrm_worker;
struct xdrm_worker *xdrm_worker_create(const char *name, void (*fn)(void *),
    void *arg);
void xdrm_worker_kick(struct xdrm_worker *w);
void xdrm_worker_destroy(struct xdrm_worker *w);

/*
 * Tell programs that a connector's monitor came or went: they ask what is
 * connected then. (devd's DRM CONNECTOR HOTPLUG, as drm-kmod's.) May sleep.
 */
struct xdrm_device;
void xdrm_tell_hotplug(struct xdrm_device *dev);

/*
 * Buffer memory for GEM objects: pageable-but-wired system memory, mapped
 * into the kernel (kva) and mappable by user processes (os glue). The memory
 * lives on while a user mapping exists, even after xdrm_mem_free. With wc,
 * every mapping is write-combining, for hardware that does not see the CPU's
 * caches (a display engine).
 */
struct xdrm_mem;
struct xdrm_mem *xdrm_mem_alloc(size_t size, bool wc, void **kva);
/* Bus address of its i-th 4 KB page. */
uint64_t xdrm_mem_paddr(struct xdrm_mem *m, size_t i);
void xdrm_mem_free(struct xdrm_mem *m);
/* Write what the CPU's caches hold of it to memory. */
void xdrm_mem_flush(struct xdrm_mem *m);

/*
 * Files the core makes, for userland to pass around. They are always ready
 * (poll). All of a type's functions are called without locks held.
 */
struct xdrm_fd_type {
	/* The object, kept by a reference, or NULL: not for this arg. */
	void *(*ref)(void *obj, void *arg);
	void (*close)(void *obj);	/* no descriptor has it any more */
	/* Optional. data is a kernel copy, as for xdrm_ioctl. */
	int (*ioctl)(void *obj, unsigned long cmd, void *data);
	/* Optional: how big, and which one; what to mmap. */
	void (*info)(void *obj, uint64_t *size, uint64_t *id);
	struct xdrm_mem *(*mem)(void *obj);
};
/* A new descriptor in the calling process. It owns obj if this succeeds. */
int xdrm_fd_create(const struct xdrm_fd_type *t, void *obj, bool writable,
    bool cloexec, int *fd);
/* What t->ref says of the object behind fd; NULL if it is not of that type.
 * Device locks must not be held. */
void *xdrm_fd_get(int fd, const struct xdrm_fd_type *t, void *arg);

/* Tell pollers / readers of a file that events are waiting (event lock held). */
struct xdrm_file;
void xdrm_os_file_notify(struct xdrm_file *f);

void xdrm_log(const char *fmt, ...) __printflike(1, 2);
/* The calling program, for the log: "name:pid". */
void xdrm_whoami(char *name, size_t size);

#ifdef __cplusplus
}
#endif

#endif /* XDRM_OS_H */
