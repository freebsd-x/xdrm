/*
 * xdrm — FreeBSD-X's DRM framework.
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The FreeBSD-X Project
 *
 * Sync objects, sync files, and buffers as files (PRIME's dma-bufs).
 *
 * The GPU runs its batches in the order they were queued. So a fence is only
 * a number: it has happened when so many batches are done (dev->gpu_done).
 * A sync file is always done: making one waits until it is.
 */
#include "xdrm_internal.h"

#include <sys/fcntl.h>
#include <sys/ioccom.h>

#define MAX_SYNCOBJS	65536	/* per file, and per call */

/* ── Sync files ──────────────────────────────────────────────────────── */

/* Linux's interface, <linux/sync_file.h> and <linux/dma-buf.h>. */
struct sync_merge {
	char name[32];
	int32_t fd2, fence;
	uint32_t flags, pad;
};

struct sync_info {
	char name[32];
	int32_t status;
	uint32_t flags, num_fences, pad;
	uint64_t fences;
};

struct sync_fence {
	char obj_name[32], driver_name[32];
	int32_t status;
	uint32_t flags;
	uint64_t timestamp_ns;
};

struct dma_buf_sync_file {
	uint32_t flags;
	int32_t fd;
};

#define SYNC_MERGE		_IOWR('>', 3, struct sync_merge)
#define SYNC_FILE_INFO		_IOWR('>', 4, struct sync_info)
#define DMA_BUF_SYNC		_IOW('b', 0, uint64_t)
#define DMA_BUF_SET_NAME_A	_IOW('b', 1, uint32_t)
#define DMA_BUF_SET_NAME_B	_IOW('b', 1, uint64_t)
#define DMA_BUF_EXPORT_SYNC	_IOWR('b', 2, struct dma_buf_sync_file)
#define DMA_BUF_IMPORT_SYNC	_IOW('b', 3, struct dma_buf_sync_file)
#define DMA_BUF_READ		1
#define DMA_BUF_WRITE		2
#define DMA_BUF_END		4

struct sync_file {
	uint64_t done_ns;
};

static void *
sync_file_ref(void *obj, void *arg)
{

	(void)arg;
	return (obj);	/* only whether it is one */
}

static int
sync_file_ioctl(void *obj, unsigned long cmd, void *data)
{
	struct sync_file *s = obj;
	struct sync_merge *m = data;
	struct sync_info *i = data;
	struct sync_fence f;

	switch (cmd) {
	case SYNC_MERGE:
		if (m->flags != 0 || m->pad != 0)
			return (EINVAL);
		if (!xdrm_is_sync_file(m->fd2))
			return (ENOENT);
		return (xdrm_sync_file_create(&m->fence));
	case SYNC_FILE_INFO:
		if (i->flags != 0 || i->pad != 0)
			return (EINVAL);
		i->status = 1;
		strlcpy(i->name, "xdrm", sizeof(i->name));
		if (i->num_fences == 0) {
			i->num_fences = 1;
			return (0);
		}
		i->num_fences = 1;
		memset(&f, 0, sizeof(f));
		strlcpy(f.obj_name, "done", sizeof(f.obj_name));
		strlcpy(f.driver_name, "xdrm", sizeof(f.driver_name));
		f.status = 1;
		f.timestamp_ns = s->done_ns;
		return (xdrm_copyout(&f, i->fences, sizeof(f)));
	default:
		return (ENOTTY);
	}
}

static const struct xdrm_fd_type sync_file_type = {
	.ref = sync_file_ref,
	.ioctl = sync_file_ioctl,
	.close = xdrm_free,
};

int
xdrm_sync_file_create(int32_t *fd)
{
	struct sync_file *s = xdrm_zalloc(sizeof(*s));
	int error;

	if (s == NULL)
		return (ENOMEM);
	s->done_ns = xdrm_now_ns();
	error = xdrm_fd_create(&sync_file_type, s, true, true, fd);
	if (error != 0)
		xdrm_free(s);
	return (error);
}

