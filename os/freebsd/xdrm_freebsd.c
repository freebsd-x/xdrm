/*
 * xdrm — FreeBSD-X's DRM framework.
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The FreeBSD-X Project
 *
 * The FreeBSD kernel side: xdrm_os.h on kernel primitives (malloc, sx/mtx,
 * _sleep, callout, OBJT_SWAP VM objects), and the character device every
 * xdrm device appears as, /dev/dri/cardN: open/close, ioctl, read, poll,
 * kqueue and mmap. Native FreeBSD — no Linux compatibility layer.
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/conf.h>
#include <sys/event.h>
#include <sys/fcntl.h>
#include <sys/filio.h>
#include <sys/kernel.h>
#include <sys/lock.h>
#include <sys/malloc.h>
#include <sys/module.h>
#include <sys/mutex.h>
#include <sys/poll.h>
#include <sys/priv.h>
#include <sys/proc.h>
#include <sys/rwlock.h>
#include <sys/selinfo.h>
#include <sys/stdarg.h>
#include <sys/sx.h>
#include <sys/time.h>
#include <sys/callout.h>
#include <sys/uio.h>

#include <vm/vm.h>
#include <vm/vm_param.h>
#include <vm/vm_extern.h>
#include <vm/vm_object.h>
#include <vm/vm_page.h>
#include <vm/vm_pager.h>
#include <vm/pmap.h>

#include "xdrm_internal.h"

MALLOC_DEFINE(M_XDRM, "xdrm", "xdrm DRM framework");

/* ── Memory, locks, sleeping ─────────────────────────────────────────── */

void *
xdrm_zalloc(size_t size)
{
	return (malloc(size ? size : 1, M_XDRM, M_WAITOK | M_ZERO));
}

void
xdrm_free(void *p)
{
	free(p, M_XDRM);
}

struct xdrm_lock {
	bool sleepable;
	struct sx sx;
	struct mtx mtx;
};

struct xdrm_lock *
xdrm_lock_create(const char *name, bool sleepable)
{
	struct xdrm_lock *l = xdrm_zalloc(sizeof(*l));

	l->sleepable = sleepable;
	if (sleepable)
		sx_init(&l->sx, name);
	else
		mtx_init(&l->mtx, name, NULL, MTX_DEF);
	return (l);
}

void
xdrm_lock_destroy(struct xdrm_lock *l)
{
	if (l->sleepable)
		sx_destroy(&l->sx);
	else
		mtx_destroy(&l->mtx);
	xdrm_free(l);
}

void
xdrm_lock_lock(struct xdrm_lock *l)
{
	if (l->sleepable)
		sx_xlock(&l->sx);
	else
		mtx_lock(&l->mtx);
}

void
xdrm_lock_unlock(struct xdrm_lock *l)
{
	if (l->sleepable)
		sx_xunlock(&l->sx);
	else
		mtx_unlock(&l->mtx);
}

void
xdrm_lock_assert_held(struct xdrm_lock *l)
{
	if (l->sleepable)
		sx_assert(&l->sx, SA_XLOCKED);
	else
		mtx_assert(&l->mtx, MA_OWNED);
}

