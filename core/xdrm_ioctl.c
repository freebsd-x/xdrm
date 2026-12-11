/*
 * xdrm — FreeBSD-X's DRM framework.
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The FreeBSD-X Project
 *
 * The ioctl table and dispatcher, the query ioctls, master/auth, and file
 * open/close.
 */
#include "xdrm_internal.h"

#define XDRM_VERSION_MAJOR	1	/* DRM interface version (SET_VERSION) */
#define XDRM_VERSION_MINOR	4

/* ── Files ───────────────────────────────────────────────────────────── */

int
xdrm_file_open(struct xdrm_device *dev, bool render, struct xdrm_file **out)
{
	struct xdrm_file *f = xdrm_zalloc(sizeof(*f));

	if (f == NULL)
		return (ENOMEM);
	f->dev = dev;
	LIST_INIT(&f->fbs);
	LIST_INIT(&f->blobs);
	TAILQ_INIT(&f->events);
	f->event_space = XDRM_EVENT_SPACE;
	f->render = render;
	xdrm_lock_lock(dev->lock);
	if (dev->retired) {
		xdrm_lock_unlock(dev->lock);
		xdrm_free(f);
		return (ENXIO);
	}
	f->magic = dev->next_magic++;
	TAILQ_INSERT_TAIL(&dev->files, f, link);
	dev->nfiles++;
	/* As in Linux: the first opener with no master around becomes it. */
	if (dev->master == NULL && !render) {
		dev->master = f;
		f->was_master = true;
		f->authenticated = true;
	}
	xdrm_lock_unlock(dev->lock);
	*out = f;
	return (0);
}

void
xdrm_file_close(struct xdrm_file *f)
{
	struct xdrm_device *dev = f->dev;
	struct xdrm_blob *b;

	xdrm_lock_lock(dev->lock);
	xdrm_run_cleanup(dev);
	xdrm_fb_file_release(f);	/* may wait for flips (drops the lock) */
	if (dev->gpu != NULL)
		dev->gpu->file_close(f);
	while ((b = LIST_FIRST(&f->blobs)) != NULL) {
		LIST_REMOVE(b, file_link);
		b->owner = NULL;
		xdrm_blob_put(dev, b);
	}
	xdrm_gem_file_release(f);
	xdrm_syncobj_file_release(f);
	xdrm_file_events_release(f);
	if (dev->master == f) {
		dev->master = NULL;
		if (dev->driver->master_changed != NULL)
			dev->driver->master_changed(dev, false);
	}
	TAILQ_REMOVE(&dev->files, f, link);
	dev->nfiles--;
	xdrm_run_cleanup(dev);
	xdrm_lock_unlock(dev->lock);
	xdrm_free(f);
}

struct xdrm_device *
xdrm_file_device(struct xdrm_file *f)
{
	return (f->dev);
}

void **
xdrm_file_gpu_priv(struct xdrm_file *f)
{
	return (&f->gpu_priv);
}

/* ── Core ioctls ─────────────────────────────────────────────────────── */

static int
copy_string(uint64_t uptr, __kernel_size_t *ulen, const char *s)
{
	size_t len = strlen(s), n = len < *ulen ? len : *ulen;
	int error = 0;

	if (n > 0 && uptr != 0)
		error = xdrm_copyout(s, uptr, n);
	*ulen = len;
	return (error);
}

static int
ioctl_version(struct xdrm_file *f, void *data)
{
	struct drm_version *v = data;
	const struct xdrm_driver *d = f->dev->driver;
	const struct xdrm_gpu *gpu = f->dev->gpu;
	int error;

	v->version_major = gpu != NULL ? gpu->major : d->major;
	v->version_minor = gpu != NULL ? gpu->minor : d->minor;
	v->version_patchlevel = d->patchlevel;
	error = copy_string((uint64_t)(uintptr_t)v->name, &v->name_len,
	    gpu != NULL ? gpu->name : d->name);
	if (error == 0)
		error = copy_string((uint64_t)(uintptr_t)v->date, &v->date_len,
		    d->date);
	if (error == 0)
		error = copy_string((uint64_t)(uintptr_t)v->desc, &v->desc_len,
		    d->desc);
	return (error);
}

static int
ioctl_get_unique(struct xdrm_file *f, void *data)
{
	struct drm_unique *u = data;
	char buf[64];

	if (f->dev->busid[0] != '\0')
		strlcpy(buf, f->dev->busid, sizeof(buf));
	else
		snprintf(buf, sizeof(buf), "platform:%s", f->dev->driver->name);
	return (copy_string((uint64_t)(uintptr_t)u->unique, &u->unique_len, buf));
}