bool
xdrm_is_sync_file(int32_t fd)
{

	return (xdrm_fd_get(fd, &sync_file_type, NULL) != NULL);
}

/* ── Sync objects ────────────────────────────────────────────────────── */

#define MAX_COMING	16

struct xdrm_syncobj {
	struct xdrm_device *dev;
	int refs;
	bool has;		/* a fence */
	uint64_t point;		/* a timeline's latest done; 0 for none */
	/* What is yet to happen, both in order. (One of point 0: it is no
	 * timeline.) */
	unsigned n;
	struct {
		uint64_t point, batch;
	} coming[MAX_COMING];
};

struct xdrm_syncobj *
xdrm_syncobj_lookup(struct xdrm_file *f, uint32_t handle)
{
	struct xdrm_syncobj *s;

	if (handle == 0 || handle > f->nsyncobjs)
		return (NULL);
	s = f->syncobjs[handle - 1];
	if (s != NULL)
		s->refs++;
	return (s);
}

void
xdrm_syncobj_put(struct xdrm_syncobj *s)
{

	if (s != NULL && --s->refs == 0)
		xdrm_free(s);
}

static void
drop_first(struct xdrm_syncobj *s)
{

	s->n--;
	memmove(&s->coming[0], &s->coming[1], s->n * sizeof(s->coming[0]));
}

/* Note what has happened meanwhile. */
static void
update(struct xdrm_syncobj *s)
{

	while (s->n > 0 && s->coming[0].batch <= s->dev->gpu_done) {
		s->point = s->coming[0].point;
		drop_first(s);
	}
}

static uint64_t
last_point(const struct xdrm_syncobj *s)
{

	return (s->n > 0 ? s->coming[s->n - 1].point : s->point);
}

bool
xdrm_syncobj_coming(struct xdrm_syncobj *s, uint64_t point)
{

	return (s->has && last_point(s) >= point);
}

/* The batch that point waits for, if it is coming; 0: none any more. */
static uint64_t
batch_of(struct xdrm_syncobj *s, uint64_t point)
{
	unsigned i;

	update(s);
	if (s->n == 0 || (point != 0 && s->point >= point))
		return (0);
	for (i = 0; i < s->n - 1; i++)
		if (point != 0 && s->coming[i].point >= point)
			break;
	return (s->coming[i].batch);
}

bool
xdrm_syncobj_done(struct xdrm_syncobj *s, uint64_t point)
{

	return (xdrm_syncobj_coming(s, point) && batch_of(s, point) == 0);
}

void
xdrm_syncobj_signal(struct xdrm_syncobj *s, uint64_t point, uint64_t batch)
{

	if (batch <= s->dev->gpu_done)
		batch = 0;
	update(s);
	if (point == 0)		/* instead of what there was */
		s->n = 0;
	if (s->n > 0) {
		/* Never back; and not before what comes before. */
		if (point < last_point(s))
			point = last_point(s);
		if (batch < s->coming[s->n - 1].batch)
			batch = s->coming[s->n - 1].batch;
	} else if (point != 0 && point < s->point)
		point = s->point;
	s->has = true;
	if (batch == 0 || point == 0)
		s->point = point;
	if (batch != 0) {
		/* Full: the first one's waiters wait for the second. */
		if (s->n == MAX_COMING)
			drop_first(s);
		s->coming[s->n].point = point;
		s->coming[s->n++].batch = batch;
	}
	xdrm_wakeup(&s->dev->syncobjs);
}

int
xdrm_gpu_wait(struct xdrm_device *dev, uint64_t batch, uint64_t deadline_ns,
    bool interruptible)
{
	int error;

	while (dev->gpu_done < batch) {
		if (deadline_ns != 0 && deadline_ns <= xdrm_now_ns())
			return (ETIMEDOUT);
		error = xdrm_sleep(&dev->syncobjs, dev->lock, deadline_ns,
		    interruptible);
		if (error == EWOULDBLOCK && deadline_ns != 0)
			error = 0;	/* look once more */
		if (error != 0)
			return (error);
	}
	return (0);
}

