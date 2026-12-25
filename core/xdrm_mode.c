/*
 * xdrm — FreeBSD-X's DRM framework.
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The FreeBSD-X Project
 *
 * Mode objects: the id table, properties, blobs, and building a device out
 * of CRTCs, planes, encoders and connectors.
 */
#include "xdrm_internal.h"

#define XDRM_MAX_OBJECT_IDS	(1u << 20)

/* ── Object ids ──────────────────────────────────────────────────────── */

int
xdrm_object_register(struct xdrm_device *dev, struct xdrm_object *o,
    uint32_t type)
{
	uint32_t id;

	for (id = 1; id < dev->objs_cap; id++)
		if (dev->objs[id] == NULL)
			break;
	if (id >= dev->objs_cap) {
		uint32_t ncap = dev->objs_cap ? dev->objs_cap * 2 : 64;
		struct xdrm_object **n;

		if (ncap > XDRM_MAX_OBJECT_IDS)
			return (ENOSPC);
		n = xdrm_zalloc(ncap * sizeof(*n));
		if (n == NULL)
			return (ENOMEM);
		if (dev->objs != NULL) {
			memcpy(n, dev->objs, dev->objs_cap * sizeof(*n));
			xdrm_free(dev->objs);
		}
		id = dev->objs_cap ? dev->objs_cap : 1;
		dev->objs = n;
		dev->objs_cap = ncap;
	}
	o->id = id;
	o->type = type;
	dev->objs[id] = o;
	return (0);
}

void
xdrm_object_unregister(struct xdrm_device *dev, struct xdrm_object *o)
{
	if (o->id != 0 && o->id < dev->objs_cap && dev->objs[o->id] == o)
		dev->objs[o->id] = NULL;
	o->id = 0;
}

struct xdrm_object *
xdrm_object_find(struct xdrm_device *dev, uint32_t id, uint32_t type)
{
	struct xdrm_object *o;

	if (id == 0 || id >= dev->objs_cap)
		return (NULL);
	o = dev->objs[id];
	if (o == NULL)
		return (NULL);
	if (type != DRM_MODE_OBJECT_ANY && o->type != type)
		return (NULL);
	return (o);
}

void
xdrm_object_attach(struct xdrm_object *o, struct xdrm_property *p,
    uint64_t init)
{
	if (p == NULL || o->nprops >= XDRM_MAX_OBJ_PROPS)
		return;
	o->props[o->nprops] = p;
	o->values[o->nprops] = init;
	o->nprops++;
}

/* Copy up to ucount ids to user memory (the DRM two-call protocol). */
int
xdrm_copy_ids(uint64_t uptr, uint32_t ucount, const uint32_t *ids, uint32_t n)
{
	uint32_t c = n < ucount ? n : ucount;

	if (c == 0)
		return (0);
	return (xdrm_copyout(ids, uptr, (size_t)c * sizeof(uint32_t)));
}

/* ── Properties ──────────────────────────────────────────────────────── */

static struct xdrm_property *
prop_new(struct xdrm_device *dev, const char *name, uint32_t flags)
{
	struct xdrm_property *p;

	if (dev->nproperties >= XDRM_ARRAY_SIZE(dev->properties))
		return (NULL);
	p = xdrm_zalloc(sizeof(*p));
	if (p == NULL)
		return (NULL);
	if (xdrm_object_register(dev, &p->base, DRM_MODE_OBJECT_PROPERTY) != 0) {
		xdrm_free(p);
		return (NULL);
	}
	strlcpy(p->name, name, sizeof(p->name));
	p->flags = flags;
	dev->properties[dev->nproperties++] = p;
	return (p);
}

static struct xdrm_property *
prop_range(struct xdrm_device *dev, const char *name, uint32_t flags,
    uint64_t min, uint64_t max)
{
	struct xdrm_property *p = prop_new(dev, name, flags | DRM_MODE_PROP_RANGE);

	if (p != NULL) {
		p->min = min;
		p->max = max;
	}
	return (p);
}

static struct xdrm_property *
prop_signed_range(struct xdrm_device *dev, const char *name, uint32_t flags,
    int64_t min, int64_t max)
{
	struct xdrm_property *p = prop_new(dev, name,
	    flags | DRM_MODE_PROP_SIGNED_RANGE);

	if (p != NULL) {
		p->min = (uint64_t)min;
		p->max = (uint64_t)max;
	}
	return (p);
}

