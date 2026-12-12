/*
 * xdrm — FreeBSD-X's DRM framework.
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The FreeBSD-X Project
 *
 * Atomic modesetting: state duplication, property setting, the core checks,
 * commit, and the legacy ioctls (SETCRTC, PAGE_FLIP, SETPLANE, CURSOR,
 * SETPROPERTY) expressed as atomic updates, the way Linux's atomic helpers
 * do it.
 */
#include "xdrm_internal.h"

/* ── States ──────────────────────────────────────────────────────────── */

struct xdrm_atomic_state *
xdrm_atomic_state_alloc(struct xdrm_device *dev, struct xdrm_file *f)
{
	struct xdrm_atomic_state *st = xdrm_zalloc(sizeof(*st));

	if (st != NULL) {
		st->dev = dev;
		st->file = f;
		st->allow_modeset = true;	/* legacy paths; ATOMIC clears */
	}
	return (st);
}

struct xdrm_crtc_state *
xdrm_crtc_state_dup(struct xdrm_crtc_state *s)
{
	struct xdrm_crtc_state *n = xdrm_zalloc(sizeof(*n));

	if (n == NULL)
		return (NULL);
	*n = *s;
	xdrm_blob_get(n->mode_blob);
	n->mode_changed = n->active_changed = false;
	n->connectors_changed = n->planes_changed = false;
	return (n);
}

struct xdrm_plane_state *
xdrm_plane_state_dup(struct xdrm_plane_state *s)
{
	struct xdrm_plane_state *n = xdrm_zalloc(sizeof(*n));

	if (n == NULL)
		return (NULL);
	*n = *s;
	xdrm_fb_get(n->fb);
	n->damage = NULL;	/* damage belongs to one update only */
	return (n);
}

struct xdrm_connector_state *
xdrm_conn_state_dup(struct xdrm_connector_state *s)
{
	struct xdrm_connector_state *n = xdrm_zalloc(sizeof(*n));

	if (n != NULL)
		*n = *s;
	return (n);
}

void
xdrm_crtc_state_free(struct xdrm_device *dev, struct xdrm_crtc_state *s)
{
	if (s == NULL)
		return;
	xdrm_blob_put(dev, s->mode_blob);
	xdrm_free(s);
}

void
xdrm_plane_state_free(struct xdrm_device *dev, struct xdrm_plane_state *s)
{
	if (s == NULL)
		return;
	xdrm_fb_put(dev, s->fb);
	xdrm_blob_put(dev, s->damage);
	xdrm_free(s);
}

void
xdrm_atomic_state_free(struct xdrm_atomic_state *st)
{
	struct xdrm_device *dev = st->dev;
	unsigned i;

	for (i = 0; i < XDRM_MAX_CRTCS; i++) {
		xdrm_crtc_state_free(dev, st->committed ? st->old_crtcs[i] :
		    st->crtcs[i]);
		if (st->events[i] != NULL)
			xdrm_event_cancel(st->events[i]);
	}
	for (i = 0; i < XDRM_MAX_PLANES; i++)
		xdrm_plane_state_free(dev, st->committed ? st->old_planes[i] :
		    st->planes[i]);
	for (i = 0; i < XDRM_MAX_CONNECTORS; i++)
		xdrm_free(st->committed ? st->old_conns[i] : st->conns[i]);
	xdrm_free(st);
}

void
xdrm_run_cleanup(struct xdrm_device *dev)
{
	TAILQ_HEAD(, xdrm_atomic_state) done = TAILQ_HEAD_INITIALIZER(done);
	struct xdrm_atomic_state *st;

	xdrm_lock_lock(dev->event_lock);
	TAILQ_CONCAT(&done, &dev->cleanup, cleanup_link);
	xdrm_lock_unlock(dev->event_lock);
	while ((st = TAILQ_FIRST(&done)) != NULL) {
		TAILQ_REMOVE(&done, st, cleanup_link);
		xdrm_atomic_state_free(st);
	}
}

struct xdrm_crtc_state *
xdrm_atomic_crtc(struct xdrm_atomic_state *st, struct xdrm_crtc *c)
{
	unsigned i = c->index;

	if (st->crtcs[i] == NULL) {
		st->crtcs[i] = xdrm_crtc_state_dup(c->state);
		st->old_crtcs[i] = c->state;
	}
	return (st->crtcs[i]);
}

struct xdrm_plane_state *
xdrm_atomic_plane(struct xdrm_atomic_state *st, struct xdrm_plane *p)
{
	unsigned i = p->index;

	if (st->planes[i] == NULL) {
		/* As in Linux: a plane's update involves its CRTC. */
		if (p->state->crtc != NULL &&
		    xdrm_atomic_crtc(st, p->state->crtc) == NULL)
			return (NULL);
		st->planes[i] = xdrm_plane_state_dup(p->state);
		st->old_planes[i] = p->state;
	}
	return (st->planes[i]);
}

struct xdrm_connector_state *
xdrm_atomic_conn(struct xdrm_atomic_state *st, struct xdrm_connector *c)
{
	unsigned i = c->index;

	if (st->conns[i] == NULL) {
		if (c->state->crtc != NULL &&
		    xdrm_atomic_crtc(st, c->state->crtc) == NULL)
			return (NULL);
		st->conns[i] = xdrm_conn_state_dup(c->state);
		st->old_conns[i] = c->state;
	}
	return (st->conns[i]);
}

/* The state an object will have after st: st's if it has one, else current. */
static struct xdrm_plane_state *
plane_after(struct xdrm_atomic_state *st, struct xdrm_plane *p)
{
	return (st->planes[p->index] ? st->planes[p->index] : p->state);
}

static struct xdrm_connector_state *
conn_after(struct xdrm_atomic_state *st, struct xdrm_connector *c)
{
	return (st->conns[c->index] ? st->conns[c->index] : c->state);
}

/* ── Setting properties ──────────────────────────────────────────────── */