static int
handle_new(struct xdrm_file *f, struct xdrm_syncobj *s, uint32_t *handle)
{
	struct xdrm_syncobj **n;
	uint32_t i, ncap;

	for (i = 0; i < f->nsyncobjs && f->syncobjs[i] != NULL; i++)
		;
	if (i == f->nsyncobjs) {
		ncap = i != 0 ? i * 2 : 16;
		n = ncap > MAX_SYNCOBJS ? NULL : xdrm_zalloc(ncap * sizeof(*n));
		if (n == NULL)
			return (ENOMEM);
		if (i != 0)
			memcpy(n, f->syncobjs, i * sizeof(*n));
		xdrm_free(f->syncobjs);
		f->syncobjs = n;
		f->nsyncobjs = ncap;
	}
	s->refs++;
	f->syncobjs[i] = s;
	*handle = i + 1;
	return (0);
}

void
xdrm_syncobj_file_release(struct xdrm_file *f)
{
	uint32_t i;

	for (i = 0; i < f->nsyncobjs; i++)
		xdrm_syncobj_put(f->syncobjs[i]);
	xdrm_free(f->syncobjs);
	f->syncobjs = NULL;
	f->nsyncobjs = 0;
}

/* One as a file, for another process. */
static void *
syncobj_ref(void *obj, void *dev)
{
	struct xdrm_syncobj *s = obj;

	if (s->dev != dev)
		return (NULL);
	xdrm_lock_lock(s->dev->lock);
	s->refs++;
	xdrm_lock_unlock(s->dev->lock);
	return (s);
}

static void
syncobj_close(void *obj)
{
	struct xdrm_syncobj *s = obj;
	struct xdrm_device *dev = s->dev;

	xdrm_lock_lock(dev->lock);
	xdrm_syncobj_put(s);
	dev->nexports--;
	xdrm_lock_unlock(dev->lock);
}

static const struct xdrm_fd_type syncobj_type = {
	.ref = syncobj_ref,
	.close = syncobj_close,
};

int
xdrm_ioctl_syncobj_create(struct xdrm_file *f, void *data)
{
	struct drm_syncobj_create *r = data;
	struct xdrm_syncobj *s;
	int error;

	if ((r->flags & ~DRM_SYNCOBJ_CREATE_SIGNALED) != 0)
		return (EINVAL);
	s = xdrm_zalloc(sizeof(*s));
	if (s == NULL)
		return (ENOMEM);
	s->dev = f->dev;
	s->refs = 1;
	s->has = (r->flags & DRM_SYNCOBJ_CREATE_SIGNALED) != 0;
	error = handle_new(f, s, &r->handle);
	xdrm_syncobj_put(s);
	return (error);
}

int
xdrm_ioctl_syncobj_destroy(struct xdrm_file *f, void *data)
{
	struct drm_syncobj_destroy *r = data;
	struct xdrm_syncobj *s;

	if (r->pad != 0)
		return (EINVAL);
	s = xdrm_syncobj_lookup(f, r->handle);
	if (s == NULL)
		return (EINVAL);
	f->syncobjs[r->handle - 1] = NULL;
	xdrm_syncobj_put(s);	/* the table's */
	xdrm_syncobj_put(s);
	return (0);
}

