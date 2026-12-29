/*
 * xdrm — FreeBSD-X's DRM framework.
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The FreeBSD-X Project
 *
 * The FreeBSD kernel side: xdrm_os.h on kernel primitives (malloc, sx/mtx,
 * _sleep, callout, OBJT_SWAP VM objects), and the character device every
 * xdrm device appears as, /dev/dri/cardN: open/close, ioctl, read, poll,
 * kqueue and mmap; and the files userland passes around. Native FreeBSD — no Linux compatibility layer.
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/conf.h>
#include <sys/devctl.h>
#include <sys/event.h>
#include <sys/fcntl.h>
#include <sys/file.h>
#include <sys/filedesc.h>
#include <sys/filio.h>
#include <sys/kernel.h>
#include <sys/lock.h>
#include <sys/malloc.h>
#include <sys/mman.h>
#include <sys/module.h>
#include <sys/mutex.h>
#include <sys/poll.h>
#include <sys/priv.h>
#include <sys/proc.h>
#include <sys/rwlock.h>
#include <sys/selinfo.h>
#include <sys/stat.h>
#include <sys/stdarg.h>
#include <sys/sx.h>
#include <sys/sysctl.h>
#include <sys/taskqueue.h>
#include <sys/time.h>
#include <sys/callout.h>
#include <sys/uio.h>
#include <sys/unistd.h>
#include <sys/user.h>
#include <sys/capsicum.h>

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

struct xdrm_worker {
	struct taskqueue *tq;
	struct task task;
	void (*fn)(void *);
	void *arg;
};

static void
worker_run(void *arg, int pending)
{
	struct xdrm_worker *w = arg;

	(void)pending;
	w->fn(w->arg);
}

struct xdrm_worker *
xdrm_worker_create(const char *name, void (*fn)(void *), void *arg)
{
	struct xdrm_worker *w = xdrm_zalloc(sizeof(*w));

	w->fn = fn;
	w->arg = arg;
	TASK_INIT(&w->task, 0, worker_run, w);
	w->tq = taskqueue_create(name, M_WAITOK, taskqueue_thread_enqueue,
	    &w->tq);
	if (taskqueue_start_threads(&w->tq, 1, PWAIT, "%s", name) != 0) {
		taskqueue_free(w->tq);
		xdrm_free(w);
		return (NULL);
	}
	return (w);
}

void
xdrm_worker_kick(struct xdrm_worker *w)
{
	taskqueue_enqueue(w->tq, &w->task);
}

void
xdrm_worker_destroy(struct xdrm_worker *w)
{
	taskqueue_drain(w->tq, &w->task);
	taskqueue_free(w->tq);
	xdrm_free(w);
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

void
xdrm_whoami(char *name, size_t size)
{
	snprintf(name, size, "%s:%d", curproc->p_comm, (int)curproc->p_pid);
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

void
xdrm_mem_flush(struct xdrm_mem *m)
{

	pmap_flush_cache_range(m->kva, m->kva + ptoa(m->npages));
}

/* ── Files to pass around ────────────────────────────────────────────── */

struct xdrm_fd {
	const struct xdrm_fd_type *type;
	void *obj;
};

/* They need our code, so it stays while there are any. */
static u_int nfds;

static int
fd_ioctl(struct file *fp, u_long cmd, void *data, struct ucred *cred,
    struct thread *td)
{
	struct xdrm_fd *x = fp->f_data;

	if (cmd == FIONBIO || cmd == FIOASYNC)
		return (0);
	return (x->type->ioctl == NULL ? ENOTTY :
	    x->type->ioctl(x->obj, cmd, data));
}

static int
fd_poll(struct file *fp, int events, struct ucred *cred, struct thread *td)
{

	return (events & (POLLIN | POLLRDNORM | POLLOUT | POLLWRNORM));
}

static void
fd_kq_detach(struct knote *kn)
{
}

static int
fd_kq_event(struct knote *kn, long hint)
{

	return (1);
}

static const struct filterops fd_kq = {
	.f_isfd = 1,
	.f_detach = fd_kq_detach,
	.f_event = fd_kq_event,
	.f_copy = knote_triv_copy,
};

static int
fd_kqfilter(struct file *fp, struct knote *kn)
{

	if (kn->kn_filter != EVFILT_READ && kn->kn_filter != EVFILT_WRITE)
		return (EINVAL);
	kn->kn_fop = &fd_kq;
	return (0);
}

static int
fd_stat(struct file *fp, struct stat *sb, struct ucred *cred)
{
	struct xdrm_fd *x = fp->f_data;
	uint64_t size, id;

	bzero(sb, sizeof(*sb));
	sb->st_mode = S_IFREG | 0600;
	sb->st_blksize = PAGE_SIZE;
	if (x->type->info != NULL) {
		x->type->info(x->obj, &size, &id);
		sb->st_size = (off_t)size;
		sb->st_blocks = (blkcnt_t)(size / S_BLKSIZE);
		sb->st_ino = (ino_t)id;
	}
	return (0);
}

