/*
 * xdrm_intel — the GPU, for userland: the i915 driver's ioctls.
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The FreeBSD-X Project
 *
 * What Mesa's drivers for Gen9 use of that interface. Userland picks the
 * addresses of its buffers itself ("softpin"); each context has an address
 * space of its own.
 *
 * EXECBUFFER2 queues its batch. All files' go into one queue, and a thread
 * runs them one after the other: so one that uses what another drew comes
 * after it, if it was asked for after it. Batches are numbered as they come
 * (dev->gpu_queued); what has to wait for one waits for its number
 * (dev->gpu_done).
 *
 * Locks: gpu->lock, for all in here, then dev->lock, for the queue. The
 * ioctls come with the latter: enter() makes it both. The thread takes only
 * dev->lock, and no lock to run one: so it can be waited for with both.
 */
#include "xi_gem.h"

#include <sys/tree.h>
#include <drm/i915_drm.h>

#define MAX_CONTEXTS	64	/* per file */
#define MAX_FENCES	4096	/* per batch */
#define MAX_OBJECTS	16384	/* per batch */
#define MAX_QUEUED	4	/* per file */
#define BATCH_MS	5000
#define RENDER_CLOCK	12000000	/* Hz */
#define REG_TIMESTAMP	0x2358

struct gpu {
	struct xdrm_device *dev;
	struct xi_gt *gt;
	struct xdrm_lock *lock;
	unsigned chip, rev;
	uint64_t serial;	/* of the batch */
	LIST_HEAD(, client) clients;
	TAILQ_HEAD(, binding) going;
	struct xdrm_worker *worker;
	STAILQ_HEAD(, job) jobs;	/* dev->lock */
	bool running;		/* one of them, now; dev->lock */
	bool suspending;	/* waits for them to be run; dev->lock */
};

struct job {
	STAILQ_ENTRY(job) link;
	struct context *c;
	uint64_t start, batch;
};

/* A buffer at an address. Holds a reference to it. */
struct binding {
	RB_ENTRY(binding) link;
	uint64_t va, size;
	struct xdrm_gem *gem;
	uint64_t used;		/* by this batch */
	/* No longer wanted, on gpu->going. The GPU may still be using it: when
	 * batch `until` is done, what is there is unmapped, and after the
	 * ones that may have looked before that, it can be let go of. */
	TAILQ_ENTRY(binding) going;
	struct context *c;
	bool gone, unmapped;
	uint64_t until;
};

RB_HEAD(bindings, binding);

struct context {
	LIST_ENTRY(context) link;
	uint32_t id;
	struct xi_vm *vm;
	struct xi_ctx *ctx;
	struct bindings bound;
	uint64_t last;		/* batch of it */
	bool hung, unrecoverable;	/* hung: dev->lock */
	int64_t priority;
};

struct client {
	LIST_ENTRY(client) link;
	LIST_HEAD(, context) contexts;
	unsigned ncontexts;
	uint32_t next_id;
	uint64_t recent[MAX_QUEUED];	/* batches; dev->lock */
	unsigned oldest;
};

static int
cmp_binding(const struct binding *a, const struct binding *b)
{

	return (a->va < b->va ? -1 : a->va > b->va);
}

RB_GENERATE_STATIC(bindings, binding, link, cmp_binding)

static struct gpu *
gpu_of(struct xdrm_file *f)
{

	return (xdrm_file_device(f)->gpu_priv);
}

static struct gpu *
enter(struct xdrm_file *f)
{
	struct xdrm_device *dev = xdrm_file_device(f);
	struct gpu *gpu = gpu_of(f);

	xdrm_lock_unlock(dev->lock);
	xdrm_lock_lock(gpu->lock);
	xdrm_lock_lock(dev->lock);
	return (gpu);
}

static void
leave(struct gpu *gpu)
{

	xdrm_lock_unlock(gpu->lock);
}

/* ── Contexts ────────────────────────────────────────────────────────── */

static void
unbind(struct gpu *gpu, struct context *c, struct binding *b)
{

	if (b->gone)
		return;
	b->gone = true;
	b->c = c;
	b->until = c->last;
	TAILQ_INSERT_TAIL(&gpu->going, b, going);
}

/* Let go of what the GPU is done with. */
static void
reap(struct gpu *gpu, struct xdrm_device *dev)
{
	struct binding *b, *next;

	TAILQ_FOREACH_SAFE(b, &gpu->going, going, next) {
		if (b->until > dev->gpu_done)
			continue;
		if (!b->unmapped) {
			RB_REMOVE(bindings, &b->c->bound, b);
			xi_vm_unmap(b->c->vm, b->va, b->size / 4096);
			b->unmapped = true;
			b->until = b->c->last;
			if (b->until > dev->gpu_done)
				continue;
		}
		TAILQ_REMOVE(&gpu->going, b, going);
		/* An engine that cannot be stopped may use it, forever. */
		if (!xi_gt_lost(gpu->gt))
			xdrm_gem_put(b->gem);
		xdrm_free(b);
	}
}

static void
context_free(struct gpu *gpu, struct context *c)
{
	struct binding *b;

	/* (Nobody can find it any more.) */
	(void)xdrm_gpu_wait(gpu->dev, c->last, 0, false);
	xi_ctx_destroy(c->ctx);
	RB_FOREACH(b, bindings, &c->bound)
		unbind(gpu, c, b);
	reap(gpu, gpu->dev);
	xi_vm_destroy(c->vm);
	xdrm_free(c);
}