int
xdrm_atomic_set_mode(struct xdrm_atomic_state *st, struct xdrm_crtc_state *cs,
    const struct drm_mode_modeinfo *m)
{
	struct xdrm_blob *b;

	if (m == NULL) {
		xdrm_blob_put(st->dev, cs->mode_blob);
		cs->mode_blob = NULL;
		cs->enable = false;
		memset(&cs->mode, 0, sizeof(cs->mode));
		return (0);
	}
	if (xdrm_mode_validate(m) != 0)
		return (EINVAL);
	b = xdrm_blob_create(st->dev, m, sizeof(*m));
	if (b == NULL)
		return (ENOMEM);
	xdrm_blob_put(st->dev, cs->mode_blob);
	cs->mode_blob = b;
	cs->mode = *m;
	cs->enable = true;
	return (0);
}

int
xdrm_plane_set_fb(struct xdrm_device *dev, struct xdrm_plane_state *ps,
    struct xdrm_framebuffer *fb)
{
	xdrm_fb_get(fb);
	xdrm_fb_put(dev, ps->fb);
	ps->fb = fb;
	return (0);
}

static struct xdrm_crtc *
find_crtc(struct xdrm_device *dev, uint64_t id)
{
	struct xdrm_object *o;

	if (id > UINT32_MAX)
		return (NULL);
	o = xdrm_object_find(dev, (uint32_t)id, DRM_MODE_OBJECT_CRTC);
	return (o != NULL ? (struct xdrm_crtc *)o : NULL);
}

static int
set_plane_prop(struct xdrm_atomic_state *st, struct xdrm_plane *pl,
    struct xdrm_property *p, uint64_t v)
{
	struct xdrm_device *dev = st->dev;
	struct xdrm_props *P = &dev->p;
	struct xdrm_plane_state *ps = xdrm_atomic_plane(st, pl);

	if (ps == NULL)
		return (ENOMEM);
	if (p == P->fb_id) {
		struct xdrm_framebuffer *fb = NULL;

		if (v != 0) {
			fb = xdrm_fb_find(dev, (uint32_t)v);
			if (fb == NULL)
				return (EINVAL);
		}
		return (xdrm_plane_set_fb(dev, ps, fb));
	}
	if (p == P->crtc_id) {
		struct xdrm_crtc *c = NULL;

		if (v != 0 && (c = find_crtc(dev, v)) == NULL)
			return (EINVAL);
		if (c != NULL && xdrm_atomic_crtc(st, c) == NULL)
			return (ENOMEM);
		ps->crtc = c;
		return (0);
	}
	if (p == P->src_x) ps->src_x = (uint32_t)v;
	else if (p == P->src_y) ps->src_y = (uint32_t)v;
	else if (p == P->src_w) ps->src_w = (uint32_t)v;
	else if (p == P->src_h) ps->src_h = (uint32_t)v;
	else if (p == P->crtc_x) ps->crtc_x = (int32_t)v;
	else if (p == P->crtc_y) ps->crtc_y = (int32_t)v;
	else if (p == P->crtc_w) ps->crtc_w = (uint32_t)v;
	else if (p == P->crtc_h) ps->crtc_h = (uint32_t)v;
	else if (p == P->damage_clips) {
		struct xdrm_blob *b = NULL;

		if (v != 0) {
			b = xdrm_blob_find(dev, (uint32_t)v);
			if (b == NULL || b->length % sizeof(struct drm_mode_rect))
				return (EINVAL);
		}
		xdrm_blob_get(b);
		xdrm_blob_put(dev, ps->damage);
		ps->damage = b;
	} else
		return (EINVAL);
	return (0);
}

static int
set_crtc_prop(struct xdrm_atomic_state *st, struct xdrm_crtc *c,
    struct xdrm_property *p, uint64_t v)
{
	struct xdrm_device *dev = st->dev;
	struct xdrm_crtc_state *cs = xdrm_atomic_crtc(st, c);

	if (cs == NULL)
		return (ENOMEM);
	if (p == dev->p.active) {
		cs->active = v != 0;
		return (0);
	}
	if (p == dev->p.mode_id) {
		struct xdrm_blob *b;

		if (v == 0)
			return (xdrm_atomic_set_mode(st, cs, NULL));
		b = xdrm_blob_find(dev, (uint32_t)v);
		if (b == NULL || b->length != sizeof(struct drm_mode_modeinfo))
			return (EINVAL);
		if (xdrm_mode_validate((const void *)b->data) != 0)
			return (EINVAL);
		xdrm_blob_get(b);
		xdrm_blob_put(dev, cs->mode_blob);
		cs->mode_blob = b;
		memcpy(&cs->mode, b->data, sizeof(cs->mode));
		cs->enable = true;
		return (0);
	}
	return (EINVAL);
}

static int
set_conn_prop(struct xdrm_atomic_state *st, struct xdrm_connector *c,
    struct xdrm_property *p, uint64_t v)
{
	struct xdrm_device *dev = st->dev;
	struct xdrm_connector_state *cs = xdrm_atomic_conn(st, c);

	if (cs == NULL)
		return (ENOMEM);
	if (p == dev->p.crtc_id) {
		struct xdrm_crtc *crtc = NULL;

		if (v != 0 && (crtc = find_crtc(dev, v)) == NULL)
			return (EINVAL);
		if (crtc != NULL && xdrm_atomic_crtc(st, crtc) == NULL)
			return (ENOMEM);
		cs->crtc = crtc;
		return (0);
	}
	if (p == dev->p.link_status)	/* userspace may only reset to Good */
		return (v == DRM_MODE_LINK_STATUS_GOOD ? 0 : EINVAL);
	/* DPMS goes through the legacy path only (as in Linux). */
	return (EINVAL);
}

int
xdrm_atomic_set_prop(struct xdrm_atomic_state *st, struct xdrm_object *o,
    struct xdrm_property *p, uint64_t v)
{
	unsigned i;
	int error;

	for (i = 0; i < o->nprops; i++)
		if (o->props[i] == p)
			break;
	if (i == o->nprops)
		return (EINVAL);
	error = xdrm_prop_value_valid(st->dev, p, v);
	if (error != 0)
		return (EINVAL);
	switch (o->type) {
	case DRM_MODE_OBJECT_PLANE:
		return (set_plane_prop(st, (struct xdrm_plane *)o, p, v));
	case DRM_MODE_OBJECT_CRTC:
		return (set_crtc_prop(st, (struct xdrm_crtc *)o, p, v));
	case DRM_MODE_OBJECT_CONNECTOR:
		return (set_conn_prop(st, (struct xdrm_connector *)o, p, v));
	}
	return (EINVAL);
}