static int
ioctl_set_version(struct xdrm_file *f, void *data)
{
	struct drm_set_version *sv = data;
	const struct xdrm_gpu *gpu = f->dev->gpu;
	int major = gpu != NULL ? gpu->major : f->dev->driver->major;

	if (sv->drm_di_major != -1 && (sv->drm_di_major != XDRM_VERSION_MAJOR ||
	    sv->drm_di_minor < 0 || sv->drm_di_minor > XDRM_VERSION_MINOR))
		return (EINVAL);
	if (sv->drm_dd_major != -1 && sv->drm_dd_major != major)
		return (EINVAL);
	sv->drm_di_major = XDRM_VERSION_MAJOR;
	sv->drm_di_minor = XDRM_VERSION_MINOR;
	sv->drm_dd_major = major;
	sv->drm_dd_minor = gpu != NULL ? gpu->minor : f->dev->driver->minor;
	return (0);
}

static int
ioctl_get_cap(struct xdrm_file *f, void *data)
{
	struct drm_get_cap *c = data;
	struct xdrm_device *dev = f->dev;

	switch (c->capability) {
	case DRM_CAP_DUMB_BUFFER:		c->value = 1; break;
	case DRM_CAP_DUMB_PREFERRED_DEPTH:	c->value = dev->preferred_depth; break;
	case DRM_CAP_DUMB_PREFER_SHADOW:	c->value = 0; break;
	/* Only where there is something to share with. */
	case DRM_CAP_PRIME:
		c->value = dev->gpu == NULL ? 0 :
		    DRM_PRIME_CAP_IMPORT | DRM_PRIME_CAP_EXPORT;
		break;
	case DRM_CAP_TIMESTAMP_MONOTONIC:	c->value = 1; break;
	case DRM_CAP_ASYNC_PAGE_FLIP:		c->value = 0; break;
	case DRM_CAP_ATOMIC_ASYNC_PAGE_FLIP:	c->value = 0; break;
	case DRM_CAP_CURSOR_WIDTH:		c->value = dev->cursor_width; break;
	case DRM_CAP_CURSOR_HEIGHT:		c->value = dev->cursor_height; break;
	case DRM_CAP_ADDFB2_MODIFIERS:		c->value = 1; break;
	case DRM_CAP_PAGE_FLIP_TARGET:		c->value = 0; break;
	case DRM_CAP_CRTC_IN_VBLANK_EVENT:	c->value = 1; break;
	case DRM_CAP_SYNCOBJ:			c->value = 1; break;
	case DRM_CAP_SYNCOBJ_TIMELINE:		c->value = 1; break;
	case DRM_CAP_VBLANK_HIGH_CRTC:		c->value = 1; break;
	default:
		return (EINVAL);
	}
	return (0);
}

static int
ioctl_set_client_cap(struct xdrm_file *f, void *data)
{
	struct drm_set_client_cap *c = data;

	if (c->value > 1)
		return (EINVAL);
	switch (c->capability) {
	case DRM_CLIENT_CAP_STEREO_3D:
		f->stereo = c->value;
		break;
	case DRM_CLIENT_CAP_UNIVERSAL_PLANES:
		f->universal_planes = c->value;
		break;
	case DRM_CLIENT_CAP_ATOMIC:
		f->atomic = c->value;
		if (c->value) {
			f->universal_planes = true;
			f->aspect_ratio = true;
		}
		break;
	case DRM_CLIENT_CAP_ASPECT_RATIO:
		f->aspect_ratio = c->value;
		break;
	case DRM_CLIENT_CAP_WRITEBACK_CONNECTORS:
		if (!f->atomic)
			return (EINVAL);
		f->writeback = c->value;
		break;
	case DRM_CLIENT_CAP_CURSOR_PLANE_HOTSPOT:
		if (!f->atomic)
			return (EINVAL);
		f->cursor_hotspot = c->value;
		break;
	default:
		return (EINVAL);
	}
	return (0);
}

static int
ioctl_set_master(struct xdrm_file *f, void *data)
{
	struct xdrm_device *dev = f->dev;

	(void)data;
	if (dev->master == f)
		return (0);
	if (dev->master != NULL)
		return (EBUSY);
	/* Linux: root, or a file that has been master before. */
	if (!f->was_master && !xdrm_caller_privileged())
		return (EACCES);
	dev->master = f;
	f->was_master = true;
	f->authenticated = true;
	if (dev->driver->master_changed != NULL)
		dev->driver->master_changed(dev, true);
	return (0);
}

static int
ioctl_drop_master(struct xdrm_file *f, void *data)
{
	struct xdrm_device *dev = f->dev;

	(void)data;
	if (dev->master != f)
		return (EINVAL);
	dev->master = NULL;
	if (dev->driver->master_changed != NULL)
		dev->driver->master_changed(dev, false);
	return (0);
}