static struct xdrm_property *
prop_object(struct xdrm_device *dev, const char *name, uint32_t flags,
    uint32_t type)
{
	struct xdrm_property *p = prop_new(dev, name, flags | DRM_MODE_PROP_OBJECT);

	if (p != NULL)
		p->object_type = type;
	return (p);
}

static struct xdrm_property *
prop_enum(struct xdrm_device *dev, const char *name, uint32_t flags,
    const struct xdrm_prop_enum *e, unsigned n)
{
	struct xdrm_property *p = prop_new(dev, name, flags | DRM_MODE_PROP_ENUM);

	if (p == NULL)
		return (NULL);
	p->enums = xdrm_zalloc(n * sizeof(*e));
	if (p->enums == NULL)
		return (NULL);
	memcpy(p->enums, e, n * sizeof(*e));
	p->nenums = n;
	return (p);
}

int
xdrm_props_create(struct xdrm_device *dev)
{
	static const struct xdrm_prop_enum plane_types[] = {
		{ DRM_PLANE_TYPE_OVERLAY, "Overlay" },
		{ DRM_PLANE_TYPE_PRIMARY, "Primary" },
		{ DRM_PLANE_TYPE_CURSOR, "Cursor" },
	};
	static const struct xdrm_prop_enum dpms[] = {
		{ DRM_MODE_DPMS_ON, "On" },
		{ DRM_MODE_DPMS_STANDBY, "Standby" },
		{ DRM_MODE_DPMS_SUSPEND, "Suspend" },
		{ DRM_MODE_DPMS_OFF, "Off" },
	};
	static const struct xdrm_prop_enum link[] = {
		{ DRM_MODE_LINK_STATUS_GOOD, "Good" },
		{ DRM_MODE_LINK_STATUS_BAD, "Bad" },
	};
	struct xdrm_props *p = &dev->p;
	const uint32_t A = DRM_MODE_PROP_ATOMIC;

	p->fb_id = prop_object(dev, "FB_ID", A, DRM_MODE_OBJECT_FB);
	p->crtc_id = prop_object(dev, "CRTC_ID", A, DRM_MODE_OBJECT_CRTC);
	p->src_x = prop_range(dev, "SRC_X", A, 0, UINT32_MAX);
	p->src_y = prop_range(dev, "SRC_Y", A, 0, UINT32_MAX);
	p->src_w = prop_range(dev, "SRC_W", A, 0, UINT32_MAX);
	p->src_h = prop_range(dev, "SRC_H", A, 0, UINT32_MAX);
	p->crtc_x = prop_signed_range(dev, "CRTC_X", A, INT32_MIN, INT32_MAX);
	p->crtc_y = prop_signed_range(dev, "CRTC_Y", A, INT32_MIN, INT32_MAX);
	p->crtc_w = prop_range(dev, "CRTC_W", A, 0, INT32_MAX);
	p->crtc_h = prop_range(dev, "CRTC_H", A, 0, INT32_MAX);
	p->type = prop_enum(dev, "type", DRM_MODE_PROP_IMMUTABLE, plane_types,
	    XDRM_ARRAY_SIZE(plane_types));
	p->in_formats = prop_new(dev, "IN_FORMATS",
	    DRM_MODE_PROP_IMMUTABLE | DRM_MODE_PROP_BLOB);
	p->damage_clips = prop_new(dev, "FB_DAMAGE_CLIPS",
	    A | DRM_MODE_PROP_BLOB);
	p->active = prop_range(dev, "ACTIVE", A, 0, 1);
	p->mode_id = prop_new(dev, "MODE_ID", A | DRM_MODE_PROP_BLOB);
	p->dpms = prop_enum(dev, "DPMS", 0, dpms, XDRM_ARRAY_SIZE(dpms));
	p->edid = prop_new(dev, "EDID",
	    DRM_MODE_PROP_IMMUTABLE | DRM_MODE_PROP_BLOB);
	p->link_status = prop_enum(dev, "link-status", 0, link,
	    XDRM_ARRAY_SIZE(link));
	if (!p->fb_id || !p->crtc_id || !p->src_x || !p->src_y || !p->src_w ||
	    !p->src_h || !p->crtc_x || !p->crtc_y || !p->crtc_w || !p->crtc_h ||
	    !p->type || !p->in_formats || !p->damage_clips || !p->active ||
	    !p->mode_id || !p->dpms || !p->edid || !p->link_status)
		return (ENOMEM);
	return (0);
}