int
xdrm_ioctl_syncobj_to_fd(struct xdrm_file *f, void *data)
{
	struct drm_syncobj_handle *r = data;
	struct xdrm_syncobj *s;
	bool timeline = (r->flags & DRM_SYNCOBJ_HANDLE_TO_FD_FLAGS_TIMELINE) != 0;
	bool file = (r->flags & DRM_SYNCOBJ_HANDLE_TO_FD_FLAGS_EXPORT_SYNC_FILE) != 0;
	int error;

	if (r->pad != 0 || (r->flags &
	    ~(DRM_SYNCOBJ_HANDLE_TO_FD_FLAGS_EXPORT_SYNC_FILE |
	    DRM_SYNCOBJ_HANDLE_TO_FD_FLAGS_TIMELINE)) != 0 ||
	    (!(file && timeline) && r->point != 0))
		return (EINVAL);
	s = xdrm_syncobj_lookup(f, r->handle);
	if (s == NULL)
		return (ENOENT);
	if (file) {
		error = !xdrm_syncobj_coming(s, r->point) ? EINVAL :
		    xdrm_gpu_wait(f->dev, batch_of(s, r->point), 0, true);
		if (error == 0)
			error = xdrm_sync_file_create(&r->fd);
		xdrm_syncobj_put(s);
		return (error);
	}
	s->dev->nexports++;
	error = xdrm_fd_create(&syncobj_type, s, true, true, &r->fd);
	if (error != 0) {
		s->dev->nexports--;
		xdrm_syncobj_put(s);
	}
	return (error);
}

int
xdrm_ioctl_syncobj_from_fd(struct xdrm_file *f, void *data)
{
	struct drm_syncobj_handle *r = data;
	struct xdrm_device *dev = f->dev;
	struct xdrm_syncobj *s;
	bool timeline = (r->flags & DRM_SYNCOBJ_FD_TO_HANDLE_FLAGS_TIMELINE) != 0;
	bool file = (r->flags & DRM_SYNCOBJ_FD_TO_HANDLE_FLAGS_IMPORT_SYNC_FILE) != 0;
	int error;

	if (r->pad != 0 || (r->flags &
	    ~(DRM_SYNCOBJ_FD_TO_HANDLE_FLAGS_IMPORT_SYNC_FILE |
	    DRM_SYNCOBJ_FD_TO_HANDLE_FLAGS_TIMELINE)) != 0 ||
	    (!(file && timeline) && r->point != 0))
		return (EINVAL);
	if (file) {
		s = xdrm_syncobj_lookup(f, r->handle);
		if (s == NULL)
			return (ENOENT);
		error = EINVAL;
		/* Letting go of the file may be its end, which locks. */
		xdrm_lock_unlock(dev->lock);
		if (xdrm_is_sync_file(r->fd))
			error = 0;
		xdrm_lock_lock(dev->lock);
		if (error == 0)
			xdrm_syncobj_signal(s, r->point, 0);
		xdrm_syncobj_put(s);
		return (error);
	}
	xdrm_lock_unlock(dev->lock);
	s = xdrm_fd_get(r->fd, &syncobj_type, dev);
	xdrm_lock_lock(dev->lock);
	if (s == NULL)
		return (EINVAL);
	error = handle_new(f, s, &r->handle);
	xdrm_syncobj_put(s);
	return (error);
}

/* The objects (a reference each) and points of a call's arrays. */
struct list {
	uint32_t n;
	uint32_t *handles;
	struct xdrm_syncobj **s;
	uint64_t *points;
};

static void
list_free(struct list *l)
{
	uint32_t i;

	for (i = 0; l->s != NULL && i < l->n; i++)
		xdrm_syncobj_put(l->s[i]);
	xdrm_free(l->s);
	xdrm_free(l->handles);
	xdrm_free(l->points);
}