static int
ioctl_get_magic(struct xdrm_file *f, void *data)
{
	((struct drm_auth *)data)->magic = f->magic;
	return (0);
}

static int
ioctl_auth_magic(struct xdrm_file *f, void *data)
{
	struct drm_auth *a = data;
	struct xdrm_file *o;

	TAILQ_FOREACH(o, &f->dev->files, link) {
		if (o->magic == a->magic) {
			o->authenticated = true;
			return (0);
		}
	}
	return (EINVAL);
}

static int
ioctl_modeset_ctl(struct xdrm_file *f, void *data)
{
	(void)f;
	(void)data;
	return (0);	/* legacy, a no-op in Linux too */
}

/* ── Mode queries ────────────────────────────────────────────────────── */

static int
ioctl_getresources(struct xdrm_file *f, void *data)
{
	struct drm_mode_card_res *r = data;
	struct xdrm_device *dev = f->dev;
	struct xdrm_framebuffer *fb;
	uint32_t ids[64], n;
	int error;
	unsigned i;

	n = 0;
	LIST_FOREACH(fb, &f->fbs, file_link)
		n++;
	if (n > 0 && r->count_fbs > 0) {
		uint32_t *fids = xdrm_zalloc(n * sizeof(uint32_t)), k = 0;

		if (fids == NULL)
			return (ENOMEM);
		LIST_FOREACH(fb, &f->fbs, file_link)
			fids[k++] = fb->base.id;
		error = xdrm_copy_ids(r->fb_id_ptr, r->count_fbs, fids, n);
		xdrm_free(fids);
		if (error != 0)
			return (error);
	}
	r->count_fbs = n;

	for (i = 0; i < dev->ncrtcs; i++)
		ids[i] = dev->crtcs[i]->base.id;
	error = xdrm_copy_ids(r->crtc_id_ptr, r->count_crtcs, ids, dev->ncrtcs);
	if (error != 0)
		return (error);
	r->count_crtcs = dev->ncrtcs;

	for (i = 0; i < dev->nencoders; i++)
		ids[i] = dev->encoders[i]->base.id;
	error = xdrm_copy_ids(r->encoder_id_ptr, r->count_encoders, ids,
	    dev->nencoders);
	if (error != 0)
		return (error);
	r->count_encoders = dev->nencoders;

	for (i = 0; i < dev->nconnectors; i++)
		ids[i] = dev->connectors[i]->base.id;
	error = xdrm_copy_ids(r->connector_id_ptr, r->count_connectors, ids,
	    dev->nconnectors);
	if (error != 0)
		return (error);
	r->count_connectors = dev->nconnectors;

	r->min_width = dev->min_width;
	r->min_height = dev->min_height;
	r->max_width = dev->max_width;
	r->max_height = dev->max_height;
	return (0);
}

static struct xdrm_object *
find(struct xdrm_device *dev, uint32_t id, uint32_t type)
{
	return (xdrm_object_find(dev, id, type));
}

static int
ioctl_getcrtc(struct xdrm_file *f, void *data)
{
	struct drm_mode_crtc *r = data;
	struct xdrm_crtc *c = (struct xdrm_crtc *)find(f->dev, r->crtc_id,
	    DRM_MODE_OBJECT_CRTC);
	struct xdrm_plane_state *ps;

	if (c == NULL)
		return (ENOENT);
	r->gamma_size = c->gamma_size;
	r->fb_id = 0;
	r->x = r->y = 0;
	ps = c->primary ? c->primary->state : NULL;
	if (ps != NULL && ps->crtc == c && ps->fb != NULL) {
		r->fb_id = ps->fb->base.id;
		r->x = ps->src_x >> 16;
		r->y = ps->src_y >> 16;
	}
	if (c->state->enable) {
		r->mode = c->state->mode;
		r->mode_valid = 1;
	} else {
		memset(&r->mode, 0, sizeof(r->mode));
		r->mode_valid = 0;
	}
	return (0);
}

static int
ioctl_getencoder(struct xdrm_file *f, void *data)
{
	struct drm_mode_get_encoder *r = data;
	struct xdrm_device *dev = f->dev;
	struct xdrm_encoder *e = (struct xdrm_encoder *)find(dev, r->encoder_id,
	    DRM_MODE_OBJECT_ENCODER);
	unsigned i;

	if (e == NULL)
		return (ENOENT);
	r->encoder_type = e->type;
	r->possible_crtcs = e->possible_crtcs;
	r->possible_clones = e->possible_clones;
	r->crtc_id = 0;
	/* The CRTC of a connector this encoder drives. */
	for (i = 0; i < dev->nconnectors; i++) {
		struct xdrm_connector *c = dev->connectors[i];

		if ((c->possible_encoders & (1u << e->index)) &&
		    c->state->crtc != NULL &&
		    (e->possible_crtcs & (1u << c->state->crtc->index)))
			r->crtc_id = c->state->crtc->base.id;
	}
	return (0);
}