/* Current value of the object's i-th property (atomic ones from state). */
uint64_t
xdrm_object_prop_value(struct xdrm_device *dev, struct xdrm_object *o,
    unsigned i)
{
	struct xdrm_props *P = &dev->p;
	struct xdrm_property *p = o->props[i];

	if (o->type == DRM_MODE_OBJECT_PLANE) {
		struct xdrm_plane_state *s = ((struct xdrm_plane *)o)->state;

		if (p == P->fb_id) return (s->fb ? s->fb->base.id : 0);
		if (p == P->crtc_id) return (s->crtc ? s->crtc->base.id : 0);
		if (p == P->src_x) return (s->src_x);
		if (p == P->src_y) return (s->src_y);
		if (p == P->src_w) return (s->src_w);
		if (p == P->src_h) return (s->src_h);
		if (p == P->crtc_x) return ((uint64_t)(int64_t)s->crtc_x);
		if (p == P->crtc_y) return ((uint64_t)(int64_t)s->crtc_y);
		if (p == P->crtc_w) return (s->crtc_w);
		if (p == P->crtc_h) return (s->crtc_h);
		if (p == P->damage_clips) return (0);
	} else if (o->type == DRM_MODE_OBJECT_CRTC) {
		struct xdrm_crtc_state *s = ((struct xdrm_crtc *)o)->state;

		if (p == P->active) return (s->active);
		if (p == P->mode_id)
			return (s->mode_blob ? s->mode_blob->base.id : 0);
	} else if (o->type == DRM_MODE_OBJECT_CONNECTOR) {
		struct xdrm_connector_state *s =
		    ((struct xdrm_connector *)o)->state;

		if (p == P->crtc_id) return (s->crtc ? s->crtc->base.id : 0);
		if (p == P->dpms) return (s->dpms);
	}
	return (o->values[i]);
}

/* ── Check ───────────────────────────────────────────────────────────── */

static bool
plane_has_format(const struct xdrm_plane *p, uint32_t fmt)
{
	unsigned i;

	for (i = 0; i < p->nformats; i++)
		if (p->formats[i] == fmt)
			return (true);
	return (false);
}

/* Clip the plane to its CRTC; source shrinks in proportion. */
static void
plane_clip(struct xdrm_plane_state *ps, const struct xdrm_crtc_state *cs)
{
	int64_t x1 = ps->crtc_x, y1 = ps->crtc_y;
	int64_t x2 = x1 + ps->crtc_w, y2 = y1 + ps->crtc_h;
	int64_t cx1 = x1 < 0 ? 0 : x1, cy1 = y1 < 0 ? 0 : y1;
	int64_t cx2 = x2 > cs->mode.hdisplay ? cs->mode.hdisplay : x2;
	int64_t cy2 = y2 > cs->mode.vdisplay ? cs->mode.vdisplay : y2;

	ps->visible = false;
	memset(&ps->dst, 0, sizeof(ps->dst));
	memset(&ps->src, 0, sizeof(ps->src));
	if (cx2 <= cx1 || cy2 <= cy1 || ps->crtc_w == 0 || ps->crtc_h == 0 ||
	    ps->src_w == 0 || ps->src_h == 0)
		return;
	ps->dst.x1 = (int32_t)cx1;
	ps->dst.y1 = (int32_t)cy1;
	ps->dst.x2 = (int32_t)cx2;
	ps->dst.y2 = (int32_t)cy2;
	ps->src.x1 = (int32_t)(ps->src_x + (uint64_t)(cx1 - x1) * ps->src_w /
	    ps->crtc_w);
	ps->src.x2 = (int32_t)(ps->src_x + (uint64_t)(cx2 - x1) * ps->src_w /
	    ps->crtc_w);
	ps->src.y1 = (int32_t)(ps->src_y + (uint64_t)(cy1 - y1) * ps->src_h /
	    ps->crtc_h);
	ps->src.y2 = (int32_t)(ps->src_y + (uint64_t)(cy2 - y1) * ps->src_h /
	    ps->crtc_h);
	ps->visible = true;
}

static int
check_plane(struct xdrm_atomic_state *st, struct xdrm_plane_state *ps)
{
	struct xdrm_plane *pl = ps->plane;
	struct xdrm_framebuffer *fb = ps->fb;
	struct xdrm_crtc_state *cs;

	ps->visible = false;
	if ((fb == NULL) != (ps->crtc == NULL))
		return (EINVAL);
	if (fb == NULL)
		return (0);
	if (!(pl->possible_crtcs & (1u << ps->crtc->index)))
		return (EINVAL);
	if (!plane_has_format(pl, fb->format) ||
	    !xdrm_plane_has_modifier(pl, fb->modifier))
		return (EINVAL);
	if (ps->crtc_w > INT32_MAX || ps->crtc_h > INT32_MAX ||
	    ps->crtc_x > INT32_MAX - (int32_t)ps->crtc_w ||
	    ps->crtc_y > INT32_MAX - (int32_t)ps->crtc_h)
		return (ERANGE);
	if (ps->src_w > (uint64_t)fb->width << 16 ||
	    ps->src_x > ((uint64_t)fb->width << 16) - ps->src_w ||
	    ps->src_h > (uint64_t)fb->height << 16 ||
	    ps->src_y > ((uint64_t)fb->height << 16) - ps->src_h)
		return (ENOSPC);
	if (pl->type == DRM_PLANE_TYPE_CURSOR &&
	    (ps->crtc_w > pl->max_w || ps->crtc_h > pl->max_h))
		return (EINVAL);
	cs = st->crtcs[ps->crtc->index];
	if (cs == NULL)
		cs = ps->crtc->state;
	if (!cs->enable)
		return (EINVAL);	/* plane on a CRTC that has no mode */
	if (cs->active)
		plane_clip(ps, cs);
	return (0);
}