static struct client *
client_of(struct xdrm_file *f)
{
	void **priv = xdrm_file_gpu_priv(f);
	struct client *cl = *priv;

	if (cl == NULL) {
		cl = xdrm_zalloc(sizeof(*cl));
		if (cl == NULL)
			return (NULL);
		LIST_INIT(&cl->contexts);
		cl->next_id = 1;
		LIST_INSERT_HEAD(&gpu_of(f)->clients, cl, link);
		*priv = cl;
	}
	return (cl);
}

static int
context_new(struct gpu *gpu, struct client *cl, uint32_t id,
    struct context **out)
{
	struct context *c;

	if (cl->ncontexts >= MAX_CONTEXTS)
		return (ENOSPC);
	c = xdrm_zalloc(sizeof(*c));
	if (c == NULL)
		return (ENOMEM);
	RB_INIT(&c->bound);
	c->vm = xi_vm_create(gpu->gt);
	if (c->vm != NULL)
		c->ctx = xi_ctx_create(gpu->gt, c->vm);
	if (c->ctx == NULL) {
		context_free(gpu, c);
		return (ENOMEM);
	}
	c->id = id;
	LIST_INSERT_HEAD(&cl->contexts, c, link);
	cl->ncontexts++;
	*out = c;
	return (0);
}

/* Context 0 is every file's, made when it is first used. */
static int
context_find(struct gpu *gpu, struct xdrm_file *f, uint32_t id,
    struct context **out)
{
	struct client *cl = client_of(f);
	struct context *c;

	if (cl == NULL)
		return (ENOMEM);
	LIST_FOREACH(c, &cl->contexts, link)
		if (c->id == id) {
			*out = c;
			return (0);
		}
	return (id == 0 ? context_new(gpu, cl, 0, out) : ENOENT);
}

static void
gem_file_close(struct xdrm_file *f)
{
	void **priv = xdrm_file_gpu_priv(f);
	struct client *cl = *priv;
	struct context *c;
	struct gpu *gpu;

	if (cl == NULL)
		return;
	gpu = enter(f);
	while ((c = LIST_FIRST(&cl->contexts)) != NULL) {
		LIST_REMOVE(c, link);
		context_free(gpu, c);
	}
	*priv = NULL;
	LIST_REMOVE(cl, link);
	xdrm_free(cl);
	leave(gpu);
}

/* From all of its addresses. */
static void
unbind_everywhere(struct gpu *gpu, struct client *cl, struct xdrm_gem *g)
{
	struct binding *b;
	struct context *c;

	LIST_FOREACH(c, &cl->contexts, link)
		RB_FOREACH(b, bindings, &c->bound)
			if (b->gem == g)
				unbind(gpu, c, b);
}

static void
gem_handle_close(struct xdrm_file *f, struct xdrm_gem *g)
{
	struct client *cl = *xdrm_file_gpu_priv(f);
	struct gpu *gpu;

	if (cl == NULL)
		return;
	gpu = enter(f);
	unbind_everywhere(gpu, cl, g);
	reap(gpu, gpu->dev);
	leave(gpu);
}

/*
 * The display reads memory, not the cache that the GPU shares with the CPU:
 * the GPU is not to use it for this buffer any more. (Mesa has its batches
 * leave that to the page tables, for a buffer it passes on.) Batches name
 * their buffers, so unbound is enough: the next one binds it as it now is.
 *
 * What the CPU writes to it may be late on the screen; what it reads is
 * right. WC would be no good: the mappings there are would stay cached.
 */
static void
gem_scanout(struct xdrm_file *f, struct xdrm_gem *g)
{
	struct client *cl;
	struct gpu *gpu;

	gpu = enter(f);
	if (!g->scanout) {
		g->scanout = true;
		/* (Nobody can queue one now.) */
		(void)xdrm_gpu_wait(gpu->dev, g->last_batch, 0, false);
		LIST_FOREACH(cl, &gpu->clients, link)
			unbind_everywhere(gpu, cl, g);
		reap(gpu, gpu->dev);
		xdrm_mem_flush(xdrm_gem_mem(g));
	}
	leave(gpu);
}

static void
gem_destroy(struct xdrm_device *dev)
{
	struct gpu *gpu = dev->gpu_priv;

	xdrm_worker_destroy(gpu->worker);
	xi_gt_destroy(gpu->gt);
	xdrm_lock_destroy(gpu->lock);
	xdrm_free(gpu);
	dev->gpu = NULL;
	dev->gpu_priv = NULL;
}

/* A context's setting. 0 for one we can do without, too. */
static int
set_param(struct context *c, const struct drm_i915_gem_context_param *p)
{

	if (p->size != 0)
		return (EINVAL);
	switch (p->param) {
	case I915_CONTEXT_PARAM_RECOVERABLE:
		c->unrecoverable = p->value == 0;
		return (0);
	case I915_CONTEXT_PARAM_BANNABLE:
		return (p->value != 0 || xdrm_caller_privileged() ? 0 : EPERM);
	case I915_CONTEXT_PARAM_PERSISTENCE:
		return (0);
	case I915_CONTEXT_PARAM_PROTECTED_CONTENT:
		return (p->value != 0 ? ENODEV : 0);
	case I915_CONTEXT_PARAM_PRIORITY:
		if ((int64_t)p->value > I915_CONTEXT_MAX_USER_PRIORITY ||
		    (int64_t)p->value < I915_CONTEXT_MIN_USER_PRIORITY)
			return (EINVAL);
		if ((int64_t)p->value > I915_CONTEXT_DEFAULT_PRIORITY &&
		    !xdrm_caller_privileged())
			return (EPERM);
		c->priority = (int64_t)p->value;	/* (noted) */
		return (0);
	default:
		return (EINVAL);
	}
}