/* Shared by GETCONNECTOR and OBJ_GETPROPERTIES. */
static int
copy_props(struct xdrm_file *f, struct xdrm_object *o, uint64_t props_ptr,
    uint64_t values_ptr, uint32_t *count)
{
	uint32_t ids[XDRM_MAX_OBJ_PROPS];
	uint64_t vals[XDRM_MAX_OBJ_PROPS];
	uint32_t n = 0, c;
	unsigned i;
	int error = 0;

	for (i = 0; i < o->nprops; i++) {
		if ((o->props[i]->flags & DRM_MODE_PROP_ATOMIC) && !f->atomic)
			continue;
		ids[n] = o->props[i]->base.id;
		vals[n] = xdrm_object_prop_value(f->dev, o, i);
		n++;
	}
	c = n < *count ? n : *count;
	if (c > 0) {
		error = xdrm_copyout(ids, props_ptr, c * sizeof(uint32_t));
		if (error == 0)
			error = xdrm_copyout(vals, values_ptr,
			    c * sizeof(uint64_t));
	}
	*count = n;
	return (error);
}

static int
ioctl_getconnector(struct xdrm_file *f, void *data)
{
	struct drm_mode_get_connector *r = data;
	struct xdrm_device *dev = f->dev;
	struct xdrm_connector *c = (struct xdrm_connector *)find(dev,
	    r->connector_id, DRM_MODE_OBJECT_CONNECTOR);
	uint32_t enc[XDRM_MAX_ENCODERS], ne = 0;
	unsigned i;
	int error;

	if (c == NULL)
		return (ENOENT);
	/* count_modes == 0 asks for a probe, as in Linux. */
	if (r->count_modes == 0 && dev->driver->probe != NULL)
		dev->driver->probe(dev, c);

	for (i = 0; i < dev->nencoders; i++)
		if (c->possible_encoders & (1u << i))
			enc[ne++] = dev->encoders[i]->base.id;
	error = xdrm_copy_ids(r->encoders_ptr, r->count_encoders, enc, ne);
	if (error != 0)
		return (error);
	r->count_encoders = ne;

	r->encoder_id = 0;
	if (c->state->crtc != NULL)
		for (i = 0; i < dev->nencoders; i++)
			if ((c->possible_encoders & (1u << i)) &&
			    (dev->encoders[i]->possible_crtcs &
			    (1u << c->state->crtc->index))) {
				r->encoder_id = dev->encoders[i]->base.id;
				break;
			}
	r->connector_type = c->type;
	r->connector_type_id = c->type_id;
	r->connection = c->status;
	r->mm_width = c->mm_width;
	r->mm_height = c->mm_height;
	r->subpixel = c->subpixel ? c->subpixel : XDRM_SUBPIXEL_UNKNOWN;

	if (r->count_modes >= c->nmodes && c->nmodes > 0) {
		struct drm_mode_modeinfo m[XDRM_MAX_MODES];

		for (i = 0; i < c->nmodes; i++) {
			m[i] = c->modes[i];
			if (!f->aspect_ratio)
				m[i].flags &= ~DRM_MODE_FLAG_PIC_AR_MASK;
		}
		error = xdrm_copyout(m, r->modes_ptr,
		    c->nmodes * sizeof(m[0]));
		if (error != 0)
			return (error);
	}
	r->count_modes = c->nmodes;
	return (copy_props(f, &c->base, r->props_ptr, r->prop_values_ptr,
	    &r->count_props));
}

static int
ioctl_getplaneresources(struct xdrm_file *f, void *data)
{
	struct drm_mode_get_plane_res *r = data;
	struct xdrm_device *dev = f->dev;
	uint32_t ids[XDRM_MAX_PLANES], n = 0;
	unsigned i;
	int error;

	for (i = 0; i < dev->nplanes; i++) {
		if (dev->planes[i]->type != DRM_PLANE_TYPE_OVERLAY &&
		    !f->universal_planes)
			continue;
		ids[n++] = dev->planes[i]->base.id;
	}
	error = xdrm_copy_ids(r->plane_id_ptr, r->count_planes, ids, n);
	r->count_planes = n;
	return (error);
}