static int
atomic_check(struct xdrm_atomic_state *st)
{
	struct xdrm_device *dev = st->dev;
	unsigned i, j;
	int error;

	/* Pull in every CRTC a plane or connector moves from or to. */
	for (i = 0; i < dev->nplanes; i++) {
		struct xdrm_plane_state *ps = st->planes[i];
		struct xdrm_plane_state *old = dev->planes[i]->state;

		if (ps == NULL)
			continue;
		if (old->crtc != NULL && xdrm_atomic_crtc(st, old->crtc) == NULL)
			return (ENOMEM);
		if (ps->crtc != NULL && xdrm_atomic_crtc(st, ps->crtc) == NULL)
			return (ENOMEM);
	}
	for (i = 0; i < dev->nconnectors; i++) {
		struct xdrm_connector_state *cs = st->conns[i];
		struct xdrm_connector_state *old = dev->connectors[i]->state;

		if (cs == NULL)
			continue;
		if (old->crtc != NULL && xdrm_atomic_crtc(st, old->crtc) == NULL)
			return (ENOMEM);
		if (cs->crtc != NULL && xdrm_atomic_crtc(st, cs->crtc) == NULL)
			return (ENOMEM);
	}

	for (i = 0; i < dev->ncrtcs; i++) {
		struct xdrm_crtc_state *cs = st->crtcs[i];
		struct xdrm_crtc_state *old = dev->crtcs[i]->state;
		struct xdrm_crtc *c = dev->crtcs[i];

		if (cs == NULL)
			continue;
		cs->plane_mask = cs->connector_mask = 0;
		for (j = 0; j < dev->nplanes; j++)
			if (plane_after(st, dev->planes[j])->crtc == c)
				cs->plane_mask |= 1u << j;
		for (j = 0; j < dev->nconnectors; j++)
			if (conn_after(st, dev->connectors[j])->crtc == c)
				cs->connector_mask |= 1u << j;
		cs->mode_changed = cs->enable != old->enable ||
		    (cs->enable && !xdrm_mode_equal(&cs->mode, &old->mode));
		cs->active_changed = cs->active != old->active;
		cs->connectors_changed = cs->connector_mask != old->connector_mask;
		cs->planes_changed = cs->plane_mask != old->plane_mask;
		if (cs->active && !cs->enable)
			return (EINVAL);
		if (cs->enable != (cs->connector_mask != 0))
			return (EINVAL);
		if ((cs->mode_changed || cs->active_changed ||
		    cs->connectors_changed) && !st->allow_modeset)
			return (EINVAL);
	}

	for (i = 0; i < dev->nconnectors; i++) {
		struct xdrm_connector_state *cs = st->conns[i];
		struct xdrm_connector *c = dev->connectors[i];
		bool ok = false;

		if (cs == NULL || cs->crtc == NULL)
			continue;
		for (j = 0; j < dev->nencoders; j++)
			if ((c->possible_encoders & (1u << j)) &&
			    (dev->encoders[j]->possible_crtcs &
			    (1u << cs->crtc->index)))
				ok = true;
		if (!ok)
			return (EINVAL);
	}
	/* One connector per CRTC: our encoders do not clone. */
	for (i = 0; i < dev->ncrtcs; i++) {
		struct xdrm_crtc_state *cs = st->crtcs[i];

		if (cs != NULL && (cs->connector_mask & (cs->connector_mask - 1)))
			return (EINVAL);
	}

	/* Planes on CRTCs whose mode or activity changed are re-checked too. */
	for (i = 0; i < dev->nplanes; i++) {
		struct xdrm_plane_state *ps = st->planes[i];
		struct xdrm_plane_state *cur = dev->planes[i]->state;

		if (ps == NULL && cur->crtc != NULL &&
		    st->crtcs[cur->crtc->index] != NULL) {
			ps = xdrm_atomic_plane(st, dev->planes[i]);
			if (ps == NULL)
				return (ENOMEM);
		}
		if (ps != NULL && (error = check_plane(st, ps)) != 0)
			return (error);
	}

	if (dev->driver->atomic_check != NULL)
		return (dev->driver->atomic_check(dev, st));
	return (0);
}

/* ── Commit ──────────────────────────────────────────────────────────── */

static uint32_t
crtc_mask(struct xdrm_atomic_state *st)
{
	uint32_t m = 0;
	unsigned i;

	for (i = 0; i < st->dev->ncrtcs; i++)
		if (st->crtcs[i] != NULL)
			m |= 1u << i;
	return (m);
}

int
xdrm_atomic_commit(struct xdrm_atomic_state *st)
{
	struct xdrm_device *dev = st->dev;
	bool blocking = !(st->flags & DRM_MODE_ATOMIC_NONBLOCK) &&
	    !st->legacy_cursor;
	uint32_t mask;
	unsigned i;
	int error;

	error = atomic_check(st);
	if (error != 0 || (st->flags & DRM_MODE_ATOMIC_TEST_ONLY)) {
		xdrm_atomic_state_free(st);
		return (error);
	}
	mask = crtc_mask(st);
	/*
	 * A flip still running on one of these CRTCs: a nonblocking update
	 * must not queue behind it (Linux: EBUSY). Blocking callers waited
	 * before building the state, and nothing starts a flip without
	 * dev->lock, so for them this cannot hit.
	 */
	if (!st->legacy_cursor && xdrm_flips_pending(dev, mask)) {
		xdrm_atomic_state_free(st);
		return (EBUSY);
	}

	for (i = 0; i < dev->ncrtcs; i++)
		if (st->crtcs[i] != NULL)
			dev->crtcs[i]->state = st->crtcs[i];
	for (i = 0; i < dev->nplanes; i++)
		if (st->planes[i] != NULL)
			dev->planes[i]->state = st->planes[i];
	for (i = 0; i < dev->nconnectors; i++)
		if (st->conns[i] != NULL)
			dev->connectors[i]->state = st->conns[i];
	st->committed = true;

	dev->driver->atomic_commit(dev, st);
	xdrm_vblank_commit(dev, st);	/* st belongs to the vblank code now */
	xdrm_run_cleanup(dev);
	if (blocking)
		return (xdrm_wait_flips(dev, mask));
	return (0);
}

/* Blocking legacy paths wait for running flips before building a state. */
static int
wait_all(struct xdrm_device *dev)
{
	return (xdrm_wait_flips(dev, (1u << dev->ncrtcs) - 1));
}