static bool
prop_type_is(const struct xdrm_property *p, uint32_t t)
{
	if (t & DRM_MODE_PROP_EXTENDED_TYPE)
		return ((p->flags & DRM_MODE_PROP_EXTENDED_TYPE) == t);
	return ((p->flags & t) != 0);
}

/* Whether v is a value p can take (object/blob ids checked by the setter). */
int
xdrm_prop_value_valid(struct xdrm_device *dev, struct xdrm_property *p,
    uint64_t v)
{
	unsigned i;

	(void)dev;
	if (p->flags & DRM_MODE_PROP_IMMUTABLE)
		return (EPERM);
	if (prop_type_is(p, DRM_MODE_PROP_RANGE))
		return (v >= p->min && v <= p->max ? 0 : EINVAL);
	if (prop_type_is(p, DRM_MODE_PROP_SIGNED_RANGE))
		return ((int64_t)v >= (int64_t)p->min &&
		    (int64_t)v <= (int64_t)p->max ? 0 : EINVAL);
	if (prop_type_is(p, DRM_MODE_PROP_ENUM)) {
		for (i = 0; i < p->nenums; i++)
			if (p->enums[i].value == v)
				return (0);
		return (EINVAL);
	}
	if (prop_type_is(p, DRM_MODE_PROP_BITMASK)) {
		uint64_t all = 0;

		for (i = 0; i < p->nenums; i++)
			all |= 1ull << p->enums[i].value;
		return ((v & ~all) == 0 ? 0 : EINVAL);
	}
	if (prop_type_is(p, DRM_MODE_PROP_OBJECT) ||
	    prop_type_is(p, DRM_MODE_PROP_BLOB))
		return (v <= UINT32_MAX ? 0 : EINVAL);
	return (EINVAL);
}

/* ── Blobs ───────────────────────────────────────────────────────────── */

struct xdrm_blob *
xdrm_blob_create(struct xdrm_device *dev, const void *data, size_t len)
{
	struct xdrm_blob *b;

	if (len == 0 || len > XDRM_MAX_BLOB_SIZE)
		return (NULL);
	b = xdrm_zalloc(sizeof(*b) + len);
	if (b == NULL)
		return (NULL);
	if (xdrm_object_register(dev, &b->base, DRM_MODE_OBJECT_BLOB) != 0) {
		xdrm_free(b);
		return (NULL);
	}
	b->refcount = 1;
	b->length = len;
	if (data != NULL)
		memcpy(b->data, data, len);
	return (b);
}

void
xdrm_blob_get(struct xdrm_blob *b)
{
	if (b != NULL)
		b->refcount++;
}

void
xdrm_blob_put(struct xdrm_device *dev, struct xdrm_blob *b)
{
	if (b == NULL || --b->refcount > 0)
		return;
	xdrm_object_unregister(dev, &b->base);
	xdrm_free(b);
}

struct xdrm_blob *
xdrm_blob_find(struct xdrm_device *dev, uint32_t id)
{
	struct xdrm_object *o = xdrm_object_find(dev, id, DRM_MODE_OBJECT_BLOB);

	return (o != NULL ? (struct xdrm_blob *)o : NULL);
}

/* ── Modes ───────────────────────────────────────────────────────────── */

int
xdrm_mode_validate(const struct drm_mode_modeinfo *m)
{
	if (m->clock == 0 || m->clock > INT32_MAX)
		return (EINVAL);
	if (m->hdisplay == 0 || m->vdisplay == 0)
		return (EINVAL);
	if (m->hdisplay > m->hsync_start || m->hsync_start > m->hsync_end ||
	    m->hsync_end > m->htotal)
		return (EINVAL);
	if (m->vdisplay > m->vsync_start || m->vsync_start > m->vsync_end ||
	    m->vsync_end > m->vtotal)
		return (EINVAL);
	return (0);
}

bool
xdrm_mode_equal(const struct drm_mode_modeinfo *a,
    const struct drm_mode_modeinfo *b)
{
	return (a->clock == b->clock && a->hdisplay == b->hdisplay &&
	    a->hsync_start == b->hsync_start && a->hsync_end == b->hsync_end &&
	    a->htotal == b->htotal && a->hskew == b->hskew &&
	    a->vdisplay == b->vdisplay && a->vsync_start == b->vsync_start &&
	    a->vsync_end == b->vsync_end && a->vtotal == b->vtotal &&
	    a->vscan == b->vscan && a->flags == b->flags);
}