static int
ioctl_context_create(struct xdrm_file *f, void *data)
{
	struct drm_i915_gem_context_create_ext *r = data;
	struct drm_i915_gem_context_create_ext_setparam ext;
	struct client *cl;
	struct context *c = NULL;
	struct gpu *gpu;
	uint64_t at = 0;
	unsigned n;
	int error;

	if ((r->flags & ~I915_CONTEXT_CREATE_FLAGS_USE_EXTENSIONS) != 0)
		return (EINVAL);
	if (r->flags & I915_CONTEXT_CREATE_FLAGS_USE_EXTENSIONS)
		at = r->extensions;
	gpu = enter(f);
	cl = client_of(f);
	error = cl == NULL ? ENOMEM : context_new(gpu, cl, cl->next_id, &c);
	for (n = 0; error == 0 && at != 0; n++) {
		error = n >= 32 ? E2BIG : xdrm_copyin(at, &ext.base,
		    sizeof(ext.base));
		if (error != 0)
			break;
		if (ext.base.name != I915_CONTEXT_CREATE_EXT_SETPARAM ||
		    ext.base.flags != 0)
			error = EINVAL;
		else
			error = xdrm_copyin(at, &ext, sizeof(ext));
		if (error == 0)
			error = set_param(c, &ext.param);
		at = ext.base.next_extension;
	}
	if (error != 0 && c != NULL) {
		LIST_REMOVE(c, link);
		cl->ncontexts--;
		context_free(gpu, c);
	} else if (error == 0) {
		r->ctx_id = c->id;
		cl->next_id++;
	}
	leave(gpu);
	return (error);
}

static int
ioctl_context_destroy(struct xdrm_file *f, void *data)
{
	struct drm_i915_gem_context_destroy *r = data;
	struct context *c;
	struct gpu *gpu;
	int error;

	if (r->pad != 0 || r->ctx_id == 0)
		return (r->pad != 0 ? EINVAL : ENOENT);
	gpu = enter(f);
	error = context_find(gpu, f, r->ctx_id, &c);
	if (error == 0) {
		LIST_REMOVE(c, link);
		client_of(f)->ncontexts--;
		context_free(gpu, c);
	}
	leave(gpu);
	return (error);
}

static int
ioctl_context_getparam(struct xdrm_file *f, void *data)
{
	struct drm_i915_gem_context_param *r = data;
	struct context *c;
	struct gpu *gpu;
	int error;

	gpu = enter(f);
	error = context_find(gpu, f, r->ctx_id, &c);
	if (error == 0) {
		r->size = 0;
		switch (r->param) {
		case I915_CONTEXT_PARAM_GTT_SIZE:
			r->value = 1ull << 48;
			break;
		case I915_CONTEXT_PARAM_RECOVERABLE:
			r->value = !c->unrecoverable;
			break;
		case I915_CONTEXT_PARAM_BANNABLE:
		case I915_CONTEXT_PARAM_PERSISTENCE:
			r->value = 1;
			break;
		case I915_CONTEXT_PARAM_PRIORITY:
			r->value = (uint64_t)c->priority;
			break;
		default:	/* VM too: none to share */
			error = EINVAL;
		}
	}
	leave(gpu);
	return (error);
}

static int
ioctl_context_setparam(struct xdrm_file *f, void *data)
{
	struct drm_i915_gem_context_param *r = data;
	struct context *c;
	struct gpu *gpu;
	int error;

	gpu = enter(f);
	error = context_find(gpu, f, r->ctx_id, &c);
	if (error == 0)
		error = set_param(c, r);
	leave(gpu);
	return (error);
}

static int
ioctl_reset_stats(struct xdrm_file *f, void *data)
{
	struct drm_i915_reset_stats *r = data;
	struct context *c;
	struct gpu *gpu;
	int error;

	if (r->flags != 0 || r->pad != 0)
		return (EINVAL);
	gpu = enter(f);
	error = context_find(gpu, f, r->ctx_id, &c);
	if (error == 0) {
		r->reset_count = xdrm_caller_privileged() ?
		    xi_gt_resets(gpu->gt) : 0;
		r->batch_active = c->hung;
		r->batch_pending = 0;
	}
	leave(gpu);
	return (error);
}

/* ── Batches ─────────────────────────────────────────────────────────── */

/* Addresses come sign-extended from 48 bits. */
static bool
address(uint64_t in, uint64_t *va)
{

	*va = in & ((1ull << 48) - 1);
	return ((uint64_t)((int64_t)(in << 16) >> 16) == in);
}

/* Some binding that has some of these addresses. */
static struct binding *
overlap(struct context *c, uint64_t va, uint64_t size)
{
	struct binding key, *b, *prev;

	key.va = va;
	b = RB_NFIND(bindings, &c->bound, &key);
	prev = b != NULL ? RB_PREV(bindings, &c->bound, b) :
	    RB_MAX(bindings, &c->bound);
	if (prev != NULL && prev->va + prev->size > va)
		return (prev);
	return (b != NULL && b->va < va + size ? b : NULL);
}