int
xdrm_fb_disable_users(struct xdrm_device *dev, struct xdrm_framebuffer *fb)
{
	struct xdrm_atomic_state *st;
	unsigned i, j;
	int error;

	error = wait_all(dev);
	if (error != 0)
		return (error);
	st = xdrm_atomic_state_alloc(dev, NULL);
	if (st == NULL)
		return (ENOMEM);
	for (i = 0; i < dev->nplanes; i++) {
		struct xdrm_plane *pl = dev->planes[i];
		struct xdrm_plane_state *ps;
		struct xdrm_crtc *c = pl->state->crtc;

		if (pl->state->fb != fb)
			continue;
		ps = xdrm_atomic_plane(st, pl);
		if (ps == NULL)
			goto nomem;
		/* Taking away a CRTC's primary turns the CRTC off. */
		if (c != NULL && c->primary == pl) {
			struct xdrm_crtc_state *cs = xdrm_atomic_crtc(st, c);

			if (cs == NULL)
				goto nomem;
			cs->active = false;
			(void)xdrm_atomic_set_mode(st, cs, NULL);
			for (j = 0; j < dev->nconnectors; j++) {
				struct xdrm_connector *cn = dev->connectors[j];
				struct xdrm_connector_state *ns;

				if (cn->state->crtc != c)
					continue;
				ns = xdrm_atomic_conn(st, cn);
				if (ns == NULL)
					goto nomem;
				ns->crtc = NULL;
			}
			for (j = 0; j < dev->nplanes; j++) {
				struct xdrm_plane_state *o;

				if (dev->planes[j]->state->crtc != c)
					continue;
				o = xdrm_atomic_plane(st, dev->planes[j]);
				if (o == NULL)
					goto nomem;
				o->crtc = NULL;
				xdrm_plane_set_fb(dev, o, NULL);
			}
		}
		ps->crtc = NULL;
		xdrm_plane_set_fb(dev, ps, NULL);
	}
	return (xdrm_atomic_commit(st));
nomem:
	xdrm_atomic_state_free(st);
	return (ENOMEM);
}

/* ── ATOMIC ioctl ────────────────────────────────────────────────────── */

#define XDRM_ATOMIC_MAX_OBJS	4096
#define XDRM_ATOMIC_MAX_PROPS	65536

int xdrm_ioctl_atomic(struct xdrm_file *f, void *data);

int
xdrm_ioctl_atomic(struct xdrm_file *f, void *data)
{
	struct drm_mode_atomic *r = data;
	struct xdrm_device *dev = f->dev;
	struct xdrm_atomic_state *st = NULL;
	uint32_t *objs = NULL, *counts = NULL, *props = NULL;
	uint64_t *values = NULL, total = 0;
	unsigned i, k, n = 0;
	int error;

	if (!f->atomic)
		return (EINVAL);
	if ((r->flags & ~DRM_MODE_ATOMIC_FLAGS) || r->reserved != 0)
		return (EINVAL);
	if (r->flags & DRM_MODE_PAGE_FLIP_ASYNC)
		return (EINVAL);
	if ((r->flags & DRM_MODE_ATOMIC_TEST_ONLY) &&
	    (r->flags & DRM_MODE_PAGE_FLIP_EVENT))
		return (EINVAL);
	if (r->count_objs > XDRM_ATOMIC_MAX_OBJS)
		return (ENOSPC);
	if (!(r->flags & (DRM_MODE_ATOMIC_NONBLOCK | DRM_MODE_ATOMIC_TEST_ONLY))) {
		error = wait_all(dev);
		if (error != 0)
			return (error);
	}

	if (r->count_objs > 0) {
		objs = xdrm_zalloc(r->count_objs * sizeof(uint32_t));
		counts = xdrm_zalloc(r->count_objs * sizeof(uint32_t));
		if (objs == NULL || counts == NULL) {
			error = ENOMEM;
			goto out;
		}
		error = xdrm_copyin(r->objs_ptr, objs,
		    r->count_objs * sizeof(uint32_t));
		if (error == 0)
			error = xdrm_copyin(r->count_props_ptr, counts,
			    r->count_objs * sizeof(uint32_t));
		if (error != 0)
			goto out;
		for (i = 0; i < r->count_objs; i++)
			total += counts[i];
		if (total > XDRM_ATOMIC_MAX_PROPS) {
			error = ENOSPC;
			goto out;
		}
		if (total > 0) {
			props = xdrm_zalloc(total * sizeof(uint32_t));
			values = xdrm_zalloc(total * sizeof(uint64_t));
			if (props == NULL || values == NULL) {
				error = ENOMEM;
				goto out;
			}
			error = xdrm_copyin(r->props_ptr, props,
			    total * sizeof(uint32_t));
			if (error == 0)
				error = xdrm_copyin(r->prop_values_ptr, values,
				    total * sizeof(uint64_t));
			if (error != 0)
				goto out;
		}
	}

	st = xdrm_atomic_state_alloc(dev, f);
	if (st == NULL) {
		error = ENOMEM;
		goto out;
	}
	st->flags = r->flags;
	st->allow_modeset = (r->flags & DRM_MODE_ATOMIC_ALLOW_MODESET) != 0;
	st->user_data = r->user_data;
	for (i = 0; i < r->count_objs; i++) {
		struct xdrm_object *o = xdrm_object_find(dev, objs[i],
		    DRM_MODE_OBJECT_ANY);

		if (o == NULL || (o->type != DRM_MODE_OBJECT_CRTC &&
		    o->type != DRM_MODE_OBJECT_PLANE &&
		    o->type != DRM_MODE_OBJECT_CONNECTOR)) {
			error = ENOENT;
			goto out;
		}
		for (k = 0; k < counts[i]; k++, n++) {
			struct xdrm_object *po = xdrm_object_find(dev, props[n],
			    DRM_MODE_OBJECT_PROPERTY);

			if (po == NULL) {
				error = ENOENT;
				goto out;
			}
			error = xdrm_atomic_set_prop(st, o,
			    (struct xdrm_property *)po, values[n]);
			if (error != 0)
				goto out;
		}
	}
	if (r->flags & DRM_MODE_PAGE_FLIP_EVENT) {
		for (i = 0; i < dev->ncrtcs; i++) {
			struct xdrm_pending_event *e;

			if (st->crtcs[i] == NULL)
				continue;
			e = xdrm_event_alloc(f, DRM_EVENT_FLIP_COMPLETE,
			    sizeof(e->ev.vbl));
			if (e == NULL) {
				error = ENOMEM;
				goto out;
			}
			e->ev.vbl.user_data = r->user_data;
			st->events[i] = e;
		}
	}
	error = xdrm_atomic_commit(st);
	st = NULL;
out:
	if (st != NULL)
		xdrm_atomic_state_free(st);
	xdrm_free(objs);
	xdrm_free(counts);
	xdrm_free(props);
	xdrm_free(values);
	return (error);
}

