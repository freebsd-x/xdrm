/*
 * xdrm — FreeBSD-X's DRM framework.
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The FreeBSD-X Project
 *
 * Vblank counting, events, flip completion, and the event read path.
 *
 * Every CRTC counts vblanks in software from the monotonic clock while it is
 * active: vblank n happens at epoch + (n - base) * period. Nothing ticks when
 * nobody waits; one device timer is armed for the earliest vblank someone
 * waits for (an event, a flip, a blocking WAIT_VBLANK). A driver that knows
 * where the screen is in its frame (vblank_elapsed) keeps the clock in step.
 */
#include "xdrm_internal.h"

#define NSEC_PER_SEC	1000000000ull
#define XDRM_VBLANK_RETRY_NS	50000

static uint64_t
period_of(const struct drm_mode_modeinfo *m)
{
	uint64_t p;

	if (m->clock == 0 || m->htotal == 0 || m->vtotal == 0)
		return (NSEC_PER_SEC / 60);
	/* clock is in kHz */
	p = (uint64_t)m->htotal * m->vtotal * 1000000ull / m->clock;
	if (p < NSEC_PER_SEC / 1000 || p > NSEC_PER_SEC)
		p = NSEC_PER_SEC / 60;
	return (p);
}

uint64_t
xdrm_vblank_count(struct xdrm_crtc *c, uint64_t now, uint64_t *ts)
{
	struct xdrm_vblank *v = &c->vbl;
	uint64_t k;

	if (!v->on || now < v->epoch_ns) {
		if (ts != NULL)
			*ts = v->on ? v->epoch_ns : v->last_ts;
		return (v->base);
	}
	k = (now - v->epoch_ns) / v->period_ns;
	if (ts != NULL)
		*ts = v->epoch_ns + k * v->period_ns;
	return (v->base + k);
}

static uint64_t
time_of(struct xdrm_crtc *c, uint64_t seq)
{
	struct xdrm_vblank *v = &c->vbl;

	if (seq <= v->base)
		return (v->epoch_ns);
	return (v->epoch_ns + (seq - v->base) * v->period_ns);
}

/* event_lock held */
void
xdrm_vblank_on(struct xdrm_crtc *c, const struct drm_mode_modeinfo *m)
{
	struct xdrm_vblank *v = &c->vbl;
	uint64_t now = xdrm_now_ns();

	v->base = xdrm_vblank_count(c, now, NULL);
	v->epoch_ns = now;
	v->period_ns = period_of(m);
	v->on = true;
}

/*
 * Bring the clock into step with the hardware, whose last vblank began at
 * `ts` (not after now). The count never goes back. event_lock held.
 */
static void
vblank_align(struct xdrm_crtc *c, uint64_t now, uint64_t ts)
{
	struct xdrm_vblank *v = &c->vbl;
	uint64_t seq = xdrm_vblank_count(c, now, NULL);

	/* More vblanks than the clock thought? */
	if (ts > v->epoch_ns &&
	    (ts - v->epoch_ns + v->period_ns / 2) / v->period_ns >
	    seq - v->base)
		seq++;
	v->base = seq;
	v->epoch_ns = ts;
}

/* Time since the hardware's last vblank; UINT64_MAX if it cannot tell. */
static uint64_t
hw_elapsed(struct xdrm_device *dev, struct xdrm_crtc *c, uint64_t *now)
{
	uint64_t before, elapsed;
	int tries = 0;

	if (dev->driver->vblank_elapsed == NULL)
		return (UINT64_MAX);
	do {	/* again if we were interrupted in between */
		before = xdrm_now_ns();
		elapsed = dev->driver->vblank_elapsed(dev, c);
		*now = xdrm_now_ns();
	} while (*now - before > 100000 && ++tries < 4);
	return (elapsed < *now ? elapsed : UINT64_MAX);
}

static void
vblank_sync(struct xdrm_device *dev, struct xdrm_crtc *c)
{
	uint64_t now, elapsed = hw_elapsed(dev, c, &now);

	if (elapsed != UINT64_MAX)
		vblank_align(c, now, now - elapsed);
}