/* Put g at va, where it stays; what was there goes. */
static int
bind(struct gpu *gpu, struct context *c, struct xdrm_gem *g, uint64_t va)
{
	struct binding key, *b;
	int error;

	key.va = va;
	b = RB_FIND(bindings, &c->bound, &key);
	if (b != NULL && b->gem == g && !b->gone) {
		if (b->used == gpu->serial)
			return (EINVAL);	/* twice in the list */
		b->used = gpu->serial;
		return (0);
	}
	if (overlap(c, va, g->size) != NULL) {
		/* Batches before this one are to see what was there. */
		error = xdrm_gpu_wait(gpu->dev, c->last, 0, false);
		if (error != 0)
			return (error);
		reap(gpu, gpu->dev);
	}
	while ((b = overlap(c, va, g->size)) != NULL) {
		if (b->used == gpu->serial)
			return (EINVAL);	/* two at one place */
		unbind(gpu, c, b);
		reap(gpu, gpu->dev);
	}
	b = xdrm_zalloc(sizeof(*b));
	if (b == NULL)
		return (ENOMEM);
	error = xi_vm_map(c->vm, va, xdrm_gem_mem(g), 0, g->size / 4096,
	    !g->wc && !g->scanout);
	if (error != 0) {
		xdrm_free(b);
		return (error);
	}
	b->va = va;
	b->size = g->size;
	b->used = gpu->serial;
	b->gem = g;
	xdrm_gem_get(g);
	RB_INSERT(bindings, &c->bound, b);
	return (0);
}

#define EXEC_FLAGS	(I915_EXEC_RING_MASK | I915_EXEC_NO_RELOC | \
	I915_EXEC_HANDLE_LUT | I915_EXEC_BATCH_FIRST | \
	I915_EXEC_FENCE_ARRAY | I915_EXEC_USE_EXTENSIONS)
#define OBJECT_FLAGS	(EXEC_OBJECT_WRITE | EXEC_OBJECT_PINNED | \
	EXEC_OBJECT_SUPPORTS_48B_ADDRESS | EXEC_OBJECT_ASYNC | \
	EXEC_OBJECT_CAPTURE)

/* A batch's sync objects: what it waits for, what it signals. */
struct fences {
	uint32_t n;
	struct fence {
		struct xdrm_syncobj *s;
		uint64_t point;
		bool signal;
	} *f;
};

static void
fences_free(struct fences *fs)
{
	uint32_t i;

	for (i = 0; i < fs->n; i++)
		xdrm_syncobj_put(fs->f[i].s);
	xdrm_free(fs->f);
	memset(fs, 0, sizeof(*fs));
}

static int
fences_read(struct xdrm_file *f, struct fences *fs, uint64_t n, uint64_t at,
    uint64_t points)
{
	struct drm_i915_gem_exec_fence e;
	struct fence *to;
	uint64_t i;
	int error;

	if (fs->f != NULL || n > MAX_FENCES)
		return (EINVAL);
	if (n == 0)
		return (0);
	fs->f = xdrm_zalloc(n * sizeof(*fs->f));
	if (fs->f == NULL)
		return (ENOMEM);
	for (i = 0; i < n; i++) {
		to = &fs->f[i];
		error = xdrm_copyin(at + i * sizeof(e), &e, sizeof(e));
		if (error == 0 && points != 0)
			error = xdrm_copyin(points + i * sizeof(to->point),
			    &to->point, sizeof(to->point));
		if (error != 0)
			return (error);
		if ((e.flags & ~(uint32_t)(I915_EXEC_FENCE_WAIT |
		    I915_EXEC_FENCE_SIGNAL)) != 0 || e.flags == 0)
			return (EINVAL);
		to->s = xdrm_syncobj_lookup(f, e.handle);
		if (to->s == NULL)
			return (ENOENT);
		fs->n++;
		to->signal = (e.flags & I915_EXEC_FENCE_SIGNAL) != 0;
		/* Queued before, done before: nothing to do. But it has to be
		 * queued. */
		if ((e.flags & I915_EXEC_FENCE_WAIT) &&
		    !xdrm_syncobj_coming(to->s, to->point))
			return (EINVAL);
	}
	return (0);
}

static int
fences_get(struct xdrm_file *f, const struct drm_i915_gem_execbuffer2 *r,
    struct fences *fs)
{
	struct drm_i915_gem_execbuffer_ext_timeline_fences t;
	uint64_t at;
	unsigned n;
	int error;

	if (r->flags & I915_EXEC_FENCE_ARRAY)
		return (r->flags & I915_EXEC_USE_EXTENSIONS ? EINVAL :
		    fences_read(f, fs, r->num_cliprects, r->cliprects_ptr, 0));
	if (r->num_cliprects != 0)
		return (EINVAL);
	if (!(r->flags & I915_EXEC_USE_EXTENSIONS))
		return (r->cliprects_ptr != 0 ? EINVAL : 0);
	for (at = r->cliprects_ptr, n = 0; at != 0; n++) {
		if (n >= 8)
			return (E2BIG);
		error = xdrm_copyin(at, &t.base, sizeof(t.base));
		if (error != 0)
			return (error);
		if (t.base.name != DRM_I915_GEM_EXECBUFFER_EXT_TIMELINE_FENCES ||
		    t.base.flags != 0)
			return (EINVAL);
		error = xdrm_copyin(at, &t, sizeof(t));
		if (error != 0)
			return (error);
		if (t.values_ptr == 0 && t.fence_count != 0)
			return (EFAULT);
		error = fences_read(f, fs, t.fence_count, t.handles_ptr,
		    t.values_ptr);
		if (error != 0)
			return (error);
		at = t.base.next_extension;
	}
	return (0);
}