static int
fd_close(struct file *fp, struct thread *td)
{
	struct xdrm_fd *x = fp->f_data;

	fp->f_ops = &badfileops;
	fp->f_data = NULL;
	x->type->close(x->obj);
	xdrm_free(x);
	atomic_subtract_int(&nfds, 1);
	return (0);
}

/* Only to ask how big it is. */
static int
fd_seek(struct file *fp, off_t offset, int whence, struct thread *td)
{
	struct xdrm_fd *x = fp->f_data;
	uint64_t size, id;

	if (x->type->info == NULL)
		return (ESPIPE);
	x->type->info(x->obj, &size, &id);
	if (offset != 0 || (whence != L_SET && whence != L_XTND))
		return (EINVAL);
	td->td_uretoff.tdu_off = whence == L_SET ? 0 : (off_t)size;
	return (0);
}

static int
fd_mmap(struct file *fp, vm_map_t map, vm_offset_t *addr, vm_size_t len,
    vm_prot_t prot, vm_prot_t cap_maxprot, int flags, vm_ooffset_t off,
    struct thread *td)
{
	struct xdrm_fd *x = fp->f_data;
	vm_prot_t maxprot = VM_PROT_READ;
	vm_object_t obj;
	uint64_t size, id;
	int error;

	if (x->type->mem == NULL)
		return (ENODEV);
	if ((flags & MAP_SHARED) == 0)
		return (EINVAL);
	if ((fp->f_flag & FWRITE) != 0)
		maxprot |= VM_PROT_WRITE;
	maxprot &= cap_maxprot;
	if ((prot & ~maxprot) != 0)
		return (EACCES);
	x->type->info(x->obj, &size, &id);
	if (off < 0 || len > size || (uint64_t)off > size - len)
		return (EINVAL);
	obj = x->type->mem(x->obj)->obj;
	vm_object_reference(obj);
	error = vm_mmap_object(map, addr, len, prot, maxprot, flags, obj, off,
	    FALSE, td);
	if (error != 0)
		vm_object_deallocate(obj);
	return (error);
}

static int
fd_fill_kinfo(struct file *fp, struct kinfo_file *kif, struct filedesc *fdp)
{

	kif->kf_type = KF_TYPE_DEV;
	return (0);
}

static const struct fileops fd_ops = {
	.fo_read = invfo_rdwr,
	.fo_write = invfo_rdwr,
	.fo_truncate = invfo_truncate,
	.fo_ioctl = fd_ioctl,
	.fo_poll = fd_poll,
	.fo_kqfilter = fd_kqfilter,
	.fo_stat = fd_stat,
	.fo_close = fd_close,
	.fo_chmod = invfo_chmod,
	.fo_chown = invfo_chown,
	.fo_sendfile = invfo_sendfile,
	.fo_seek = fd_seek,
	.fo_fill_kinfo = fd_fill_kinfo,
	.fo_mmap = fd_mmap,
	.fo_cmp = file_kcmp_generic,
	.fo_flags = DFLAG_PASSABLE | DFLAG_SEEKABLE,
};

int
xdrm_fd_create(const struct xdrm_fd_type *t, void *obj, bool writable,
    bool cloexec, int *fd)
{
	struct thread *td = curthread;
	struct xdrm_fd *x;
	struct file *fp;
	int error;

	error = falloc_caps(td, &fp, fd, cloexec ? O_CLOEXEC : 0, NULL);
	if (error != 0)
		return (error);
	x = xdrm_zalloc(sizeof(*x));
	x->type = t;
	x->obj = obj;
	atomic_add_int(&nfds, 1);
	finit(fp, FREAD | (writable ? FWRITE : 0), DTYPE_DEV, x, &fd_ops);
	fdrop(fp, td);
	return (0);
}