/*
 * The clock says a vblank just began. Panels run a little off their nominal
 * rate, so ask the hardware: false if it is not there yet (look again in a
 * moment). event_lock held.
 */
static bool
vblank_confirm(struct xdrm_device *dev, struct xdrm_crtc *c)
{
	struct xdrm_vblank *v = &c->vbl;
	uint64_t now, ts, elapsed = hw_elapsed(dev, c, &now);

	if (elapsed == UINT64_MAX)
		return (true);
	(void)xdrm_vblank_count(c, now, &ts);
	if (elapsed > v->period_ns / 2 && now >= ts &&
	    now - ts < v->period_ns / 2) {
		v->retry_ns = now + XDRM_VBLANK_RETRY_NS;
		return (false);
	}
	vblank_align(c, now, now - elapsed);
	return (true);
}

/* event_lock held */
void
xdrm_vblank_off(struct xdrm_crtc *c)
{
	struct xdrm_vblank *v = &c->vbl;
	uint64_t now = xdrm_now_ns(), ts;
	struct xdrm_pending_event *e;

	if (!v->on)
		return;
	v->base = xdrm_vblank_count(c, now, &ts);
	v->last_ts = ts;
	v->on = false;
	/* Nothing will count up to what they wait for: deliver them now. */
	while ((e = TAILQ_FIRST(&v->waiting)) != NULL) {
		TAILQ_REMOVE(&v->waiting, e, link);
		xdrm_event_send(NULL, e, v->base, ts);
	}
}

/* ── Events ──────────────────────────────────────────────────────────── */

struct xdrm_pending_event *
xdrm_event_alloc(struct xdrm_file *f, uint32_t type, size_t len)
{
	struct xdrm_device *dev = f->dev;
	struct xdrm_pending_event *e = xdrm_zalloc(sizeof(*e));
	bool ok;

	if (e == NULL)
		return (NULL);
	xdrm_lock_lock(dev->event_lock);
	ok = f->event_space >= len;
	if (ok)
		f->event_space -= len;
	xdrm_lock_unlock(dev->event_lock);
	if (!ok) {
		xdrm_free(e);
		return (NULL);
	}
	e->file = f;
	e->ev.base.type = type;
	e->ev.base.length = (uint32_t)len;
	return (e);
}

void
xdrm_event_cancel(struct xdrm_pending_event *e)
{
	struct xdrm_device *dev;

	if (e == NULL)
		return;
	dev = e->file->dev;
	xdrm_lock_lock(dev->event_lock);
	e->file->event_space += e->ev.base.length;
	xdrm_lock_unlock(dev->event_lock);
	xdrm_free(e);
}

/* event_lock held */
void
xdrm_event_send(struct xdrm_device *dev, struct xdrm_pending_event *e,
    uint64_t seq, uint64_t ts)
{
	struct xdrm_file *f = e->file;

	(void)dev;
	switch (e->ev.base.type) {
	case DRM_EVENT_VBLANK:
	case DRM_EVENT_FLIP_COMPLETE:
		e->ev.vbl.sequence = (uint32_t)seq;
		e->ev.vbl.tv_sec = (uint32_t)(ts / NSEC_PER_SEC);
		e->ev.vbl.tv_usec = (uint32_t)(ts % NSEC_PER_SEC / 1000);
		e->ev.vbl.crtc_id = e->crtc != NULL ? e->crtc->base.id : 0;
		break;
	case DRM_EVENT_CRTC_SEQUENCE:
		e->ev.seq.sequence = seq;
		e->ev.seq.time_ns = (int64_t)ts;
		break;
	}
	TAILQ_INSERT_TAIL(&f->events, e, link);
	xdrm_os_file_notify(f);
}

/* Queue e for vblank `target` on c, or send it now if that has passed. */
static void
event_at(struct xdrm_device *dev, struct xdrm_crtc *c,
    struct xdrm_pending_event *e, uint64_t target)
{
	uint64_t ts, cur = xdrm_vblank_count(c, xdrm_now_ns(), &ts);