static void
fences_signal(const struct fences *fs, uint64_t batch)
{
	uint32_t i;

	for (i = 0; i < fs->n; i++)
		if (fs->f[i].signal)
			xdrm_syncobj_signal(fs->f[i].s, fs->f[i].point,
			    batch);
}

/* The thread. */
static void
run_jobs(void *arg)
{
	struct gpu *gpu = arg;
	struct xdrm_device *dev = gpu->dev;
	struct job *j;
	int error;

	xdrm_lock_lock(dev->lock);
	while ((j = STAILQ_FIRST(&gpu->jobs)) != NULL) {
		STAILQ_REMOVE_HEAD(&gpu->jobs, link);
		gpu->running = true;
		xdrm_lock_unlock(dev->lock);
		error = xi_ctx_run(j->c->ctx, j->start, BATCH_MS);
		xdrm_lock_lock(dev->lock);
		gpu->running = false;
		if (error != 0)
			j->c->hung = true;
		/* Hung or not: nobody is to wait forever. */
		dev->gpu_done = j->batch;
		xdrm_wakeup(&dev->syncobjs);
		xdrm_free(j);
	}
	if (gpu->suspending)
		xdrm_wakeup(&gpu->jobs);
	xdrm_lock_unlock(dev->lock);
}

static int
ioctl_execbuffer2(struct xdrm_file *f, void *data)
{
	struct drm_i915_gem_execbuffer2 *r = data;
	struct xdrm_device *dev = xdrm_file_device(f);
	struct drm_i915_gem_exec_object2 *obj;
	struct client *cl = *xdrm_file_gpu_priv(f);
	struct xdrm_gem **gems;
	struct context *c;
	struct job *job;
	struct gpu *gpu;
	uint64_t va, start = 0;
	uint32_t i, n = r->buffer_count, batch;
	struct fences fs;
	int error;

	if ((r->flags & ~(uint64_t)EXEC_FLAGS) != 0 ||
	    (r->flags & I915_EXEC_RING_MASK) > I915_EXEC_RENDER ||
	    r->DR1 != 0 || r->DR4 != 0 || n == 0 || n > MAX_OBJECTS ||
	    r->batch_start_offset % 8 != 0)
		return (EINVAL);
	/* Not too far ahead of the GPU. */
	if (cl != NULL) {
		error = xdrm_gpu_wait(dev, cl->recent[cl->oldest], 0, true);
		if (error != 0)
			return (error);
	}
	batch = r->flags & I915_EXEC_BATCH_FIRST ? 0 : n - 1;
	obj = xdrm_zalloc(n * sizeof(*obj));
	gems = xdrm_zalloc(n * sizeof(*gems));
	job = xdrm_zalloc(sizeof(*job));
	error = obj == NULL || gems == NULL || job == NULL ? ENOMEM :
	    xdrm_copyin(r->buffers_ptr, obj, n * sizeof(*obj));

	gpu = enter(f);
	gpu->serial++;
	reap(gpu, dev);
	memset(&fs, 0, sizeof(fs));
	if (error == 0)
		error = fences_get(f, r, &fs);
	if (error == 0)
		error = context_find(gpu, f, (uint32_t)r->rsvd1, &c);
	if (error == 0 && (c->hung || xi_gt_lost(gpu->gt)))
		error = EIO;
	for (i = 0; error == 0 && i < n; i++) {
		if (obj[i].relocation_count != 0 ||
		    (obj[i].flags & ~(uint64_t)OBJECT_FLAGS) != 0 ||
		    !(obj[i].flags & EXEC_OBJECT_PINNED) ||
		    obj[i].offset % 4096 != 0 ||
		    !address(obj[i].offset, &va) ||
		    (obj[i].alignment & (obj[i].alignment - 1)) != 0 ||
		    (obj[i].alignment != 0 && va % obj[i].alignment != 0)) {
			error = EINVAL;
			break;
		}
		gems[i] = xdrm_gem_lookup(f, obj[i].handle);
		if (gems[i] == NULL) {
			error = ENOENT;
			break;
		}
		if (!(obj[i].flags & EXEC_OBJECT_SUPPORTS_48B_ADDRESS) &&
		    va + gems[i]->size > 1ull << 32)
			error = EINVAL;
		else
			error = bind(gpu, c, gems[i], va);
		if (i == batch) {
			start = va + r->batch_start_offset;
			if (r->batch_start_offset >= gems[i]->size)
				error = EINVAL;
		}
	}
	if (error == 0) {
		job->c = c;
		job->start = start;
		job->batch = ++dev->gpu_queued;
		c->last = job->batch;
		cl = client_of(f);
		cl->recent[cl->oldest] = job->batch;
		cl->oldest = (cl->oldest + 1) % MAX_QUEUED;
		for (i = 0; i < n; i++)
			gems[i]->last_batch = job->batch;
		fences_signal(&fs, job->batch);
		STAILQ_INSERT_TAIL(&gpu->jobs, job, link);
		job = NULL;
		xdrm_worker_kick(gpu->worker);
	}
	for (i = 0; gems != NULL && i < n; i++)
		if (gems[i] != NULL)
			xdrm_gem_put(gems[i]);
	fences_free(&fs);
	leave(gpu);
	xdrm_free(job);
	xdrm_free(gems);
	xdrm_free(obj);
	return (error);
}