void *
xdrm_fd_get(int fd, const struct xdrm_fd_type *t, void *arg)
{
	struct thread *td = curthread;
	struct xdrm_fd *x;
	struct file *fp;
	void *obj = NULL;

	if (fget(td, fd, &cap_no_rights, &fp) != 0)
		return (NULL);
	if (fp->f_ops == &fd_ops) {
		x = fp->f_data;
		if (x->type == t)
			obj = t->ref(x->obj, arg);
	}
	fdrop(fp, td);
	return (obj);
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
	error = xdrm_file_open(dev, cdev->si_drv2 != NULL, &f);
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
	.f_copy = knote_triv_copy,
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

/* (libudev-devd goes by the alias's name: with drm/N it says nothing.) */
void
xdrm_tell_hotplug(struct xdrm_device *dev)
{
	char data[32];

	if (!dev->registered)
		return;
	snprintf(data, sizeof(data), "cdev=dri/card%d", dev->minor);
	devctl_notify("DRM", "CONNECTOR", "HOTPLUG", data);
}

int
xdrm_device_register(struct xdrm_device *dev)
{
	struct sysctl_ctx_list *ctx;
	struct sysctl_oid *oid;
	struct make_dev_args args;
	struct cdev *cdev, *alias;
	char name[16];
	int error = EEXIST, n;

	make_dev_args_init(&args);
	args.mda_flags = MAKEDEV_CHECKNAME | MAKEDEV_WAITOK;
	args.mda_devsw = &xdrm_cdevsw;
	args.mda_uid = UID_ROOT;
	args.mda_gid = XDRM_GID_VIDEO;
	args.mda_mode = 0660;
	args.mda_si_drv1 = dev;
	/*
	 * The names drm-kmod uses, and libdrm knows: drm/N, dri/cardN for
	 * short. It may hold card0: take the first free number.
	 */
	for (n = 0; n < 64 && error == EEXIST; n++)
		error = make_dev_s(&args, &cdev, "drm/%d", n);
	if (error != 0)
		return (error);
	dev->os = cdev;
	dev->minor = n - 1;
	dev->registered = true;
	xdrm_device_counted(true);
	error = make_dev_alias_p(MAKEDEV_CHECKNAME | MAKEDEV_WAITOK, &alias,
	    cdev, "dri/card%d", dev->minor);
	if (error == 0 && dev->gpu != NULL) {
		args.mda_si_drv2 = dev;	/* that it is this one */
		error = make_dev_s(&args, &cdev, "drm/%d", 128 + dev->minor);
		if (error == 0) {
			dev->os_render = cdev;
			error = make_dev_alias_p(MAKEDEV_CHECKNAME |
			    MAKEDEV_WAITOK, &alias, cdev, "dri/renderD%d",
			    128 + dev->minor);
		}
	}
	if (error != 0) {
		xdrm_device_unregister(dev);
		return (error);
	}
	/* How libdrm finds the PCI device. */
	if (dev->busid[0] != '\0') {
		ctx = xdrm_zalloc(sizeof(*ctx));
		sysctl_ctx_init(ctx);
		oid = SYSCTL_ADD_NODE(ctx, SYSCTL_STATIC_CHILDREN(_hw),
		    OID_AUTO, "dri", CTLFLAG_RD | CTLFLAG_MPSAFE, NULL, "DRM");
		snprintf(name, sizeof(name), "%d", dev->minor);
		oid = oid == NULL ? NULL : SYSCTL_ADD_NODE(ctx,
		    SYSCTL_CHILDREN(oid), OID_AUTO, name,
		    CTLFLAG_RD | CTLFLAG_MPSAFE, NULL, "a device");
		if (oid != NULL)
			SYSCTL_ADD_STRING(ctx, SYSCTL_CHILDREN(oid), OID_AUTO,
			    "busid", CTLFLAG_RD, dev->busid, 0, "where it is");
		dev->os_sysctl = ctx;
	}
	xdrm_log("%s on /dev/dri/card%d\n", dev->driver->name, dev->minor);
	return (0);
}

bool
xdrm_device_retire(struct xdrm_device *dev)
{

	xdrm_lock_lock(dev->lock);
	if (dev->nfiles == 0 && dev->nexports == 0)
		dev->retired = true;
	xdrm_lock_unlock(dev->lock);
	return (dev->retired);
}

void
xdrm_device_unregister(struct xdrm_device *dev)
{
	if (!dev->registered)
		return;
	if (dev->os_sysctl != NULL) {
		sysctl_ctx_free(dev->os_sysctl);
		xdrm_free(dev->os_sysctl);
		dev->os_sysctl = NULL;
	}
	/* Waits for threads inside the device; runs dtors of open files. */
	if (dev->os_render != NULL)
		destroy_dev(dev->os_render);
	destroy_dev(dev->os);
	dev->os = dev->os_render = NULL;
	dev->registered = false;
	xdrm_device_counted(false);
}

static int
xdrm_modevent(module_t mod, int type, void *data)
{
	switch (type) {
	case MOD_LOAD:
		return (0);
	case MOD_QUIESCE:
	case MOD_UNLOAD:
		return (atomic_load_int(&nfds) != 0 || xdrm_fbcon_kept() ?
		    EBUSY : 0);
	default:
		return (EOPNOTSUPP);
	}
}

static moduledata_t xdrm_mod = { "xdrm", xdrm_modevent, NULL };
DECLARE_MODULE(xdrm, xdrm_mod, SI_SUB_DRIVERS, SI_ORDER_FIRST);
MODULE_VERSION(xdrm, 1);