	e->crtc = c;
	e->target = target;
	if (!c->vbl.on || target <= cur) {
		xdrm_event_send(dev, e, cur, ts);
		return;
	}
	TAILQ_INSERT_TAIL(&c->vbl.waiting, e, link);
}

/* When to act on vblank `seq`. */
static uint64_t
when(struct xdrm_crtc *c, uint64_t seq)
{
	uint64_t t = time_of(c, seq);

	return (t > c->vbl.retry_ns ? t : c->vbl.retry_ns);
}

void
xdrm_vblank_rearm(struct xdrm_device *dev)
{
	uint64_t next = 0;
	unsigned i;

	for (i = 0; i < dev->ncrtcs; i++) {
		struct xdrm_crtc *c = dev->crtcs[i];
		struct xdrm_pending_event *e;
		uint64_t t;

		if (!c->vbl.on)
			continue;
		if (c->vbl.flip_pending) {
			t = when(c, c->vbl.flip_seq);
			if (next == 0 || t < next)
				next = t;
		}
		TAILQ_FOREACH(e, &c->vbl.waiting, link) {
			t = when(c, e->target);
			if (next == 0 || t < next)
				next = t;
		}
	}
	if (next != 0)
		xdrm_timer_arm(dev->vbl_timer, next);
	else
		xdrm_timer_cancel(dev->vbl_timer);
}

static void
flip_done(struct xdrm_device *dev, struct xdrm_crtc *c)
{
	struct xdrm_atomic_state *st = c->vbl.flip_state;

	c->vbl.flip_pending = false;
	c->vbl.flip_state = NULL;
	if (st != NULL && --st->pending_crtcs == 0)
		TAILQ_INSERT_TAIL(&dev->cleanup, st, cleanup_link);
}

/* Is there something to deliver at the vblank now? */
static bool
vblank_due(struct xdrm_crtc *c, uint64_t now)
{
	struct xdrm_pending_event *e;
	uint64_t cur = xdrm_vblank_count(c, now, NULL);

	if (c->vbl.flip_pending && c->vbl.flip_seq <= cur)
		return (true);
	TAILQ_FOREACH(e, &c->vbl.waiting, link)
		if (e->target <= cur)
			return (true);
	return (false);
}

/* Timer context, event_lock held. */
void
xdrm_vblank_timer_fn(void *arg)
{
	struct xdrm_device *dev = arg;
	uint64_t now = xdrm_now_ns();
	bool woke = false;
	unsigned i;

	for (i = 0; i < dev->ncrtcs; i++) {
		struct xdrm_crtc *c = dev->crtcs[i];
		struct xdrm_pending_event *e, *tmp;
		uint64_t ts, cur;

		if (!c->vbl.on)
			continue;
		c->vbl.retry_ns = 0;
		if (vblank_due(c, now) && !vblank_confirm(dev, c))
			continue;
		now = xdrm_now_ns();
		cur = xdrm_vblank_count(c, now, &ts);
		TAILQ_FOREACH_SAFE(e, &c->vbl.waiting, link, tmp) {
			if (e->target > cur)
				continue;
			TAILQ_REMOVE(&c->vbl.waiting, e, link);
			xdrm_event_send(dev, e, cur, ts);
		}
		if (c->vbl.flip_pending && c->vbl.flip_seq <= cur) {
			flip_done(dev, c);
			woke = true;
		}
	}
	if (woke)
		xdrm_wakeup(&dev->cleanup);
	xdrm_vblank_rearm(dev);
}

/*
 * After the driver committed st (dev->lock held): start vblank counting on
 * CRTCs that came on, stop it on those that went off, and track the flip on
 * every active CRTC until its next vblank, when its events go out and st is
 * freed. Inactive CRTCs complete at once.
 */