/* deadline: 0 for none, 1 not to wait at all. */
static int
wait_idle(struct xdrm_file *f, uint32_t handle, uint64_t deadline)
{
	struct xdrm_device *dev = xdrm_file_device(f);
	struct xdrm_gem *g = xdrm_gem_lookup(f, handle);
	int error;

	if (g == NULL)
		return (ENOENT);
	error = xdrm_gpu_wait(dev, g->last_batch, deadline, true);
	xdrm_gem_put(g);
	return (error);
}

static int
ioctl_wait(struct xdrm_file *f, void *data)
{
	struct drm_i915_gem_wait *r = data;
	uint64_t now = xdrm_now_ns(), end = 0;
	int error;

	if (r->flags != 0)
		return (EINVAL);
	if (r->timeout_ns == 0)
		end = 1;
	else if (r->timeout_ns > 0 && r->timeout_ns < 1ll << 60)
		end = now + (uint64_t)r->timeout_ns;
	error = wait_idle(f, r->bo_handle, end);
	if (error == 0 && end > 1) {
		now = xdrm_now_ns();
		r->timeout_ns = end > now ? (int64_t)(end - now) : 0;
	}
	return (error);
}

static int
ioctl_set_domain(struct xdrm_file *f, void *data)
{
	struct drm_i915_gem_set_domain *r = data;

	return (wait_idle(f, r->handle, 0));
}

static int
ioctl_busy(struct xdrm_file *f, void *data)
{
	struct drm_i915_gem_busy *r = data;
	struct xdrm_gem *g = xdrm_gem_lookup(f, r->handle);

	if (g == NULL)
		return (ENOENT);
	/* Written and read by the render engine, or neither. */
	r->busy = g->last_batch > xdrm_file_device(f)->gpu_done ? 0x10001 : 0;
	xdrm_gem_put(g);
	return (0);
}

/* ── Buffers ─────────────────────────────────────────────────────────── */

static int
ioctl_create(struct xdrm_file *f, void *data)
{
	struct drm_i915_gem_create *r = data;
	struct xdrm_device *dev = xdrm_file_device(f);
	struct gpu *gpu;
	uint64_t size = 0;
	int error;

	if (r->pad != 0)
		return (EINVAL);
	error = xdrm_gem_create(f, r->size, false, &r->handle, &size);
	if (error == ENOMEM) {
		/* There may be some that the GPU is about done with. */
		gpu = enter(f);
		error = TAILQ_EMPTY(&gpu->going) ? ENOMEM :
		    xdrm_gpu_wait(dev, dev->gpu_queued, 0, true);
		if (error == 0) {
			reap(gpu, dev);
			error = xdrm_gem_create(f, r->size, false, &r->handle,
			    &size);
		}
		leave(gpu);
	}
	r->size = size;
	return (error);
}

/*
 * A buffer is mapped the one way it is: the GPU shares the CPU's cache, so
 * nobody sees the difference but for speed.
 */
static int
ioctl_mmap_offset(struct xdrm_file *f, void *data)
{
	struct drm_i915_gem_mmap_offset *r = data;
	struct xdrm_gem *g;

	if (r->pad != 0 || r->extensions != 0 ||
	    (r->flags != I915_MMAP_OFFSET_WC &&
	    r->flags != I915_MMAP_OFFSET_WB && r->flags != I915_MMAP_OFFSET_UC))
		return (EINVAL);
	g = xdrm_gem_lookup(f, r->handle);
	if (g == NULL)
		return (ENOENT);
	r->offset = xdrm_gem_mmap_offset(g);
	xdrm_gem_put(g);
	return (0);
}

/* Only a note: how it is laid out, for who gets the buffer passed. */
static int
ioctl_set_tiling(struct xdrm_file *f, void *data)
{
	struct drm_i915_gem_set_tiling *r = data;
	struct xdrm_gem *g;

	if (r->tiling_mode > I915_TILING_Y)
		return (EINVAL);
	g = xdrm_gem_lookup(f, r->handle);
	if (g == NULL)
		return (ENOENT);
	g->tiling = r->tiling_mode;
	g->stride = r->tiling_mode == I915_TILING_NONE ? 0 : r->stride;
	r->stride = g->stride;
	r->swizzle_mode = I915_BIT_6_SWIZZLE_NONE;
	xdrm_gem_put(g);
	return (0);
}

static int
ioctl_get_tiling(struct xdrm_file *f, void *data)
{
	struct drm_i915_gem_get_tiling *r = data;
	struct xdrm_gem *g = xdrm_gem_lookup(f, r->handle);

	if (g == NULL)
		return (ENOENT);
	r->tiling_mode = g->tiling;
	r->swizzle_mode = r->phys_swizzle_mode = I915_BIT_6_SWIZZLE_NONE;
	xdrm_gem_put(g);
	return (0);
}