static int
ioctl_getplane(struct xdrm_file *f, void *data)
{
	struct drm_mode_get_plane *r = data;
	struct xdrm_plane *p = (struct xdrm_plane *)find(f->dev, r->plane_id,
	    DRM_MODE_OBJECT_PLANE);
	int error = 0;

	if (p == NULL)
		return (ENOENT);
	r->crtc_id = p->state->crtc ? p->state->crtc->base.id : 0;
	r->fb_id = p->state->fb ? p->state->fb->base.id : 0;
	r->possible_crtcs = p->possible_crtcs;
	r->gamma_size = 0;
	if (r->count_format_types >= p->nformats && p->nformats > 0)
		error = xdrm_copyout(p->formats, r->format_type_ptr,
		    p->nformats * sizeof(uint32_t));
	r->count_format_types = p->nformats;
	return (error);
}

static int
ioctl_getproperty(struct xdrm_file *f, void *data)
{
	struct drm_mode_get_property *r = data;
	struct xdrm_property *p = (struct xdrm_property *)find(f->dev,
	    r->prop_id, DRM_MODE_OBJECT_PROPERTY);
	uint64_t vals[XDRM_MAX_OBJ_PROPS];
	uint32_t nv = 0, ne = 0, c;
	unsigned i;
	int error = 0;

	if (p == NULL)
		return (ENOENT);
	strlcpy(r->name, p->name, sizeof(r->name));
	r->flags = p->flags;
	if (p->flags & (DRM_MODE_PROP_RANGE | DRM_MODE_PROP_SIGNED_RANGE)) {
		vals[0] = p->min;
		vals[1] = p->max;
		nv = 2;
	} else if (p->flags & DRM_MODE_PROP_OBJECT) {
		vals[0] = p->object_type;
		nv = 1;
	} else if (p->flags & (DRM_MODE_PROP_ENUM | DRM_MODE_PROP_BITMASK)) {
		for (i = 0; i < p->nenums && i < XDRM_MAX_OBJ_PROPS; i++)
			vals[i] = p->enums[i].value;
		nv = ne = i;
	}
	/* RANGE/SIGNED_RANGE share bits with the extended type: recheck. */
	if ((p->flags & DRM_MODE_PROP_EXTENDED_TYPE) == DRM_MODE_PROP_SIGNED_RANGE) {
		vals[0] = p->min;
		vals[1] = p->max;
		nv = 2;
		ne = 0;
	} else if ((p->flags & DRM_MODE_PROP_EXTENDED_TYPE) ==
	    DRM_MODE_PROP_OBJECT) {
		vals[0] = p->object_type;
		nv = 1;
		ne = 0;
	}
	c = nv < r->count_values ? nv : r->count_values;
	if (c > 0)
		error = xdrm_copyout(vals, r->values_ptr, c * sizeof(uint64_t));
	r->count_values = nv;
	if (error == 0) {
		c = ne < r->count_enum_blobs ? ne : r->count_enum_blobs;
		for (i = 0; i < c && error == 0; i++) {
			struct drm_mode_property_enum e;

			memset(&e, 0, sizeof(e));
			e.value = p->enums[i].value;
			strlcpy(e.name, p->enums[i].name, sizeof(e.name));
			error = xdrm_copyout(&e, r->enum_blob_ptr +
			    i * sizeof(e), sizeof(e));
		}
		r->count_enum_blobs = ne;
	}
	return (error);
}

static int
ioctl_getpropblob(struct xdrm_file *f, void *data)
{
	struct drm_mode_get_blob *r = data;
	struct xdrm_blob *b = xdrm_blob_find(f->dev, r->blob_id);
	int error = 0;

	if (b == NULL)
		return (ENOENT);
	if (r->length >= b->length && b->length > 0)
		error = xdrm_copyout(b->data, r->data, b->length);
	r->length = (uint32_t)b->length;
	return (error);
}

static int
ioctl_createpropblob(struct xdrm_file *f, void *data)
{
	struct drm_mode_create_blob *r = data;
	struct xdrm_blob *b;
	int error;

	if (r->length == 0 || r->length > XDRM_MAX_BLOB_SIZE)
		return (EINVAL);
	b = xdrm_blob_create(f->dev, NULL, r->length);
	if (b == NULL)
		return (ENOMEM);
	error = xdrm_copyin(r->data, b->data, r->length);
	if (error != 0) {
		xdrm_blob_put(f->dev, b);
		return (error);
	}
	b->owner = f;
	LIST_INSERT_HEAD(&f->blobs, b, file_link);
	r->blob_id = b->base.id;
	return (0);
}