void
xdrm_mode_simple(struct drm_mode_modeinfo *m, uint32_t w, uint32_t h,
    uint32_t refresh)
{
	memset(m, 0, sizeof(*m));
	m->hdisplay = m->hsync_start = m->hsync_end = m->htotal = (uint16_t)w;
	m->vdisplay = m->vsync_start = m->vsync_end = m->vtotal = (uint16_t)h;
	m->vrefresh = refresh;
	m->clock = (uint32_t)(((uint64_t)w * h * refresh + 999) / 1000);
	m->type = DRM_MODE_TYPE_DRIVER | DRM_MODE_TYPE_PREFERRED;
	snprintf(m->name, sizeof(m->name), "%ux%u", w, h);
}

/* ── Building a device ───────────────────────────────────────────────── */

static unsigned xdrm_ndevices;

bool
xdrm_has_device(void)
{

	return (__atomic_load_n(&xdrm_ndevices, __ATOMIC_ACQUIRE) != 0);
}

void
xdrm_device_counted(bool registered)
{

	if (registered)
		__atomic_add_fetch(&xdrm_ndevices, 1, __ATOMIC_ACQ_REL);
	else
		__atomic_sub_fetch(&xdrm_ndevices, 1, __ATOMIC_ACQ_REL);
}

struct xdrm_device *
xdrm_device_alloc(const struct xdrm_driver *drv, void *priv)
{
	struct xdrm_device *dev = xdrm_zalloc(sizeof(*dev));

	if (dev == NULL)
		return (NULL);
	dev->driver = drv;
	dev->priv = priv;
	dev->lock = xdrm_lock_create("xdrm", true);
	dev->event_lock = xdrm_lock_create("xdrm event", false);
	TAILQ_INIT(&dev->files);
	LIST_INIT(&dev->gems);
	TAILQ_INIT(&dev->cleanup);
	dev->next_mmap_offset = 1ull << 32;
	dev->next_magic = 1;
	dev->min_width = dev->min_height = 1;
	dev->max_width = dev->max_height = 8192;
	dev->cursor_width = dev->cursor_height = 64;
	dev->preferred_depth = 24;
	if (dev->lock == NULL || dev->event_lock == NULL ||
	    xdrm_props_create(dev) != 0) {
		xdrm_device_free(dev);
		return (NULL);
	}
	dev->vbl_timer = xdrm_timer_create(xdrm_vblank_timer_fn, dev,
	    dev->event_lock);
	if (dev->vbl_timer == NULL) {
		xdrm_device_free(dev);
		return (NULL);
	}
	return (dev);
}

struct xdrm_plane *
xdrm_plane_create(struct xdrm_device *dev, uint32_t type,
    uint32_t possible_crtcs, const uint32_t *formats, unsigned nformats)
{
	struct xdrm_plane *p;

	if (dev->nplanes >= XDRM_MAX_PLANES)
		return (NULL);
	p = xdrm_zalloc(sizeof(*p));
	if (p == NULL)
		return (NULL);
	if (xdrm_object_register(dev, &p->base, DRM_MODE_OBJECT_PLANE) != 0) {
		xdrm_free(p);
		return (NULL);
	}
	p->index = dev->nplanes;
	p->type = type;
	p->possible_crtcs = possible_crtcs;
	p->formats = formats;
	p->nformats = nformats;
	dev->planes[dev->nplanes++] = p;
	return (p);
}

struct xdrm_crtc *
xdrm_crtc_create(struct xdrm_device *dev, struct xdrm_plane *primary,
    struct xdrm_plane *cursor)
{
	struct xdrm_crtc *c;

	if (dev->ncrtcs >= XDRM_MAX_CRTCS)
		return (NULL);
	c = xdrm_zalloc(sizeof(*c));
	if (c == NULL)
		return (NULL);
	if (xdrm_object_register(dev, &c->base, DRM_MODE_OBJECT_CRTC) != 0) {
		xdrm_free(c);
		return (NULL);
	}
	c->index = dev->ncrtcs;
	c->primary = primary;
	c->cursor = cursor;
	TAILQ_INIT(&c->vbl.waiting);
	dev->crtcs[dev->ncrtcs++] = c;
	return (c);
}