static int
list_get(struct xdrm_file *f, struct list *l, uint32_t n, uint64_t handles,
    uint64_t points)
{
	uint32_t i;
	int error;

	memset(l, 0, sizeof(*l));
	if (n == 0 || n > MAX_SYNCOBJS)
		return (EINVAL);
	l->n = n;
	l->handles = xdrm_zalloc(n * sizeof(*l->handles));
	l->s = xdrm_zalloc(n * sizeof(*l->s));
	l->points = xdrm_zalloc(n * sizeof(*l->points));
	error = l->handles == NULL || l->s == NULL || l->points == NULL ?
	    ENOMEM : xdrm_copyin(handles, l->handles, n * sizeof(*l->handles));
	if (error == 0 && points != 0)
		error = xdrm_copyin(points, l->points, n * sizeof(*l->points));
	for (i = 0; error == 0 && i < n; i++) {
		l->s[i] = xdrm_syncobj_lookup(f, l->handles[i]);
		if (l->s[i] == NULL)
			error = ENOENT;
	}
	if (error != 0)
		list_free(l);
	return (error);
}

/* until: monotonic ns, 0 or less to only look. */
static int
list_wait(struct xdrm_device *dev, struct list *l, int64_t until, bool all,
    bool submit, bool coming, uint32_t *first)
{
	uint32_t i, n;
	int error = 0;

	for (;;) {
		for (i = n = 0; i < l->n; i++) {
			bool there = xdrm_syncobj_coming(l->s[i], l->points[i]);

			if (coming ? there : xdrm_syncobj_done(l->s[i],
			    l->points[i])) {
				if (n++ == 0)
					*first = i;
			} else if (!submit && !there)
				return (EINVAL);
		}
		if (n == l->n || (n > 0 && !all))
			return (0);
		if (until <= 0 || (uint64_t)until <= xdrm_now_ns())
			return (ETIMEDOUT);
		if (error != 0 && error != EWOULDBLOCK)
			return (error);
		/* (Far off is never: the clock's type has an end.) */
		error = xdrm_sleep(&dev->syncobjs, dev->lock,
		    until >= 1ll << 60 ? 0 : (uint64_t)until, true);
	}
}

static int
do_wait(struct xdrm_file *f, struct drm_syncobj_timeline_wait *r,
    uint32_t flags)
{
	struct list l;
	int error;

	if (r->pad != 0 || (r->flags & ~flags) != 0)
		return (EINVAL);
	if (r->count_handles == 0)
		return (0);
	error = list_get(f, &l, r->count_handles, r->handles, r->points);
	if (error != 0)
		return (error);
	error = list_wait(f->dev, &l, r->timeout_nsec,
	    (r->flags & DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL) != 0,
	    (r->flags & (DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT |
	    DRM_SYNCOBJ_WAIT_FLAGS_WAIT_AVAILABLE)) != 0,
	    (r->flags & DRM_SYNCOBJ_WAIT_FLAGS_WAIT_AVAILABLE) != 0, &r->first_signaled);
	list_free(&l);
	return (error);
}

#define WAIT_FLAGS	(DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL | \
	DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT | \
	DRM_SYNCOBJ_WAIT_FLAGS_WAIT_DEADLINE)

int
xdrm_ioctl_syncobj_wait(struct xdrm_file *f, void *data)
{
	struct drm_syncobj_wait *r = data;
	struct drm_syncobj_timeline_wait t;
	int error;

	memset(&t, 0, sizeof(t));
	t.handles = r->handles;
	t.timeout_nsec = r->timeout_nsec;
	t.count_handles = r->count_handles;
	t.flags = r->flags;
	t.pad = r->pad;
	t.first_signaled = r->first_signaled;
	error = do_wait(f, &t, WAIT_FLAGS);
	r->first_signaled = t.first_signaled;
	return (error);
}

int
xdrm_ioctl_syncobj_timeline_wait(struct xdrm_file *f, void *data)
{

	return (do_wait(f, data, WAIT_FLAGS |
	    DRM_SYNCOBJ_WAIT_FLAGS_WAIT_AVAILABLE));
}