static int
ioctl_destroypropblob(struct xdrm_file *f, void *data)
{
	struct drm_mode_destroy_blob *r = data;
	struct xdrm_blob *b = xdrm_blob_find(f->dev, r->blob_id);

	if (b == NULL)
		return (ENOENT);
	if (b->owner != f)
		return (EPERM);
	LIST_REMOVE(b, file_link);
	b->owner = NULL;
	xdrm_blob_put(f->dev, b);
	return (0);
}

static int
ioctl_obj_getproperties(struct xdrm_file *f, void *data)
{
	struct drm_mode_obj_get_properties *r = data;
	struct xdrm_object *o = find(f->dev, r->obj_id, r->obj_type);

	if (o == NULL || (o->type != DRM_MODE_OBJECT_CRTC &&
	    o->type != DRM_MODE_OBJECT_PLANE &&
	    o->type != DRM_MODE_OBJECT_CONNECTOR))
		return (ENOENT);
	return (copy_props(f, o, r->props_ptr, r->prop_values_ptr,
	    &r->count_props));
}

static int
ioctl_getgamma(struct xdrm_file *f, void *data)
{
	struct drm_mode_crtc_lut *r = data;
	struct xdrm_crtc *c = (struct xdrm_crtc *)find(f->dev, r->crtc_id,
	    DRM_MODE_OBJECT_CRTC);

	if (c == NULL)
		return (ENOENT);
	if (c->gamma_size == 0 || r->gamma_size != c->gamma_size)
		return (EINVAL);
	return (EOPNOTSUPP);
}

static int
ioctl_not_supported(struct xdrm_file *f, void *data)
{
	(void)f;
	(void)data;
	return (EOPNOTSUPP);
}

/* ── Table and dispatch ──────────────────────────────────────────────── */

int xdrm_ioctl_addfb(struct xdrm_file *, void *);
int xdrm_ioctl_addfb2(struct xdrm_file *, void *);
int xdrm_ioctl_rmfb(struct xdrm_file *, void *);
int xdrm_ioctl_closefb(struct xdrm_file *, void *);
int xdrm_ioctl_getfb(struct xdrm_file *, void *);
int xdrm_ioctl_getfb2(struct xdrm_file *, void *);
int xdrm_ioctl_dirtyfb(struct xdrm_file *, void *);
int xdrm_ioctl_create_dumb(struct xdrm_file *, void *);
int xdrm_ioctl_map_dumb(struct xdrm_file *, void *);
int xdrm_ioctl_destroy_dumb(struct xdrm_file *, void *);
int xdrm_ioctl_gem_close(struct xdrm_file *, void *);
int xdrm_ioctl_atomic(struct xdrm_file *, void *);
int xdrm_ioctl_setcrtc(struct xdrm_file *, void *);
int xdrm_ioctl_page_flip(struct xdrm_file *, void *);
int xdrm_ioctl_setplane(struct xdrm_file *, void *);
int xdrm_ioctl_cursor(struct xdrm_file *, void *);
int xdrm_ioctl_cursor2(struct xdrm_file *, void *);
int xdrm_ioctl_obj_setproperty(struct xdrm_file *, void *);
int xdrm_ioctl_conn_setproperty(struct xdrm_file *, void *);

#define F_MASTER	XDRM_IOCTL_MASTER
#define F_AUTH		XDRM_IOCTL_AUTH
#define F_RENDER	XDRM_IOCTL_RENDER
#define F_SHOWS		(XDRM_IOCTL_MASTER | XDRM_IOCTL_SHOWS)

#define IOCTL(c, fl, f) { c, fl, f, #c }