static int
ioctl_set_caching(struct xdrm_file *f, void *data)
{
	struct drm_i915_gem_caching *r = data;
	struct xdrm_gem *g = xdrm_gem_lookup(f, r->handle);
	bool wc;

	if (g == NULL)
		return (ENOENT);
	wc = g->wc || g->scanout;
	xdrm_gem_put(g);
	/* As it is, or not at all. */
	return ((r->caching == I915_CACHING_CACHED && !wc) ||
	    (r->caching != I915_CACHING_CACHED && wc) ? 0 : EINVAL);
}

static int
ioctl_get_caching(struct xdrm_file *f, void *data)
{
	struct drm_i915_gem_caching *r = data;
	struct xdrm_gem *g = xdrm_gem_lookup(f, r->handle);

	if (g == NULL)
		return (ENOENT);
	r->caching = g->wc || g->scanout ? I915_CACHING_NONE : I915_CACHING_CACHED;
	xdrm_gem_put(g);
	return (0);
}

/* "May be thrown away": it never is. */
static int
ioctl_madvise(struct xdrm_file *f, void *data)
{
	struct drm_i915_gem_madvise *r = data;
	struct xdrm_gem *g = xdrm_gem_lookup(f, r->handle);

	if (g == NULL)
		return (ENOENT);
	xdrm_gem_put(g);
	if (r->madv > I915_MADV_DONTNEED)
		return (EINVAL);
	r->retained = 1;
	return (0);
}

static int
ioctl_get_aperture(struct xdrm_file *f, void *data)
{
	struct drm_i915_gem_get_aperture *r = data;
	struct xdrm_device *dev = xdrm_file_device(f);

	r->aper_size = dev->gem_limit != 0 ? dev->gem_limit : 1ull << 30;
	r->aper_available_size = dev->gem_bytes < r->aper_size ?
	    r->aper_size - dev->gem_bytes : 0;
	return (0);
}

/* ENODEV, not EINVAL: that is how Mesa tells "none" from "not like this". */
static int
ioctl_userptr(struct xdrm_file *f, void *data)
{

	(void)f;
	(void)data;
	return (ENODEV);
}

/* ── The rest ────────────────────────────────────────────────────────── */

static int
ioctl_getparam(struct xdrm_file *f, void *data)
{
	struct drm_i915_getparam *r = data;
	struct gpu *gpu = gpu_of(f);
	uint32_t slices, subslices, i, n = 0;
	unsigned eus;
	int val;

	xi_gt_info(gpu->gt, &slices, &subslices, &eus);
	switch (r->param) {
	case I915_PARAM_CHIPSET_ID:
		val = (int)gpu->chip;
		break;
	case I915_PARAM_REVISION:
		val = (int)gpu->rev;
		break;
	case I915_PARAM_HAS_GEM:
	case I915_PARAM_HAS_EXECBUF2:
	case I915_PARAM_HAS_RELAXED_FENCING:
	case I915_PARAM_HAS_COHERENT_RINGS:
	case I915_PARAM_HAS_RELAXED_DELTA:
	case I915_PARAM_HAS_LLC:
	case I915_PARAM_HAS_WAIT_TIMEOUT:
	case I915_PARAM_HAS_EXEC_NO_RELOC:
	case I915_PARAM_HAS_EXEC_HANDLE_LUT:
	case I915_PARAM_HAS_EXEC_SOFTPIN:
	case I915_PARAM_HAS_EXEC_ASYNC:
	case I915_PARAM_HAS_EXEC_CAPTURE:
	case I915_PARAM_HAS_EXEC_BATCH_FIRST:
	case I915_PARAM_HAS_EXEC_FENCE_ARRAY:
	case I915_PARAM_HAS_EXEC_TIMELINE_FENCES:
	case I915_PARAM_HAS_CONTEXT_ISOLATION:	/* classes: render */
	case I915_PARAM_HAS_GPU_RESET:
	case I915_PARAM_MMAP_VERSION:
	case I915_PARAM_MMAP_GTT_COHERENT:
		val = 1;
		break;
	case I915_PARAM_MMAP_GTT_VERSION:
		val = 4;		/* MMAP_OFFSET */
		break;
	case I915_PARAM_HAS_ALIASING_PPGTT:
		val = 3;		/* full, 48 bits */
		break;
	case I915_PARAM_SLICE_MASK:
		val = (int)slices;
		break;
	case I915_PARAM_SUBSLICE_MASK:
		val = (int)subslices;
		break;
	case I915_PARAM_SUBSLICE_TOTAL:
		for (i = 0; i < 12; i++)
			n += slices >> i / 4 & subslices >> i % 4 & 1;
		val = (int)n;
		break;
	case I915_PARAM_EU_TOTAL:
		val = (int)eus;
		break;
	case I915_PARAM_CS_TIMESTAMP_FREQUENCY:
		val = RENDER_CLOCK;
		break;
	case I915_PARAM_PXP_STATUS:
		return (ENODEV);
	case I915_PARAM_HAS_BSD:
	case I915_PARAM_HAS_BLT:
	case I915_PARAM_HAS_VEBOX:
	case I915_PARAM_HAS_BSD2:
	case I915_PARAM_HAS_SEMAPHORES:
	case I915_PARAM_HAS_SECURE_BATCHES:
	case I915_PARAM_HAS_PINNED_BATCHES:
	case I915_PARAM_HAS_RESOURCE_STREAMER:
	case I915_PARAM_HAS_POOLED_EU:
	case I915_PARAM_HAS_SCHEDULER:
	case I915_PARAM_HAS_EXEC_FENCE:
	case I915_PARAM_HAS_EXEC_SUBMIT_FENCE:
	case I915_PARAM_NUM_FENCES_AVAIL:
	case I915_PARAM_CMD_PARSER_VERSION:
		val = 0;
		break;
	default:
		return (EINVAL);
	}
	return (xdrm_copyout(&val, (uint64_t)(uintptr_t)r->value, sizeof(val)));
}