void
xdrm_vblank_commit(struct xdrm_device *dev, struct xdrm_atomic_state *st)
{
	uint64_t now = xdrm_now_ns();
	unsigned i;

	xdrm_lock_lock(dev->event_lock);
	st->pending_crtcs = 0;
	for (i = 0; i < dev->ncrtcs; i++) {
		struct xdrm_crtc_state *cs = st->crtcs[i];
		struct xdrm_crtc *c = dev->crtcs[i];
		struct xdrm_pending_event *e = st->events[i];
		uint64_t ts, cur;

		st->events[i] = NULL;
		if (cs == NULL)
			continue;
		if (cs->active && (!c->vbl.on || cs->mode_changed))
			xdrm_vblank_on(c, &cs->mode);
		else if (!cs->active)
			xdrm_vblank_off(c);
		if (!cs->active || st->legacy_cursor) {
			if (e != NULL) {
				cur = xdrm_vblank_count(c, now, &ts);
				e->crtc = c;
				xdrm_event_send(dev, e, cur, ts);
			}
			continue;
		}
		/* After the driver's writes: the flip shows at the next vblank
		 * from here, or at worst already did. */
		vblank_sync(dev, c);
		cur = xdrm_vblank_count(c, xdrm_now_ns(), NULL);
		c->vbl.flip_pending = true;
		c->vbl.flip_seq = cur + 1;
		c->vbl.flip_state = st;
		st->pending_crtcs++;
		if (e != NULL)
			event_at(dev, c, e, cur + 1);
	}
	if (st->pending_crtcs == 0)
		TAILQ_INSERT_TAIL(&dev->cleanup, st, cleanup_link);
	xdrm_vblank_rearm(dev);
	xdrm_lock_unlock(dev->event_lock);
}

bool
xdrm_flips_pending(struct xdrm_device *dev, uint32_t crtc_mask)
{
	bool busy = false;
	unsigned i;

	xdrm_lock_lock(dev->event_lock);
	for (i = 0; i < dev->ncrtcs; i++)
		if ((crtc_mask & (1u << i)) && dev->crtcs[i]->vbl.flip_pending)
			busy = true;
	xdrm_lock_unlock(dev->event_lock);
	return (busy);
}

/*
 * Wait (dev->lock held, dropped while sleeping) until no CRTC in the mask
 * has a flip running. Software vblank knows when each completes, so sleep
 * until then; a missed wakeup costs nothing.
 */
int
xdrm_wait_flips(struct xdrm_device *dev, uint32_t crtc_mask)
{
	for (;;) {
		uint64_t until = 0;
		unsigned i;
		int error;

		xdrm_lock_lock(dev->event_lock);
		for (i = 0; i < dev->ncrtcs; i++) {
			struct xdrm_crtc *c = dev->crtcs[i];
			uint64_t t;

			if (!(crtc_mask & (1u << i)) || !c->vbl.flip_pending)
				continue;
			t = when(c, c->vbl.flip_seq);
			if (until == 0 || t > until)
				until = t;
		}
		xdrm_lock_unlock(dev->event_lock);
		if (until == 0)
			return (0);
		error = xdrm_sleep(&dev->cleanup, dev->lock, until + 1000000,
		    true);
		if (error != 0 && error != EWOULDBLOCK)
			return (error);
	}
}

/* ── Files: event queue and reads ────────────────────────────────────── */

void
xdrm_file_events_release(struct xdrm_file *f)
{
	struct xdrm_device *dev = f->dev;
	struct xdrm_pending_event *e, *tmp;
	unsigned i;

	xdrm_lock_lock(dev->event_lock);
	for (i = 0; i < dev->ncrtcs; i++) {
		struct xdrm_crtc *c = dev->crtcs[i];

		TAILQ_FOREACH_SAFE(e, &c->vbl.waiting, link, tmp) {
			if (e->file != f)
				continue;
			TAILQ_REMOVE(&c->vbl.waiting, e, link);
			xdrm_free(e);
		}
	}
	while ((e = TAILQ_FIRST(&f->events)) != NULL) {
		TAILQ_REMOVE(&f->events, e, link);
		xdrm_free(e);
	}
	xdrm_vblank_rearm(dev);
	xdrm_lock_unlock(dev->event_lock);
}