static const struct xdrm_ioctl_desc ioctls[] = {
	IOCTL(DRM_IOCTL_VERSION, F_RENDER, ioctl_version),
	IOCTL(DRM_IOCTL_GET_UNIQUE, 0, ioctl_get_unique),
	IOCTL(DRM_IOCTL_GET_MAGIC, 0, ioctl_get_magic),
	IOCTL(DRM_IOCTL_SET_VERSION, F_MASTER, ioctl_set_version),
	IOCTL(DRM_IOCTL_MODESET_CTL, 0, ioctl_modeset_ctl),
	IOCTL(DRM_IOCTL_GEM_CLOSE, F_RENDER, xdrm_ioctl_gem_close),
	IOCTL(DRM_IOCTL_GEM_FLINK, F_AUTH, ioctl_not_supported),
	IOCTL(DRM_IOCTL_GEM_OPEN, F_AUTH, ioctl_not_supported),
	IOCTL(DRM_IOCTL_GET_CAP, F_RENDER, ioctl_get_cap),
	IOCTL(DRM_IOCTL_SET_CLIENT_CAP, 0, ioctl_set_client_cap),
	IOCTL(DRM_IOCTL_AUTH_MAGIC, F_AUTH | F_MASTER, ioctl_auth_magic),
	IOCTL(DRM_IOCTL_SET_MASTER, 0, ioctl_set_master),
	IOCTL(DRM_IOCTL_DROP_MASTER, 0, ioctl_drop_master),
	IOCTL(DRM_IOCTL_PRIME_HANDLE_TO_FD, F_RENDER, xdrm_ioctl_prime_to_fd),
	IOCTL(DRM_IOCTL_PRIME_FD_TO_HANDLE, F_RENDER, xdrm_ioctl_prime_from_fd),
	IOCTL(DRM_IOCTL_SYNCOBJ_CREATE, F_RENDER, xdrm_ioctl_syncobj_create),
	IOCTL(DRM_IOCTL_SYNCOBJ_DESTROY, F_RENDER, xdrm_ioctl_syncobj_destroy),
	IOCTL(DRM_IOCTL_SYNCOBJ_HANDLE_TO_FD, F_RENDER, xdrm_ioctl_syncobj_to_fd),
	IOCTL(DRM_IOCTL_SYNCOBJ_FD_TO_HANDLE, F_RENDER, xdrm_ioctl_syncobj_from_fd),
	IOCTL(DRM_IOCTL_SYNCOBJ_WAIT, F_RENDER, xdrm_ioctl_syncobj_wait),
	IOCTL(DRM_IOCTL_SYNCOBJ_TIMELINE_WAIT, F_RENDER, xdrm_ioctl_syncobj_timeline_wait),
	IOCTL(DRM_IOCTL_SYNCOBJ_RESET, F_RENDER, xdrm_ioctl_syncobj_reset),
	IOCTL(DRM_IOCTL_SYNCOBJ_SIGNAL, F_RENDER, xdrm_ioctl_syncobj_signal),
	IOCTL(DRM_IOCTL_SYNCOBJ_TIMELINE_SIGNAL, F_RENDER, xdrm_ioctl_syncobj_timeline_signal),
	IOCTL(DRM_IOCTL_SYNCOBJ_QUERY, F_RENDER, xdrm_ioctl_syncobj_query),
	IOCTL(DRM_IOCTL_SYNCOBJ_TRANSFER, F_RENDER, xdrm_ioctl_syncobj_transfer),
	IOCTL(DRM_IOCTL_WAIT_VBLANK, 0, xdrm_ioctl_wait_vblank),
	IOCTL(DRM_IOCTL_CRTC_GET_SEQUENCE, 0, xdrm_ioctl_get_sequence),
	IOCTL(DRM_IOCTL_CRTC_QUEUE_SEQUENCE, 0, xdrm_ioctl_queue_sequence),
	IOCTL(DRM_IOCTL_MODE_GETRESOURCES, 0, ioctl_getresources),
	IOCTL(DRM_IOCTL_MODE_GETCRTC, 0, ioctl_getcrtc),
	IOCTL(DRM_IOCTL_MODE_SETCRTC, F_SHOWS, xdrm_ioctl_setcrtc),
	IOCTL(DRM_IOCTL_MODE_CURSOR, F_MASTER, xdrm_ioctl_cursor),
	IOCTL(DRM_IOCTL_MODE_GETGAMMA, 0, ioctl_getgamma),
	IOCTL(DRM_IOCTL_MODE_SETGAMMA, F_MASTER, ioctl_getgamma),
	IOCTL(DRM_IOCTL_MODE_GETENCODER, 0, ioctl_getencoder),
	IOCTL(DRM_IOCTL_MODE_GETCONNECTOR, 0, ioctl_getconnector),
	IOCTL(DRM_IOCTL_MODE_GETPROPERTY, 0, ioctl_getproperty),
	IOCTL(DRM_IOCTL_MODE_SETPROPERTY, F_MASTER, xdrm_ioctl_conn_setproperty),
	IOCTL(DRM_IOCTL_MODE_GETPROPBLOB, 0, ioctl_getpropblob),
	IOCTL(DRM_IOCTL_MODE_GETFB, 0, xdrm_ioctl_getfb),
	IOCTL(DRM_IOCTL_MODE_ADDFB, 0, xdrm_ioctl_addfb),
	IOCTL(DRM_IOCTL_MODE_RMFB, 0, xdrm_ioctl_rmfb),
	IOCTL(DRM_IOCTL_MODE_PAGE_FLIP, F_SHOWS, xdrm_ioctl_page_flip),
	IOCTL(DRM_IOCTL_MODE_DIRTYFB, F_SHOWS, xdrm_ioctl_dirtyfb),
	IOCTL(DRM_IOCTL_MODE_CREATE_DUMB, 0, xdrm_ioctl_create_dumb),
	IOCTL(DRM_IOCTL_MODE_MAP_DUMB, 0, xdrm_ioctl_map_dumb),
	IOCTL(DRM_IOCTL_MODE_DESTROY_DUMB, 0, xdrm_ioctl_destroy_dumb),
	IOCTL(DRM_IOCTL_MODE_GETPLANERESOURCES, 0, ioctl_getplaneresources),
	IOCTL(DRM_IOCTL_MODE_GETPLANE, 0, ioctl_getplane),
	IOCTL(DRM_IOCTL_MODE_SETPLANE, F_SHOWS, xdrm_ioctl_setplane),
	IOCTL(DRM_IOCTL_MODE_ADDFB2, 0, xdrm_ioctl_addfb2),
	IOCTL(DRM_IOCTL_MODE_OBJ_GETPROPERTIES, 0, ioctl_obj_getproperties),
	IOCTL(DRM_IOCTL_MODE_OBJ_SETPROPERTY, F_SHOWS, xdrm_ioctl_obj_setproperty),
	IOCTL(DRM_IOCTL_MODE_CURSOR2, F_MASTER, xdrm_ioctl_cursor2),
	IOCTL(DRM_IOCTL_MODE_ATOMIC, F_SHOWS, xdrm_ioctl_atomic),
	IOCTL(DRM_IOCTL_MODE_CREATEPROPBLOB, 0, ioctl_createpropblob),
	IOCTL(DRM_IOCTL_MODE_DESTROYPROPBLOB, 0, ioctl_destroypropblob),
	IOCTL(DRM_IOCTL_MODE_GETFB2, 0, xdrm_ioctl_getfb2),
	IOCTL(DRM_IOCTL_MODE_CLOSEFB, 0, xdrm_ioctl_closefb),
};