uint64_t
xdrm_now_ns(void)
{
	struct timespec ts;

	nanouptime(&ts);	/* CLOCK_MONOTONIC */
	return ((uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec);
}

int
xdrm_sleep(void *chan, struct xdrm_lock *l, uint64_t deadline_ns,
    bool interruptible)
{
	struct lock_object *lo = l->sleepable ? &l->sx.lock_object :
	    &l->mtx.lock_object;
	int pri = interruptible ? PCATCH : 0;
	sbintime_t sbt = 0;
	int flags = 0;

	if (deadline_ns != 0) {
		if (deadline_ns <= xdrm_now_ns())
			return (EWOULDBLOCK);
		sbt = nstosbt(deadline_ns);
		flags = C_ABSOLUTE;
	}
	return (_sleep(chan, lo, pri, "xdrm", sbt, 0, flags));
}

void
xdrm_wakeup(void *chan)
{
	wakeup(chan);
}

int
xdrm_copyin(uint64_t uptr, void *kaddr, size_t len)
{
	if (len == 0)
		return (0);
	return (copyin((const void *)(uintptr_t)uptr, kaddr, len));
}

int
xdrm_copyout(const void *kaddr, uint64_t uptr, size_t len)
{
	if (len == 0)
		return (0);
	return (copyout(kaddr, (void *)(uintptr_t)uptr, len));
}

bool
xdrm_caller_privileged(void)
{
	return (priv_check(curthread, PRIV_DRIVER) == 0);
}

void
xdrm_log(const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	printf("xdrm: ");
	vprintf(fmt, ap);
	va_end(ap);
}

/* ── Timers ──────────────────────────────────────────────────────────── */

struct xdrm_timer {
	struct callout co;
	void (*fn)(void *);
	void *arg;
};

static void
timer_cb(void *arg)
{
	struct xdrm_timer *t = arg;

	t->fn(t->arg);	/* callout_init_mtx: the lock is held */
}

struct xdrm_timer *
xdrm_timer_create(void (*fn)(void *), void *arg, struct xdrm_lock *lock)
{
	struct xdrm_timer *t = xdrm_zalloc(sizeof(*t));

	t->fn = fn;
	t->arg = arg;
	callout_init_mtx(&t->co, &lock->mtx, 0);
	return (t);
}

void
xdrm_timer_arm(struct xdrm_timer *t, uint64_t deadline_ns)
{
	callout_reset_sbt(&t->co, nstosbt(deadline_ns), 0, timer_cb, t,
	    C_ABSOLUTE);
}

void
xdrm_timer_cancel(struct xdrm_timer *t)
{
	callout_stop(&t->co);
}

void
xdrm_timer_destroy(struct xdrm_timer *t)
{
	callout_drain(&t->co);
	xdrm_free(t);
}

/* ── GEM memory ──────────────────────────────────────────────────────── */

/*
 * Swap-backed VM object, every page wired and mapped into the kernel. User
 * mappings take their own reference on the object, so the pages outlive
 * xdrm_mem_free while a process still maps them (they are merely unwired).
 */
struct xdrm_mem {
	vm_object_t obj;
	vm_offset_t kva;
	vm_page_t *pages;
	size_t npages;
};

struct xdrm_mem *
xdrm_mem_alloc(size_t size, bool wc, void **kva)
{
	struct xdrm_mem *m;
	size_t i;

	size = round_page(size);
	m = xdrm_zalloc(sizeof(*m));
	m->npages = atop(size);
	m->obj = vm_pager_allocate(OBJT_SWAP, NULL, size,
	    VM_PROT_READ | VM_PROT_WRITE, 0, curthread->td_ucred);
	if (m->obj == NULL) {
		xdrm_free(m);
		return (NULL);
	}
	m->pages = malloc(m->npages * sizeof(vm_page_t), M_XDRM,
	    M_WAITOK | M_ZERO);
	VM_OBJECT_WLOCK(m->obj);
	/* Before it has pages: each takes the attribute when allocated. */
	if (wc)
		(void)vm_object_set_memattr(m->obj, VM_MEMATTR_WRITE_COMBINING);
	for (i = 0; i < m->npages; i++) {
		if (vm_page_grab_valid(&m->pages[i], m->obj, i,
		    VM_ALLOC_NORMAL | VM_ALLOC_NOBUSY | VM_ALLOC_WIRED) !=
		    VM_PAGER_OK) {
			VM_OBJECT_WUNLOCK(m->obj);
			m->npages = i;
			goto fail;
		}
	}
	VM_OBJECT_WUNLOCK(m->obj);
	m->kva = kva_alloc(size);
	if (m->kva == 0)
		goto fail;
	pmap_qenter(m->kva, m->pages, (int)m->npages);
	*kva = (void *)m->kva;
	return (m);
fail:
	for (i = 0; i < m->npages; i++)
		vm_page_unwire(m->pages[i], PQ_ACTIVE);
	vm_object_deallocate(m->obj);
	free(m->pages, M_XDRM);
	xdrm_free(m);
	return (NULL);
}

uint64_t
xdrm_mem_paddr(struct xdrm_mem *m, size_t i)
{
	return (VM_PAGE_TO_PHYS(m->pages[i]));
}

void
xdrm_mem_free(struct xdrm_mem *m)
{
	size_t i;

	if (m == NULL)
		return;
	pmap_qremove(m->kva, (int)m->npages);
	kva_free(m->kva, ptoa(m->npages));
	for (i = 0; i < m->npages; i++)
		vm_page_unwire(m->pages[i], PQ_ACTIVE);
	vm_object_deallocate(m->obj);
	free(m->pages, M_XDRM);
	xdrm_free(m);
}

/* ── The character device ────────────────────────────────────────────── */

struct xdrm_file_os {
	struct selinfo sel;
};

void
xdrm_os_file_notify(struct xdrm_file *f)
{
	wakeup(&f->events);
	selwakeup(&f->os->sel);
	KNOTE_LOCKED(&f->os->sel.si_note, 0);
}

static d_open_t xdrm_cdev_open;
static d_read_t xdrm_cdev_read;
static d_ioctl_t xdrm_cdev_ioctl;
static d_poll_t xdrm_cdev_poll;
static d_kqfilter_t xdrm_cdev_kqfilter;
static d_mmap_single_t xdrm_cdev_mmap_single;

static struct cdevsw xdrm_cdevsw = {
	.d_version = D_VERSION,
	.d_open = xdrm_cdev_open,
	.d_read = xdrm_cdev_read,
	.d_ioctl = xdrm_cdev_ioctl,
	.d_poll = xdrm_cdev_poll,
	.d_kqfilter = xdrm_cdev_kqfilter,
	.d_mmap_single = xdrm_cdev_mmap_single,
	.d_name = "xdrm",
};

static void
xdrm_cdev_dtor(void *arg)
{
	struct xdrm_file *f = arg;
	struct xdrm_file_os *os = f->os;

	seldrain(&os->sel);
	knlist_clear(&os->sel.si_note, 0);
	knlist_destroy(&os->sel.si_note);
	xdrm_file_close(f);
	free(os, M_XDRM);
}

static int
xdrm_cdev_open(struct cdev *cdev, int oflags, int devtype, struct thread *td)
{
	struct xdrm_device *dev = cdev->si_drv1;
	struct xdrm_file_os *os;
	struct xdrm_file *f;
	int error;

	if (dev == NULL)
		return (ENXIO);
	os = malloc(sizeof(*os), M_XDRM, M_WAITOK | M_ZERO);
	knlist_init_mtx(&os->sel.si_note, &dev->event_lock->mtx);
	error = xdrm_file_open(dev, &f);
	if (error != 0) {
		knlist_destroy(&os->sel.si_note);
		free(os, M_XDRM);
		return (error);
	}
	f->os = os;
	error = devfs_set_cdevpriv(f, xdrm_cdev_dtor);
	if (error != 0)
		xdrm_cdev_dtor(f);
	return (error);
}

static int
xdrm_cdev_ioctl(struct cdev *cdev, u_long cmd, caddr_t data, int fflag,
    struct thread *td)
{
	struct xdrm_file *f;
	int error;

	/* fcntl(O_NONBLOCK / O_ASYNC) reach the driver as these. */
	if (cmd == FIONBIO || cmd == FIOASYNC)
		return (0);
	error = devfs_get_cdevpriv((void **)&f);
	if (error != 0)
		return (error);
	return (xdrm_ioctl(f, cmd, data));
}

static int
xdrm_cdev_read(struct cdev *cdev, struct uio *uio, int ioflag)
{
	struct xdrm_file *f;
	uint8_t buf[XDRM_EVENT_SPACE];
	size_t len, done;
	int error;

	error = devfs_get_cdevpriv((void **)&f);
	if (error != 0)
		return (error);
	len = MIN((size_t)uio->uio_resid, sizeof(buf));
	error = xdrm_file_read(f, buf, len, !(ioflag & O_NONBLOCK), &done);
	if (error != 0)
		return (error);
	if (done == 0)
		return ((ioflag & O_NONBLOCK) ? EAGAIN : 0);
	return (uiomove(buf, (int)done, uio));
}

static int
xdrm_cdev_poll(struct cdev *cdev, int events, struct thread *td)
{
	struct xdrm_file *f;
	int revents = 0;

	if (devfs_get_cdevpriv((void **)&f) != 0)
		return (POLLHUP);
	revents = events & (POLLOUT | POLLWRNORM);
	if (events & (POLLIN | POLLRDNORM)) {
		xdrm_lock_lock(f->dev->event_lock);
		if (xdrm_file_readable(f))
			revents |= events & (POLLIN | POLLRDNORM);
		else
			selrecord(td, &f->os->sel);
		xdrm_lock_unlock(f->dev->event_lock);
	}
	return (revents);
}

static void
xdrm_kq_detach(struct knote *kn)
{
	struct xdrm_file *f = kn->kn_hook;

	knlist_remove(&f->os->sel.si_note, kn, 0);
}

static int
xdrm_kq_event(struct knote *kn, long hint)
{
	struct xdrm_file *f = kn->kn_hook;

	return (xdrm_file_readable(f));	/* knlist lock = event lock: held */
}

static const struct filterops xdrm_kq_read = {
	.f_isfd = 1,
	.f_detach = xdrm_kq_detach,
	.f_event = xdrm_kq_event,
};

static int
xdrm_cdev_kqfilter(struct cdev *cdev, struct knote *kn)
{
	struct xdrm_file *f;
	int error;

	error = devfs_get_cdevpriv((void **)&f);
	if (error != 0)
		return (error);
	if (kn->kn_filter != EVFILT_READ)
		return (EINVAL);
	kn->kn_fop = &xdrm_kq_read;
	kn->kn_hook = f;
	knlist_add(&f->os->sel.si_note, kn, 0);
	return (0);
}

static int
xdrm_cdev_mmap_single(struct cdev *cdev, vm_ooffset_t *offset, vm_size_t size,
    vm_object_t *object, int nprot)
{
	struct xdrm_file *f;
	struct xdrm_gem *g;
	int error;

	error = devfs_get_cdevpriv((void **)&f);
	if (error != 0)
		return (error);
	xdrm_lock_lock(f->dev->lock);
	g = xdrm_gem_lookup_mmap(f, (uint64_t)*offset, size);
	if (g == NULL) {
		xdrm_lock_unlock(f->dev->lock);
		return (EINVAL);
	}
	*object = xdrm_gem_mem(g)->obj;
	vm_object_reference(*object);
	*offset = 0;
	xdrm_gem_put(g);
	xdrm_lock_unlock(f->dev->lock);
	return (0);
}

/* ── Registering devices (drivers call these) ────────────────────────── */

#define XDRM_GID_VIDEO	44

int
xdrm_device_register(struct xdrm_device *dev)
{
	struct make_dev_args args;
	struct cdev *cdev;
	int error = EEXIST, n;

	make_dev_args_init(&args);
	args.mda_flags = MAKEDEV_CHECKNAME | MAKEDEV_WAITOK;
	args.mda_devsw = &xdrm_cdevsw;
	args.mda_uid = UID_ROOT;
	args.mda_gid = XDRM_GID_VIDEO;
	args.mda_mode = 0660;
	args.mda_si_drv1 = dev;
	/* drm-kmod may hold card0: take the first free number. */
	for (n = 0; n < 64 && error == EEXIST; n++)
		error = make_dev_s(&args, &cdev, "dri/card%d", n);
	if (error != 0)
		return (error);
	dev->os = cdev;
	dev->minor = n - 1;
	dev->registered = true;
	xdrm_log("%s on /dev/dri/card%d\n", dev->driver->name, dev->minor);
	return (0);
}

bool
xdrm_device_busy(struct xdrm_device *dev)
{
	bool busy;

	xdrm_lock_lock(dev->lock);
	busy = dev->nfiles > 0;
	xdrm_lock_unlock(dev->lock);
	return (busy);
}

void
xdrm_device_unregister(struct xdrm_device *dev)
{
	if (!dev->registered)
		return;
	/* Waits for threads inside the device; runs dtors of open files. */
	destroy_dev(dev->os);
	dev->registered = false;
}

static int
xdrm_modevent(module_t mod, int type, void *data)
{
	switch (type) {
	case MOD_LOAD:
	case MOD_UNLOAD:
		return (0);
	default:
		return (EOPNOTSUPP);
	}
}

static moduledata_t xdrm_mod = { "xdrm", xdrm_modevent, NULL };
DECLARE_MODULE(xdrm, xdrm_mod, SI_SUB_DRIVERS, SI_ORDER_FIRST);
MODULE_VERSION(xdrm, 1);