/* ── Legacy: SETCRTC ─────────────────────────────────────────────────── */

int xdrm_ioctl_setcrtc(struct xdrm_file *f, void *data);
int xdrm_ioctl_page_flip(struct xdrm_file *f, void *data);
int xdrm_ioctl_setplane(struct xdrm_file *f, void *data);
int xdrm_ioctl_cursor(struct xdrm_file *f, void *data);
int xdrm_ioctl_cursor2(struct xdrm_file *f, void *data);
int xdrm_ioctl_obj_setproperty(struct xdrm_file *f, void *data);
int xdrm_ioctl_conn_setproperty(struct xdrm_file *f, void *data);

/* Turn a CRTC fully off within st: mode, planes, connectors. */
static int
disable_crtc(struct xdrm_atomic_state *st, struct xdrm_crtc *c)
{
	struct xdrm_device *dev = st->dev;
	struct xdrm_crtc_state *cs = xdrm_atomic_crtc(st, c);
	unsigned j;

	if (cs == NULL)
		return (ENOMEM);
	cs->active = false;
	(void)xdrm_atomic_set_mode(st, cs, NULL);
	for (j = 0; j < dev->nplanes; j++) {
		struct xdrm_plane_state *ps;

		if (plane_after(st, dev->planes[j])->crtc != c)
			continue;
		ps = xdrm_atomic_plane(st, dev->planes[j]);
		if (ps == NULL)
			return (ENOMEM);
		ps->crtc = NULL;
		xdrm_plane_set_fb(dev, ps, NULL);
	}
	for (j = 0; j < dev->nconnectors; j++) {
		struct xdrm_connector_state *ns;

		if (conn_after(st, dev->connectors[j])->crtc != c)
			continue;
		ns = xdrm_atomic_conn(st, dev->connectors[j]);
		if (ns == NULL)
			return (ENOMEM);
		ns->crtc = NULL;
	}
	return (0);
}

int
xdrm_ioctl_setcrtc(struct xdrm_file *f, void *data)
{
	struct drm_mode_crtc *r = data;
	struct xdrm_device *dev = f->dev;
	struct xdrm_crtc *c = find_crtc(dev, r->crtc_id);
	struct xdrm_framebuffer *fb = NULL;
	struct xdrm_atomic_state *st;
	struct xdrm_crtc_state *cs;
	struct xdrm_plane_state *ps;
	uint32_t ids[XDRM_MAX_CONNECTORS];
	uint32_t want = 0;
	unsigned i;
	int error;

	if (c == NULL)
		return (ENOENT);
	if (!r->mode_valid && r->count_connectors > 0)
		return (EINVAL);
	if (r->count_connectors > dev->nconnectors)
		return (EINVAL);
	if (r->mode_valid) {
		if (xdrm_mode_validate(&r->mode) != 0)
			return (EINVAL);
		if (r->fb_id == (uint32_t)-1) {
			fb = c->primary ? c->primary->state->fb : NULL;
			if (fb == NULL)
				return (EINVAL);
		} else if ((fb = xdrm_fb_find(dev, r->fb_id)) == NULL)
			return (ENOENT);
		if ((uint64_t)r->x + r->mode.hdisplay > fb->width ||
		    (uint64_t)r->y + r->mode.vdisplay > fb->height)
			return (ENOSPC);
		if (r->count_connectors == 0)
			return (EINVAL);
		error = xdrm_copyin(r->set_connectors_ptr, ids,
		    r->count_connectors * sizeof(uint32_t));
		if (error != 0)
			return (error);
		for (i = 0; i < r->count_connectors; i++) {
			struct xdrm_object *o = xdrm_object_find(dev, ids[i],
			    DRM_MODE_OBJECT_CONNECTOR);

			if (o == NULL)
				return (ENOENT);
			want |= 1u << ((struct xdrm_connector *)o)->index;
		}
	}

	error = wait_all(dev);
	if (error != 0)
		return (error);
	/* the wait dropped the lock: look the framebuffer up again */
	if (r->mode_valid) {
		fb = r->fb_id == (uint32_t)-1 ?
		    (c->primary ? c->primary->state->fb : NULL) :
		    xdrm_fb_find(dev, r->fb_id);
		if (fb == NULL)
			return (ENOENT);
	}
	st = xdrm_atomic_state_alloc(dev, f);
	if (st == NULL)
		return (ENOMEM);
	if (!r->mode_valid) {
		error = disable_crtc(st, c);
		goto commit;
	}
	cs = xdrm_atomic_crtc(st, c);
	if (cs == NULL || c->primary == NULL) {
		error = cs == NULL ? ENOMEM : EINVAL;
		goto commit;
	}
	error = xdrm_atomic_set_mode(st, cs, &r->mode);
	if (error != 0)
		goto commit;
	cs->active = true;
	ps = xdrm_atomic_plane(st, c->primary);
	if (ps == NULL) {
		error = ENOMEM;
		goto commit;
	}
	ps->crtc = c;
	xdrm_plane_set_fb(dev, ps, fb);
	ps->crtc_x = ps->crtc_y = 0;
	ps->crtc_w = r->mode.hdisplay;
	ps->crtc_h = r->mode.vdisplay;
	ps->src_x = r->x << 16;
	ps->src_y = r->y << 16;
	ps->src_w = (uint32_t)r->mode.hdisplay << 16;
	ps->src_h = (uint32_t)r->mode.vdisplay << 16;
	/* Connectors: exactly the listed ones on this CRTC. */
	for (i = 0; i < dev->nconnectors; i++) {
		struct xdrm_connector *cn = dev->connectors[i];
		struct xdrm_connector_state *ns;
		struct xdrm_crtc *from = cn->state->crtc;

		if (want & (1u << i)) {
			ns = xdrm_atomic_conn(st, cn);
			if (ns == NULL) {
				error = ENOMEM;
				goto commit;
			}
			ns->crtc = c;
		} else if (from == c) {
			ns = xdrm_atomic_conn(st, cn);
			if (ns == NULL) {
				error = ENOMEM;
				goto commit;
			}
			ns->crtc = NULL;
		}
	}
	/* A CRTC that lost all its connectors to this one goes off. */
	for (i = 0; i < dev->ncrtcs; i++) {
		struct xdrm_crtc *o = dev->crtcs[i];
		unsigned j;
		bool any = false;

		if (o == c || !o->state->enable)
			continue;
		for (j = 0; j < dev->nconnectors; j++)
			if (conn_after(st, dev->connectors[j])->crtc == o)
				any = true;
		if (!any && (error = disable_crtc(st, o)) != 0)
			goto commit;
	}
commit:
	if (error != 0) {
		xdrm_atomic_state_free(st);
		return (error);
	}
	return (xdrm_atomic_commit(st));
}