int
xdrm_ioctl_syncobj_reset(struct xdrm_file *f, void *data)
{
	struct drm_syncobj_array *r = data;
	struct list l;
	uint32_t i;
	int error;

	if (r->pad != 0)
		return (EINVAL);
	error = list_get(f, &l, r->count_handles, r->handles, 0);
	if (error != 0)
		return (error);
	for (i = 0; i < l.n; i++) {
		l.s[i]->has = false;
		l.s[i]->point = 0;
		l.s[i]->n = 0;
	}
	list_free(&l);
	return (0);
}

static int
signal_all(struct xdrm_file *f, uint32_t n, uint64_t handles, uint64_t points)
{
	struct list l;
	uint32_t i;
	int error;

	error = list_get(f, &l, n, handles, points);
	if (error != 0)
		return (error);
	for (i = 0; i < l.n; i++)
		xdrm_syncobj_signal(l.s[i], l.points[i], 0);
	list_free(&l);
	return (0);
}

int
xdrm_ioctl_syncobj_signal(struct xdrm_file *f, void *data)
{
	struct drm_syncobj_array *r = data;

	return (r->pad != 0 ? EINVAL :
	    signal_all(f, r->count_handles, r->handles, 0));
}

int
xdrm_ioctl_syncobj_timeline_signal(struct xdrm_file *f, void *data)
{
	struct drm_syncobj_timeline_array *r = data;

	return (r->flags != 0 ? EINVAL :
	    signal_all(f, r->count_handles, r->handles, r->points));
}

int
xdrm_ioctl_syncobj_query(struct xdrm_file *f, void *data)
{
	struct drm_syncobj_timeline_array *r = data;
	struct list l;
	uint32_t i;
	int error;

	if ((r->flags & ~DRM_SYNCOBJ_QUERY_FLAGS_LAST_SUBMITTED) != 0)
		return (EINVAL);
	error = list_get(f, &l, r->count_handles, r->handles, 0);
	if (error != 0)
		return (error);
	for (i = 0; i < l.n; i++) {
		update(l.s[i]);
		l.points[i] = r->flags != 0 ? last_point(l.s[i]) :
		    l.s[i]->point;
	}
	error = xdrm_copyout(l.points, r->points, l.n * sizeof(*l.points));
	list_free(&l);
	return (error);
}

int
xdrm_ioctl_syncobj_transfer(struct xdrm_file *f, void *data)
{
	struct drm_syncobj_transfer *r = data;
	struct xdrm_syncobj *src, *dst;
	struct list l;
	uint32_t first;
	int error;

	if (r->pad != 0 ||
	    (r->flags & ~DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT) != 0)
		return (EINVAL);
	src = xdrm_syncobj_lookup(f, r->src_handle);
	dst = xdrm_syncobj_lookup(f, r->dst_handle);
	error = src == NULL || dst == NULL ? ENOENT : 0;
	if (error == 0) {
		l.n = 1;
		l.s = &src;
		l.points = &r->src_point;
		error = list_wait(f->dev, &l,
		    (int64_t)(xdrm_now_ns() + 5000000000ull), true, r->flags != 0,
		    true, &first);
	}
	if (error == 0)
		xdrm_syncobj_signal(dst, r->dst_point,
		    batch_of(src, r->src_point));
	xdrm_syncobj_put(src);
	xdrm_syncobj_put(dst);
	return (error);
}

/* ── Buffers as files ────────────────────────────────────────────────── */

static void *
buf_ref(void *obj, void *dev)
{
	struct xdrm_gem *g = obj;

	if (g->dev != dev)
		return (NULL);	/* another device's */
	xdrm_lock_lock(g->dev->lock);
	xdrm_gem_get(g);
	xdrm_lock_unlock(g->dev->lock);
	return (g);
}

static void
buf_close(void *obj)
{
	struct xdrm_gem *g = obj;
	struct xdrm_device *dev = g->dev;

	xdrm_lock_lock(dev->lock);
	xdrm_gem_put(g);
	dev->nexports--;
	xdrm_lock_unlock(dev->lock);
}