bool
xdrm_file_readable(struct xdrm_file *f)
{
	return (!TAILQ_EMPTY(&f->events));
}

int
xdrm_file_read(struct xdrm_file *f, void *buf, size_t len, bool wait,
    size_t *done)
{
	struct xdrm_device *dev = f->dev;
	struct xdrm_pending_event *e;
	int error = 0;

	*done = 0;
	xdrm_lock_lock(dev->event_lock);
	while (TAILQ_EMPTY(&f->events)) {
		if (!wait)
			goto out;
		error = xdrm_sleep(&f->events, dev->event_lock, 0, true);
		if (error != 0)
			goto out;
	}
	while ((e = TAILQ_FIRST(&f->events)) != NULL) {
		size_t n = e->ev.base.length;

		if (*done + n > len)
			break;
		memcpy((uint8_t *)buf + *done, &e->ev, n);
		*done += n;
		TAILQ_REMOVE(&f->events, e, link);
		f->event_space += n;
		xdrm_free(e);
	}
out:
	xdrm_lock_unlock(dev->event_lock);
	return (error);
}

/* ── WAIT_VBLANK, CRTC_GET_SEQUENCE, CRTC_QUEUE_SEQUENCE ─────────────── */

static int
sleep_until_vblank(struct xdrm_device *dev, struct xdrm_crtc *c,
    uint64_t target, uint64_t *seq, uint64_t *ts)
{
	for (;;) {
		uint64_t cur, until;
		bool on;
		int error;

		xdrm_lock_lock(dev->event_lock);
		on = c->vbl.on;
		cur = xdrm_vblank_count(c, xdrm_now_ns(), ts);
		until = time_of(c, target);
		xdrm_lock_unlock(dev->event_lock);
		*seq = cur;
		if (!on)
			return (EINVAL);
		if (cur >= target)
			return (0);
		error = xdrm_sleep(&c->vbl, dev->lock, until, true);
		if (error != 0 && error != EWOULDBLOCK)
			return (error);
	}
}

int
xdrm_ioctl_wait_vblank(struct xdrm_file *f, void *data)
{
	union drm_wait_vblank *vb = data;
	struct xdrm_device *dev = f->dev;
	struct xdrm_pending_event *e = NULL;
	struct xdrm_crtc *c;
	uint32_t type = vb->request.type, flags, pipe;
	uint64_t cur, ts, target;
	int error;

	if (type & ~(_DRM_VBLANK_TYPES_MASK | _DRM_VBLANK_FLAGS_MASK |
	    _DRM_VBLANK_HIGH_CRTC_MASK))
		return (EINVAL);
	flags = type & _DRM_VBLANK_FLAGS_MASK;
	if (flags & (_DRM_VBLANK_SIGNAL | _DRM_VBLANK_FLIP))
		return (EINVAL);
	if ((type & _DRM_VBLANK_TYPES_MASK) != _DRM_VBLANK_ABSOLUTE &&
	    (type & _DRM_VBLANK_TYPES_MASK) != _DRM_VBLANK_RELATIVE)
		return (EINVAL);
	pipe = (type & _DRM_VBLANK_HIGH_CRTC_MASK) >> _DRM_VBLANK_HIGH_CRTC_SHIFT;
	if (pipe == 0 && (flags & _DRM_VBLANK_SECONDARY))
		pipe = 1;
	if (pipe >= dev->ncrtcs)
		return (EINVAL);
	c = dev->crtcs[pipe];

	if (flags & _DRM_VBLANK_EVENT) {
		e = xdrm_event_alloc(f, DRM_EVENT_VBLANK, sizeof(e->ev.vbl));
		if (e == NULL)
			return (ENOMEM);
		e->ev.vbl.user_data = vb->request.signal;
	}
	xdrm_lock_lock(dev->event_lock);
	if (!c->vbl.on) {
		xdrm_lock_unlock(dev->event_lock);
		xdrm_event_cancel(e);
		return (EINVAL);
	}
	cur = xdrm_vblank_count(c, xdrm_now_ns(), &ts);
	if (type & _DRM_VBLANK_RELATIVE)
		target = cur + vb->request.sequence;
	else
		target = cur + (int64_t)(int32_t)(vb->request.sequence -
		    (uint32_t)cur);
	if ((flags & _DRM_VBLANK_NEXTONMISS) && target <= cur)
		target = cur + 1;
	if (e != NULL) {
		event_at(dev, c, e, target);
		xdrm_vblank_rearm(dev);
		xdrm_lock_unlock(dev->event_lock);
		vb->reply.sequence = (uint32_t)(target > cur ? target : cur);
		vb->reply.tval_sec = 0;
		vb->reply.tval_usec = 0;
		return (0);
	}
	xdrm_lock_unlock(dev->event_lock);
	if (target > cur) {
		error = sleep_until_vblank(dev, c, target, &cur, &ts);
		if (error != 0)
			return (error);
	}
	vb->reply.sequence = (uint32_t)cur;
	vb->reply.tval_sec = (long)(ts / NSEC_PER_SEC);
	vb->reply.tval_usec = (long)(ts % NSEC_PER_SEC / 1000);
	return (0);
}