/* The GPU is done with all the file may show. */
static int
drawn(struct xdrm_file *f)
{
	struct xdrm_framebuffer *fb;
	uint64_t last = 0;

	LIST_FOREACH(fb, &f->fbs, file_link)
		if (fb->gem[0] != NULL && fb->gem[0]->last_batch > last)
			last = fb->gem[0]->last_batch;
	return (xdrm_gpu_wait(f->dev, last, 0, true));
}

/* Big enough for every argument struct in the table. */
#define XDRM_IOCTL_BUF	256

int
xdrm_ioctl(struct xdrm_file *f, unsigned long cmd, void *data)
{
	struct xdrm_device *dev = f->dev;
	const struct xdrm_ioctl_desc *d = NULL;
	uint64_t kbuf[XDRM_IOCTL_BUF / 8];
	size_t usize = IOCPARM_LEN(cmd), ksize;
	unsigned i;
	int error;

	if (IOCGROUP(cmd) != DRM_IOCTL_BASE)
		return (ENOTTY);
	/* Match on the number; older or newer struct sizes are handled as
	 * Linux does: zero-extend what userspace did not send, drop what we
	 * do not know. */
	for (i = 0; i < XDRM_ARRAY_SIZE(ioctls); i++)
		if ((ioctls[i].cmd & 0xff) == (cmd & 0xff)) {
			d = &ioctls[i];
			break;
		}
	if (d == NULL && dev->gpu != NULL)
		for (i = 0; i < dev->gpu->nioctls; i++)
			if ((dev->gpu->ioctls[i].cmd & 0xff) == (cmd & 0xff)) {
				d = &dev->gpu->ioctls[i];
				break;
			}
	if (d == NULL)
		return (EINVAL);
	ksize = IOCPARM_LEN(d->cmd);
	if (ksize > sizeof(kbuf))
		return (EINVAL);
	memset(kbuf, 0, sizeof(kbuf));
	if (cmd & IOC_IN)
		memcpy(kbuf, data, usize < ksize ? usize : ksize);

	xdrm_lock_lock(dev->lock);
	xdrm_run_cleanup(dev);
	/* (First: the lock is let go of meanwhile.) */
	error = (d->flags & XDRM_IOCTL_SHOWS) && xdrm_is_master(f) ?
	    drawn(f) : 0;
	if (error != 0)
		;
	else if (f->render && !(d->flags & F_RENDER))
		error = EACCES;
	else if ((d->flags & F_MASTER) && !xdrm_is_master(f))
		error = EACCES;
	else if ((d->flags & F_AUTH) && !f->authenticated &&
	    !xdrm_caller_privileged())
		error = EACCES;
	else
		error = d->fn(f, kbuf);
	xdrm_lock_unlock(dev->lock);

	if (error == 0 && (cmd & IOC_OUT))
		memcpy(data, kbuf, usize < ksize ? usize : ksize);
	return (error);
}