static int
buf_idle(struct xdrm_gem *g)
{
	int error;

	xdrm_lock_lock(g->dev->lock);
	error = xdrm_gpu_wait(g->dev, g->last_batch, 0, true);
	xdrm_lock_unlock(g->dev->lock);
	return (error);
}

static int
buf_ioctl(void *obj, unsigned long cmd, void *data)
{
	struct dma_buf_sync_file *r = data;
	uint64_t flags;
	int error;

	switch (cmd) {
	case DMA_BUF_SYNC:	/* (the CPU and the GPU share their caches) */
		memcpy(&flags, data, sizeof(flags));
		if ((flags & ~(uint64_t)(DMA_BUF_READ | DMA_BUF_WRITE |
		    DMA_BUF_END)) != 0 ||
		    (flags & (DMA_BUF_READ | DMA_BUF_WRITE)) == 0)
			return (EINVAL);
		return (flags & DMA_BUF_END ? 0 : buf_idle(obj));
	case DMA_BUF_SET_NAME_A:
	case DMA_BUF_SET_NAME_B:
		return (0);
	case DMA_BUF_EXPORT_SYNC:
	case DMA_BUF_IMPORT_SYNC:
		if ((r->flags & ~(uint32_t)(DMA_BUF_READ | DMA_BUF_WRITE)) != 0 ||
		    r->flags == 0)
			return (EINVAL);
		if (cmd == DMA_BUF_EXPORT_SYNC) {
			error = buf_idle(obj);
			return (error != 0 ? error :
			    xdrm_sync_file_create(&r->fd));
		}
		return (xdrm_is_sync_file(r->fd) ? 0 : EINVAL);
	default:
		return (ENOTTY);
	}
}

static void
buf_info(void *obj, uint64_t *size, uint64_t *id)
{
	struct xdrm_gem *g = obj;

	*size = g->size;
	*id = g->id;
}

static struct xdrm_mem *
buf_mem(void *obj)
{

	return (xdrm_gem_mem(obj));
}

static const struct xdrm_fd_type buf_type = {
	.ref = buf_ref,
	.ioctl = buf_ioctl,
	.close = buf_close,
	.info = buf_info,
	.mem = buf_mem,
};

int
xdrm_ioctl_prime_to_fd(struct xdrm_file *f, void *data)
{
	struct drm_prime_handle *r = data;
	struct xdrm_gem *g;
	int error;

	if ((r->flags & ~(uint32_t)(DRM_CLOEXEC | DRM_RDWR)) != 0)
		return (EINVAL);
	g = xdrm_gem_lookup(f, r->handle);
	if (g == NULL)
		return (ENOENT);
	if (!xdrm_gem_home(g)) {
		xdrm_gem_put(g);
		return (EIO);
	}
	f->dev->nexports++;
	error = xdrm_fd_create(&buf_type, g, (r->flags & DRM_RDWR) != 0,
	    (r->flags & DRM_CLOEXEC) != 0, &r->fd);
	if (error != 0) {
		f->dev->nexports--;
		xdrm_gem_put(g);
	}
	return (error);
}

int
xdrm_ioctl_prime_from_fd(struct xdrm_file *f, void *data)
{
	struct drm_prime_handle *r = data;
	struct xdrm_device *dev = f->dev;
	struct xdrm_gem *g;
	uint32_t i;
	int error = 0;

	/* Letting go of the file may be its end, which locks. */
	xdrm_lock_unlock(dev->lock);
	g = xdrm_fd_get(r->fd, &buf_type, dev);
	xdrm_lock_lock(dev->lock);
	if (g == NULL)
		return (EINVAL);
	/* A buffer has one handle in a file, however it got there. */
	for (i = 0; i < f->nhandles && f->handles[i] != g; i++)
		;
	if (i < f->nhandles)
		r->handle = i + 1;
	else
		error = xdrm_gem_handle_create(f, g, &r->handle);
	xdrm_gem_put(g);
	return (error);
}