static struct xdrm_crtc *
crtc_by_id(struct xdrm_device *dev, uint32_t id)
{
	struct xdrm_object *o = xdrm_object_find(dev, id, DRM_MODE_OBJECT_CRTC);

	return (o != NULL ? (struct xdrm_crtc *)o : NULL);
}

int
xdrm_ioctl_get_sequence(struct xdrm_file *f, void *data)
{
	struct drm_crtc_get_sequence *r = data;
	struct xdrm_device *dev = f->dev;
	struct xdrm_crtc *c = crtc_by_id(dev, r->crtc_id);
	uint64_t ts;

	if (c == NULL)
		return (ENOENT);
	xdrm_lock_lock(dev->event_lock);
	r->sequence = xdrm_vblank_count(c, xdrm_now_ns(), &ts);
	r->sequence_ns = (int64_t)ts;
	r->active = c->vbl.on ? 1 : 0;
	xdrm_lock_unlock(dev->event_lock);
	return (0);
}

int
xdrm_ioctl_queue_sequence(struct xdrm_file *f, void *data)
{
	struct drm_crtc_queue_sequence *r = data;
	struct xdrm_device *dev = f->dev;
	struct xdrm_crtc *c = crtc_by_id(dev, r->crtc_id);
	struct xdrm_pending_event *e;
	uint64_t cur, target;

	if (c == NULL)
		return (ENOENT);
	if (r->flags & ~(DRM_CRTC_SEQUENCE_RELATIVE |
	    DRM_CRTC_SEQUENCE_NEXT_ON_MISS))
		return (EINVAL);
	e = xdrm_event_alloc(f, DRM_EVENT_CRTC_SEQUENCE, sizeof(e->ev.seq));
	if (e == NULL)
		return (ENOMEM);
	e->ev.seq.user_data = r->user_data;
	xdrm_lock_lock(dev->event_lock);
	if (!c->vbl.on) {
		xdrm_lock_unlock(dev->event_lock);
		xdrm_event_cancel(e);
		return (EINVAL);
	}
	cur = xdrm_vblank_count(c, xdrm_now_ns(), NULL);
	target = (r->flags & DRM_CRTC_SEQUENCE_RELATIVE) ?
	    cur + r->sequence : r->sequence;
	if ((r->flags & DRM_CRTC_SEQUENCE_NEXT_ON_MISS) && target <= cur)
		target = cur + 1;
	event_at(dev, c, e, target);
	xdrm_vblank_rearm(dev);
	xdrm_lock_unlock(dev->event_lock);
	r->sequence = target;
	return (0);
}