static int
ioctl_reg_read(struct xdrm_file *f, void *data)
{
	struct drm_i915_reg_read *r = data;
	struct gpu *gpu;

	if ((r->offset & ~(uint64_t)I915_REG_READ_8B_WA) != REG_TIMESTAMP)
		return (EINVAL);
	gpu = enter(f);
	r->val = xi_gt_timestamp(gpu->gt);
	leave(gpu);
	return (0);
}

#define IOCTL(c, f) { DRM_IOCTL_I915_##c, XDRM_IOCTL_RENDER, f, "I915_" #c }

static const struct xdrm_ioctl_desc gem_ioctls[] = {
	IOCTL(GETPARAM, ioctl_getparam),
	IOCTL(GEM_CREATE, ioctl_create),
	IOCTL(GEM_MMAP_OFFSET, ioctl_mmap_offset),
	IOCTL(GEM_EXECBUFFER2_WR, ioctl_execbuffer2),
	IOCTL(GEM_WAIT, ioctl_wait),
	IOCTL(GEM_BUSY, ioctl_busy),
	IOCTL(GEM_SET_DOMAIN, ioctl_set_domain),
	IOCTL(GEM_SET_TILING, ioctl_set_tiling),
	IOCTL(GEM_GET_TILING, ioctl_get_tiling),
	IOCTL(GEM_SET_CACHING, ioctl_set_caching),
	IOCTL(GEM_GET_CACHING, ioctl_get_caching),
	IOCTL(GEM_MADVISE, ioctl_madvise),
	IOCTL(GEM_GET_APERTURE, ioctl_get_aperture),
	IOCTL(GEM_USERPTR, ioctl_userptr),
	IOCTL(GEM_CONTEXT_CREATE_EXT, ioctl_context_create),
	IOCTL(GEM_CONTEXT_DESTROY, ioctl_context_destroy),
	IOCTL(GEM_CONTEXT_GETPARAM, ioctl_context_getparam),
	IOCTL(GEM_CONTEXT_SETPARAM, ioctl_context_setparam),
	IOCTL(GET_RESET_STATS, ioctl_reset_stats),
	IOCTL(REG_READ, ioctl_reg_read),
};

static const struct xdrm_gpu xi_gpu = {
	.name = "i915",
	.major = 1,
	.minor = 6,
	.ioctls = gem_ioctls,
	.nioctls = XDRM_ARRAY_SIZE(gem_ioctls),
	.file_close = gem_file_close,
	.handle_close = gem_handle_close,
	.scanout = gem_scanout,
	.destroy = gem_destroy,
};

/*
 * gpu->lock is held from suspend to resume: every ioctl here takes it
 * first, so none runs meanwhile; the thread runs what was queued before.
 */
void
xi_gem_suspend(struct xdrm_device *dev)
{
	struct gpu *gpu = dev->gpu_priv;

	if (gpu == NULL)
		return;
	xdrm_lock_lock(gpu->lock);
	xdrm_lock_lock(dev->lock);
	gpu->suspending = true;
	while (!STAILQ_EMPTY(&gpu->jobs) || gpu->running)
		(void)xdrm_sleep(&gpu->jobs, dev->lock, 0, false);
	gpu->suspending = false;
	xdrm_lock_unlock(dev->lock);
	xi_gt_suspend(gpu->gt);
}

int
xi_gem_resume(struct xdrm_device *dev)
{
	struct gpu *gpu = dev->gpu_priv;
	int error;

	if (gpu == NULL)
		return (0);
	error = xi_gt_resume(gpu->gt);
	xdrm_lock_unlock(gpu->lock);
	return (error);
}

int
xi_gem_attach(struct xdrm_device *dev, struct xi_gt *gt, unsigned chip,
    unsigned rev)
{
	struct gpu *gpu = xdrm_zalloc(sizeof(*gpu));

	if (gpu == NULL)
		return (ENOMEM);
	gpu->lock = xdrm_lock_create("xi gpu", true);
	if (gpu->lock == NULL) {
		xdrm_free(gpu);
		return (ENOMEM);
	}
	gpu->dev = dev;
	gpu->gt = gt;
	TAILQ_INIT(&gpu->going);
	STAILQ_INIT(&gpu->jobs);
	gpu->worker = xdrm_worker_create("xigpu", run_jobs, gpu);
	if (gpu->worker == NULL) {
		xdrm_lock_destroy(gpu->lock);
		xdrm_free(gpu);
		return (ENOMEM);
	}
	LIST_INIT(&gpu->clients);
	gpu->chip = chip;
	gpu->rev = rev;
	dev->gpu_priv = gpu;
	dev->gpu = &xi_gpu;
	return (0);
}