struct xdrm_encoder *
xdrm_encoder_create(struct xdrm_device *dev, uint32_t type,
    uint32_t possible_crtcs)
{
	struct xdrm_encoder *e;

	if (dev->nencoders >= XDRM_MAX_ENCODERS)
		return (NULL);
	e = xdrm_zalloc(sizeof(*e));
	if (e == NULL)
		return (NULL);
	if (xdrm_object_register(dev, &e->base, DRM_MODE_OBJECT_ENCODER) != 0) {
		xdrm_free(e);
		return (NULL);
	}
	e->index = dev->nencoders;
	e->type = type;
	e->possible_crtcs = possible_crtcs;
	e->possible_clones = 1u << e->index;
	dev->encoders[dev->nencoders++] = e;
	return (e);
}

struct xdrm_connector *
xdrm_connector_create(struct xdrm_device *dev, uint32_t type,
    uint32_t possible_encoders)
{
	struct xdrm_connector *c;
	unsigned i, same = 0;

	if (dev->nconnectors >= XDRM_MAX_CONNECTORS)
		return (NULL);
	c = xdrm_zalloc(sizeof(*c));
	if (c == NULL)
		return (NULL);
	if (xdrm_object_register(dev, &c->base,
	    DRM_MODE_OBJECT_CONNECTOR) != 0) {
		xdrm_free(c);
		return (NULL);
	}
	for (i = 0; i < dev->nconnectors; i++)
		if (dev->connectors[i]->type == type)
			same++;
	c->index = dev->nconnectors;
	c->type = type;
	c->type_id = same + 1;
	c->status = XDRM_UNKNOWNCONNECTION;
	c->possible_encoders = possible_encoders;
	dev->connectors[dev->nconnectors++] = c;
	return (c);
}

bool
xdrm_plane_has_modifier(const struct xdrm_plane *p, uint64_t mod)
{
	unsigned i;

	if (mod == DRM_FORMAT_MOD_LINEAR)
		return (true);
	for (i = 0; i < p->nmodifiers; i++)
		if (p->modifiers[i] == mod)
			return (true);
	return (false);
}

/* Does any plane take it? */
bool
xdrm_modifier_known(const struct xdrm_device *dev, uint64_t mod)
{
	unsigned i;

	for (i = 0; i < dev->nplanes; i++)
		if (xdrm_plane_has_modifier(dev->planes[i], mod))
			return (true);
	return (false);
}

/* IN_FORMATS: every format with linear and with each of the plane's layouts. */
static struct xdrm_blob *
in_formats_blob(struct xdrm_device *dev, const struct xdrm_plane *p)
{
	struct drm_format_modifier_blob *h;
	struct drm_format_modifier *mod;
	struct xdrm_blob *b;
	size_t fmt_off = sizeof(*h);
	size_t mod_off = fmt_off + ((p->nformats * 4 + 7) & ~(size_t)7);
	unsigned nmods = 1 + p->nmodifiers;
	size_t len = mod_off + nmods * sizeof(*mod);
	unsigned i, j;

	b = xdrm_blob_create(dev, NULL, len);
	if (b == NULL)
		return (NULL);
	h = (struct drm_format_modifier_blob *)b->data;
	h->version = FORMAT_BLOB_CURRENT;
	h->count_formats = p->nformats;
	h->formats_offset = (uint32_t)fmt_off;
	h->count_modifiers = nmods;
	h->modifiers_offset = (uint32_t)mod_off;
	memcpy(b->data + fmt_off, p->formats, p->nformats * 4);
	mod = (struct drm_format_modifier *)(b->data + mod_off);
	for (j = 0; j < nmods; j++, mod++) {
		mod->modifier = j == 0 ? DRM_FORMAT_MOD_LINEAR :
		    p->modifiers[j - 1];
		mod->offset = 0;
		for (i = 0; i < p->nformats && i < 64; i++)
			mod->formats |= 1ull << i;
	}
	return (b);
}