/* ── Legacy: PAGE_FLIP ───────────────────────────────────────────────── */

int
xdrm_ioctl_page_flip(struct xdrm_file *f, void *data)
{
	struct drm_mode_crtc_page_flip_target *r = data;
	struct xdrm_device *dev = f->dev;
	struct xdrm_crtc *c = find_crtc(dev, r->crtc_id);
	struct xdrm_framebuffer *fb, *old;
	struct xdrm_atomic_state *st;
	struct xdrm_plane_state *ps;
	struct xdrm_pending_event *e;

	if (r->flags & ~DRM_MODE_PAGE_FLIP_FLAGS)
		return (EINVAL);
	if (r->flags & (DRM_MODE_PAGE_FLIP_ASYNC |
	    DRM_MODE_PAGE_FLIP_TARGET))
		return (EINVAL);
	if (r->sequence != 0)
		return (EINVAL);
	if (c == NULL)
		return (ENOENT);
	if (c->primary == NULL || !c->state->active)
		return (EINVAL);
	old = c->primary->state->fb;
	if (old == NULL || c->primary->state->crtc != c)
		return (EBUSY);
	fb = xdrm_fb_find(dev, r->fb_id);
	if (fb == NULL)
		return (ENOENT);
	if (fb->format != old->format)
		return (EINVAL);
	st = xdrm_atomic_state_alloc(dev, f);
	if (st == NULL)
		return (ENOMEM);
	st->flags = DRM_MODE_ATOMIC_NONBLOCK;
	st->allow_modeset = false;
	ps = xdrm_atomic_plane(st, c->primary);
	if (ps == NULL || xdrm_atomic_crtc(st, c) == NULL) {
		xdrm_atomic_state_free(st);
		return (ENOMEM);
	}
	xdrm_plane_set_fb(dev, ps, fb);
	if (r->flags & DRM_MODE_PAGE_FLIP_EVENT) {
		e = xdrm_event_alloc(f, DRM_EVENT_FLIP_COMPLETE,
		    sizeof(e->ev.vbl));
		if (e == NULL) {
			xdrm_atomic_state_free(st);
			return (ENOMEM);
		}
		e->ev.vbl.user_data = r->user_data;
		st->events[c->index] = e;
	}
	return (xdrm_atomic_commit(st));
}

/* ── Legacy: SETPLANE ────────────────────────────────────────────────── */

int
xdrm_ioctl_setplane(struct xdrm_file *f, void *data)
{
	struct drm_mode_set_plane *r = data;
	struct xdrm_device *dev = f->dev;
	struct xdrm_object *o = xdrm_object_find(dev, r->plane_id,
	    DRM_MODE_OBJECT_PLANE);
	struct xdrm_plane *pl = (struct xdrm_plane *)o;
	struct xdrm_atomic_state *st;
	struct xdrm_plane_state *ps;
	struct xdrm_framebuffer *fb = NULL;
	struct xdrm_crtc *c = NULL;
	int error;

	if (o == NULL)
		return (ENOENT);
	if (r->flags != 0)
		return (EINVAL);
	error = wait_all(dev);
	if (error != 0)
		return (error);
	if (r->fb_id != 0) {
		fb = xdrm_fb_find(dev, r->fb_id);
		c = find_crtc(dev, r->crtc_id);
		if (fb == NULL || c == NULL)
			return (ENOENT);
	}
	st = xdrm_atomic_state_alloc(dev, f);
	if (st == NULL)
		return (ENOMEM);
	st->allow_modeset = false;
	ps = xdrm_atomic_plane(st, pl);
	if (ps == NULL) {
		xdrm_atomic_state_free(st);
		return (ENOMEM);
	}
	ps->crtc = c;
	xdrm_plane_set_fb(dev, ps, fb);
	ps->crtc_x = r->crtc_x;
	ps->crtc_y = r->crtc_y;
	ps->crtc_w = r->crtc_w;
	ps->crtc_h = r->crtc_h;
	ps->src_x = r->src_x;
	ps->src_y = r->src_y;
	ps->src_w = r->src_w;
	ps->src_h = r->src_h;
	return (xdrm_atomic_commit(st));
}

/* ── Legacy: CURSOR / CURSOR2 ────────────────────────────────────────── */