int
xdrm_device_init(struct xdrm_device *dev)
{
	struct xdrm_props *p = &dev->p;
	unsigned i;

	for (i = 0; i < dev->nplanes; i++) {
		struct xdrm_plane *pl = dev->planes[i];
		struct xdrm_object *o = &pl->base;
		struct xdrm_blob *fmts;

		if (pl->nformats == 0 || pl->nformats > 64)
			return (EINVAL);
		pl->state = xdrm_zalloc(sizeof(*pl->state));
		if (pl->state == NULL)
			return (ENOMEM);
		pl->state->plane = pl;
		fmts = in_formats_blob(dev, pl);
		if (fmts == NULL)
			return (ENOMEM);
		xdrm_object_attach(o, p->type, pl->type);
		xdrm_object_attach(o, p->fb_id, 0);
		xdrm_object_attach(o, p->crtc_id, 0);
		xdrm_object_attach(o, p->src_x, 0);
		xdrm_object_attach(o, p->src_y, 0);
		xdrm_object_attach(o, p->src_w, 0);
		xdrm_object_attach(o, p->src_h, 0);
		xdrm_object_attach(o, p->crtc_x, 0);
		xdrm_object_attach(o, p->crtc_y, 0);
		xdrm_object_attach(o, p->crtc_w, 0);
		xdrm_object_attach(o, p->crtc_h, 0);
		xdrm_object_attach(o, p->in_formats, fmts->base.id);
		xdrm_object_attach(o, p->damage_clips, 0);
		if (pl->type == DRM_PLANE_TYPE_CURSOR && pl->max_w == 0) {
			pl->max_w = dev->cursor_width;
			pl->max_h = dev->cursor_height;
		}
	}
	for (i = 0; i < dev->ncrtcs; i++) {
		struct xdrm_crtc *c = dev->crtcs[i];

		c->state = xdrm_zalloc(sizeof(*c->state));
		if (c->state == NULL)
			return (ENOMEM);
		c->state->crtc = c;
		xdrm_object_attach(&c->base, p->active, 0);
		xdrm_object_attach(&c->base, p->mode_id, 0);
	}
	for (i = 0; i < dev->nconnectors; i++) {
		struct xdrm_connector *c = dev->connectors[i];

		c->state = xdrm_zalloc(sizeof(*c->state));
		if (c->state == NULL)
			return (ENOMEM);
		c->state->connector = c;
		c->state->dpms = DRM_MODE_DPMS_ON;
		xdrm_object_attach(&c->base, p->edid,
		    c->edid != NULL ? c->edid->base.id : 0);
		xdrm_object_attach(&c->base, p->dpms, DRM_MODE_DPMS_ON);
		xdrm_object_attach(&c->base, p->link_status,
		    DRM_MODE_LINK_STATUS_GOOD);
		xdrm_object_attach(&c->base, p->crtc_id, 0);
	}
	return (0);
}

void
xdrm_device_free(struct xdrm_device *dev)
{
	unsigned i;
	uint32_t id;

	if (dev == NULL)
		return;
	if (dev->gpu != NULL)
		dev->gpu->destroy(dev);
	if (dev->vbl_timer != NULL)
		xdrm_timer_destroy(dev->vbl_timer);
	if (dev->lock != NULL) {
		xdrm_lock_lock(dev->lock);
		xdrm_run_cleanup(dev);
		/* Current states hold references to fbs and blobs. */
		for (i = 0; i < dev->nplanes; i++)
			if (dev->planes[i]->state != NULL)
				xdrm_plane_state_free(dev, dev->planes[i]->state);
		for (i = 0; i < dev->ncrtcs; i++)
			if (dev->crtcs[i]->state != NULL)
				xdrm_crtc_state_free(dev, dev->crtcs[i]->state);
		for (i = 0; i < dev->nconnectors; i++)
			xdrm_free(dev->connectors[i]->state);
		xdrm_lock_unlock(dev->lock);
	}
	if (dev->driver != NULL && dev->driver->release != NULL)
		dev->driver->release(dev);
	/* Whatever is left in the table: blobs, internal fbs, objects. */
	for (id = 1; id < dev->objs_cap; id++) {
		struct xdrm_object *o = dev->objs[id];

		if (o == NULL)
			continue;
		if (o->type == DRM_MODE_OBJECT_PROPERTY)
			xdrm_free(((struct xdrm_property *)o)->enums);
		if (o->type != DRM_MODE_OBJECT_FB)
			xdrm_free(o);
	}
	xdrm_free(dev->objs);
	if (dev->event_lock != NULL)
		xdrm_lock_destroy(dev->event_lock);
	if (dev->lock != NULL)
		xdrm_lock_destroy(dev->lock);
	xdrm_free(dev);
}

/* ── Backlight ───────────────────────────────────────────────────────── */

int
xdrm_brightness(struct xdrm_device *dev)
{

	return (dev->driver->brightness != NULL ?
	    dev->driver->brightness(dev) : -1);
}

int
xdrm_set_brightness(struct xdrm_device *dev, unsigned percent)
{

	if (dev->driver->set_brightness == NULL)
		return (ENXIO);
	return (dev->driver->set_brightness(dev, percent > 100 ? 100 :
	    percent));
}