static int
cursor_common(struct xdrm_file *f, const struct drm_mode_cursor2 *r)
{
	struct xdrm_device *dev = f->dev;
	struct xdrm_crtc *c = find_crtc(dev, r->crtc_id);
	struct xdrm_framebuffer *fb = NULL;
	struct xdrm_atomic_state *st;
	struct xdrm_plane_state *ps;
	struct xdrm_plane *pl;
	int32_t x, y;
	int error;

	if (r->flags == 0 || (r->flags & ~DRM_MODE_CURSOR_FLAGS))
		return (EINVAL);
	if (c == NULL)
		return (ENOENT);
	pl = c->cursor;
	if (pl == NULL)
		return (ENXIO);
	if (r->flags & DRM_MODE_CURSOR_BO) {
		if (r->handle != 0) {
			struct drm_mode_fb_cmd2 fr;

			if (r->width == 0 || r->height == 0 ||
			    r->width > pl->max_w || r->height > pl->max_h)
				return (EINVAL);
			memset(&fr, 0, sizeof(fr));
			fr.width = r->width;
			fr.height = r->height;
			fr.pixel_format = DRM_FORMAT_ARGB8888;
			fr.handles[0] = r->handle;
			fr.pitches[0] = r->width * 4;
			error = xdrm_fb_create(f, &fr, true, &fb);
			if (error != 0)
				return (error);
		}
	} else {
		fb = pl->state->fb;
		xdrm_fb_get(fb);
	}
	if (r->flags & DRM_MODE_CURSOR_MOVE) {
		x = r->x;
		y = r->y;
	} else {
		x = c->cursor_x;
		y = c->cursor_y;
	}
	st = xdrm_atomic_state_alloc(dev, f);
	if (st == NULL) {
		xdrm_fb_put(dev, fb);
		return (ENOMEM);
	}
	st->legacy_cursor = true;
	st->allow_modeset = false;
	ps = xdrm_atomic_plane(st, pl);
	if (ps == NULL) {
		xdrm_fb_put(dev, fb);
		xdrm_atomic_state_free(st);
		return (ENOMEM);
	}
	/* A cursor only shows on a CRTC that is on. */
	ps->crtc = fb != NULL && c->state->enable ? c : NULL;
	xdrm_plane_set_fb(dev, ps, ps->crtc ? fb : NULL);
	xdrm_fb_put(dev, fb);	/* the state holds it now */
	ps->crtc_x = x;
	ps->crtc_y = y;
	ps->crtc_w = ps->fb ? ps->fb->width : 0;
	ps->crtc_h = ps->fb ? ps->fb->height : 0;
	ps->src_x = ps->src_y = 0;
	ps->src_w = ps->crtc_w << 16;
	ps->src_h = ps->crtc_h << 16;
	ps->hotspot_x = r->hot_x;
	ps->hotspot_y = r->hot_y;
	error = xdrm_atomic_commit(st);
	if (error == 0 && (r->flags & DRM_MODE_CURSOR_MOVE)) {
		c->cursor_x = r->x;
		c->cursor_y = r->y;
	}
	return (error);
}

int
xdrm_ioctl_cursor(struct xdrm_file *f, void *data)
{
	struct drm_mode_cursor2 r;

	memset(&r, 0, sizeof(r));
	memcpy(&r, data, sizeof(struct drm_mode_cursor));
	return (cursor_common(f, &r));
}

int
xdrm_ioctl_cursor2(struct xdrm_file *f, void *data)
{
	return (cursor_common(f, data));
}

/* ── Legacy: SETPROPERTY / OBJ_SETPROPERTY ───────────────────────────── */

static int
set_dpms(struct xdrm_file *f, struct xdrm_connector *cn, uint64_t v)
{
	struct xdrm_device *dev = f->dev;
	struct xdrm_atomic_state *st;
	struct xdrm_connector_state *ns;
	struct xdrm_crtc *c;
	unsigned j;
	int error;

	if (v > DRM_MODE_DPMS_OFF)
		return (EINVAL);
	if (cn->state->dpms == v)
		return (0);
	error = wait_all(dev);
	if (error != 0)
		return (error);
	st = xdrm_atomic_state_alloc(dev, f);
	if (st == NULL)
		return (ENOMEM);
	ns = xdrm_atomic_conn(st, cn);
	if (ns == NULL) {
		xdrm_atomic_state_free(st);
		return (ENOMEM);
	}
	ns->dpms = (uint32_t)v;
	c = ns->crtc;
	if (c != NULL) {
		struct xdrm_crtc_state *cs = xdrm_atomic_crtc(st, c);
		bool on = false;

		if (cs == NULL) {
			xdrm_atomic_state_free(st);
			return (ENOMEM);
		}
		for (j = 0; j < dev->nconnectors; j++) {
			struct xdrm_connector_state *s =
			    conn_after(st, dev->connectors[j]);

			if (s->crtc == c && s->dpms == DRM_MODE_DPMS_ON)
				on = true;
		}
		cs->active = on && cs->enable;
	}
	return (xdrm_atomic_commit(st));
}

static int
legacy_setprop(struct xdrm_file *f, uint32_t obj_id, uint32_t obj_type,
    uint32_t prop_id, uint64_t value)
{
	struct xdrm_device *dev = f->dev;
	struct xdrm_object *o = xdrm_object_find(dev, obj_id, obj_type);
	struct xdrm_object *po = xdrm_object_find(dev, prop_id,
	    DRM_MODE_OBJECT_PROPERTY);
	struct xdrm_property *p = (struct xdrm_property *)po;
	struct xdrm_atomic_state *st;
	unsigned i;
	int error;

	if (o == NULL || po == NULL)
		return (ENOENT);
	for (i = 0; i < o->nprops; i++)
		if (o->props[i] == p)
			break;
	if (i == o->nprops)
		return (EINVAL);
	if (p == dev->p.dpms && o->type == DRM_MODE_OBJECT_CONNECTOR)
		return (set_dpms(f, (struct xdrm_connector *)o, value));
	error = wait_all(dev);
	if (error != 0)
		return (error);
	st = xdrm_atomic_state_alloc(dev, f);
	if (st == NULL)
		return (ENOMEM);
	error = xdrm_atomic_set_prop(st, o, p, value);
	if (error != 0) {
		xdrm_atomic_state_free(st);
		return (error);
	}
	return (xdrm_atomic_commit(st));
}

int
xdrm_ioctl_obj_setproperty(struct xdrm_file *f, void *data)
{
	struct drm_mode_obj_set_property *r = data;

	if (r->obj_type != DRM_MODE_OBJECT_CRTC &&
	    r->obj_type != DRM_MODE_OBJECT_PLANE &&
	    r->obj_type != DRM_MODE_OBJECT_CONNECTOR)
		return (EINVAL);
	return (legacy_setprop(f, r->obj_id, r->obj_type, r->prop_id, r->value));
}

int
xdrm_ioctl_conn_setproperty(struct xdrm_file *f, void *data)
{
	struct drm_mode_connector_set_property *r = data;

	return (legacy_setprop(f, r->connector_id, DRM_MODE_OBJECT_CONNECTOR,
	    r->prop_id, r->value));
}

/* ── Driver helpers ──────────────────────────────────────────────────── */

const struct drm_mode_rect *
xdrm_plane_damage(const struct xdrm_plane_state *s, unsigned *n)
{
	if (s->damage == NULL) {
		*n = 0;
		return (NULL);
	}
	*n = (unsigned)(s->damage->length / sizeof(struct drm_mode_rect));
	return ((const struct drm_mode_rect *)(const void *)s->damage->data);
}
