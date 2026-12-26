/*
 * xdrm — FreeBSD-X's DRM framework.
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The FreeBSD-X Project
 *
 * Framebuffers: ADDFB / ADDFB2 / RMFB / CLOSEFB / GETFB / GETFB2 / DIRTYFB.
 */
#include "xdrm_internal.h"

static const struct {
	uint32_t fourcc;
	unsigned cpp;
} formats[] = {
	{ DRM_FORMAT_XRGB8888, 4 }, { DRM_FORMAT_ARGB8888, 4 },
	{ DRM_FORMAT_XBGR8888, 4 }, { DRM_FORMAT_ABGR8888, 4 },
	{ DRM_FORMAT_RGBX8888, 4 }, { DRM_FORMAT_RGBA8888, 4 },
	{ DRM_FORMAT_BGRX8888, 4 }, { DRM_FORMAT_BGRA8888, 4 },
	{ DRM_FORMAT_XRGB2101010, 4 }, { DRM_FORMAT_ARGB2101010, 4 },
	{ DRM_FORMAT_XBGR2101010, 4 }, { DRM_FORMAT_ABGR2101010, 4 },
	{ DRM_FORMAT_RGB888, 3 }, { DRM_FORMAT_BGR888, 3 },
	{ DRM_FORMAT_RGB565, 2 }, { DRM_FORMAT_BGR565, 2 },
	{ DRM_FORMAT_XRGB1555, 2 }, { DRM_FORMAT_ARGB1555, 2 },
	{ DRM_FORMAT_C8, 1 },
};

unsigned
xdrm_format_cpp(uint32_t fourcc)
{
	unsigned i;

	for (i = 0; i < XDRM_ARRAY_SIZE(formats); i++)
		if (formats[i].fourcc == fourcc)
			return (formats[i].cpp);
	return (0);
}

/* Legacy ADDFB bpp/depth → fourcc (as Linux's drm_mode_legacy_fb_format). */
static uint32_t
legacy_format(uint32_t bpp, uint32_t depth)
{
	switch (bpp) {
	case 8:
		return (depth == 8 ? DRM_FORMAT_C8 : 0);
	case 16:
		return (depth == 15 ? DRM_FORMAT_XRGB1555 :
		    depth == 16 ? DRM_FORMAT_RGB565 : 0);
	case 24:
		return (depth == 24 ? DRM_FORMAT_RGB888 : 0);
	case 32:
		return (depth == 24 ? DRM_FORMAT_XRGB8888 :
		    depth == 30 ? DRM_FORMAT_XRGB2101010 :
		    depth == 32 ? DRM_FORMAT_ARGB8888 : 0);
	}
	return (0);
}

void
xdrm_fb_get(struct xdrm_framebuffer *fb)
{
	if (fb != NULL)
		fb->refcount++;
}

void
xdrm_fb_put(struct xdrm_device *dev, struct xdrm_framebuffer *fb)
{
	unsigned i;

	if (fb == NULL || --fb->refcount > 0)
		return;
	xdrm_object_unregister(dev, &fb->base);
	for (i = 0; i < fb->nplanes; i++)
		xdrm_gem_put(fb->gem[i]);
	xdrm_free(fb);
}

struct xdrm_framebuffer *
xdrm_fb_find(struct xdrm_device *dev, uint32_t id)
{
	struct xdrm_object *o = xdrm_object_find(dev, id, DRM_MODE_OBJECT_FB);

	return (o != NULL ? (struct xdrm_framebuffer *)o : NULL);
}

int
xdrm_fb_create(struct xdrm_file *f, const struct drm_mode_fb_cmd2 *r,
    bool internal, struct xdrm_framebuffer **out)
{
	struct xdrm_device *dev = f->dev;
	struct xdrm_framebuffer *fb;
	uint64_t mod;
	unsigned cpp, i;
	int error;

	if (r->flags & ~DRM_MODE_FB_MODIFIERS)
		return (EINVAL);
	cpp = xdrm_format_cpp(r->pixel_format);
	if (cpp == 0)
		return (EINVAL);
	if (r->width < dev->min_width || r->width > dev->max_width ||
	    r->height < dev->min_height || r->height > dev->max_height)
		return (EINVAL);
	mod = (r->flags & DRM_MODE_FB_MODIFIERS) ? r->modifier[0] :
	    DRM_FORMAT_MOD_LINEAR;
	if (mod != DRM_FORMAT_MOD_LINEAR &&
	    (dev->driver->fb_check == NULL || !xdrm_modifier_known(dev, mod)))
		return (EINVAL);
	/* Single-plane formats only: planes 1-3 must be unused. */
	for (i = 1; i < 4; i++)
		if (r->handles[i] != 0 || r->pitches[i] != 0 ||
		    r->offsets[i] != 0 ||
		    ((r->flags & DRM_MODE_FB_MODIFIERS) && r->modifier[i] != 0))
			return (EINVAL);
	if (r->pitches[0] < (uint64_t)r->width * cpp)
		return (EINVAL);

	fb = xdrm_zalloc(sizeof(*fb));
	if (fb == NULL)
		return (ENOMEM);
	fb->gem[0] = xdrm_gem_lookup(f, r->handles[0]);
	if (fb->gem[0] == NULL) {
		xdrm_free(fb);
		return (ENOENT);
	}
	/* The last pixel must lie inside the object. */
	if ((uint64_t)r->offsets[0] + (uint64_t)r->pitches[0] * (r->height - 1) +
	    (uint64_t)r->width * cpp > fb->gem[0]->size) {
		xdrm_gem_put(fb->gem[0]);
		xdrm_free(fb);
		return (EINVAL);
	}
	if (mod != DRM_FORMAT_MOD_LINEAR) {
		error = dev->driver->fb_check(dev, r, fb->gem[0]);
		if (error != 0) {
			xdrm_gem_put(fb->gem[0]);
			xdrm_free(fb);
			return (error);
		}
	}
	/* (The display's drivers read its pages.) */
	if (!xdrm_gem_home(fb->gem[0])) {
		xdrm_gem_put(fb->gem[0]);
		xdrm_free(fb);
		return (EIO);
	}
	/* A cursor's: there is no other time to wait. (Lets go of the lock.) */
	error = !internal ? 0 : xdrm_gpu_wait(dev, fb->gem[0]->last_batch, 0,
	    true);
	if (error != 0) {
		xdrm_gem_put(fb->gem[0]);
		xdrm_free(fb);
		return (error);
	}
	/* (This may let go of the lock.) */
	if (!internal && dev->gpu != NULL && !fb->gem[0]->wc)
		dev->gpu->scanout(f, fb->gem[0]);
	error = xdrm_object_register(dev, &fb->base, DRM_MODE_OBJECT_FB);
	if (error != 0) {
		xdrm_gem_put(fb->gem[0]);
		xdrm_free(fb);
		return (error);
	}
	fb->refcount = 1;
	fb->width = r->width;
	fb->height = r->height;
	fb->format = r->pixel_format;
	fb->flags = r->flags;
	fb->modifier = mod;
	fb->nplanes = 1;
	fb->pitches[0] = r->pitches[0];
	fb->offsets[0] = r->offsets[0];
	if (!internal) {
		fb->owner = f;
		LIST_INSERT_HEAD(&f->fbs, fb, file_link);
	}
	*out = fb;
	return (0);
}

int xdrm_ioctl_addfb2(struct xdrm_file *f, void *data);
int xdrm_ioctl_addfb(struct xdrm_file *f, void *data);
int xdrm_ioctl_rmfb(struct xdrm_file *f, void *data);
int xdrm_ioctl_closefb(struct xdrm_file *f, void *data);
int xdrm_ioctl_getfb(struct xdrm_file *f, void *data);
int xdrm_ioctl_getfb2(struct xdrm_file *f, void *data);
int xdrm_ioctl_dirtyfb(struct xdrm_file *f, void *data);

int
xdrm_ioctl_addfb2(struct xdrm_file *f, void *data)
{
	struct drm_mode_fb_cmd2 *r = data;
	struct xdrm_framebuffer *fb;
	int error;

	error = xdrm_fb_create(f, r, false, &fb);
	if (error == 0)
		r->fb_id = fb->base.id;
	return (error);
}

int
xdrm_ioctl_addfb(struct xdrm_file *f, void *data)
{
	struct drm_mode_fb_cmd *r = data;
	struct drm_mode_fb_cmd2 r2;
	struct xdrm_framebuffer *fb;
	int error;

	memset(&r2, 0, sizeof(r2));
	r2.width = r->width;
	r2.height = r->height;
	r2.pixel_format = legacy_format(r->bpp, r->depth);
	if (r2.pixel_format == 0)
		return (EINVAL);
	r2.handles[0] = r->handle;
	r2.pitches[0] = r->pitch;
	error = xdrm_fb_create(f, &r2, false, &fb);
	if (error == 0)
		r->fb_id = fb->base.id;
	return (error);
}

static struct xdrm_framebuffer *
own_fb(struct xdrm_file *f, uint32_t id)
{
	struct xdrm_framebuffer *fb = xdrm_fb_find(f->dev, id);

	return (fb != NULL && fb->owner == f ? fb : NULL);
}

static void
fb_unlink(struct xdrm_framebuffer *fb)
{
	LIST_REMOVE(fb, file_link);
	fb->owner = NULL;
}

int
xdrm_ioctl_rmfb(struct xdrm_file *f, void *data)
{
	struct xdrm_framebuffer *fb = own_fb(f, *(uint32_t *)data);

	if (fb == NULL)
		return (ENOENT);
	fb_unlink(fb);
	/* Still shown somewhere: take it off the screen first (legacy RMFB). */
	if (fb->refcount > 1)
		(void)xdrm_fb_disable_users(f->dev, fb);
	xdrm_fb_put(f->dev, fb);
	return (0);
}

int
xdrm_ioctl_closefb(struct xdrm_file *f, void *data)
{
	struct drm_mode_closefb *r = data;
	struct xdrm_framebuffer *fb;

	if (r->pad != 0)
		return (EINVAL);
	fb = own_fb(f, r->fb_id);
	if (fb == NULL)
		return (ENOENT);
	fb_unlink(fb);
	xdrm_fb_put(f->dev, fb);
	return (0);
}

/* Close: like RMFB for every framebuffer the file still has. */
void
xdrm_fb_file_release(struct xdrm_file *f)
{
	struct xdrm_framebuffer *fb;

	while ((fb = LIST_FIRST(&f->fbs)) != NULL) {
		fb_unlink(fb);
		if (fb->refcount > 1)
			(void)xdrm_fb_disable_users(f->dev, fb);
		xdrm_fb_put(f->dev, fb);
	}
}

static int
getfb_handle(struct xdrm_file *f, struct xdrm_framebuffer *fb, unsigned i,
    uint32_t *handle)
{
	/* Only the master or root may get at another client's buffers. */
	*handle = 0;
	if (!xdrm_is_master(f) && !xdrm_caller_privileged())
		return (0);
	return (xdrm_gem_handle_create(f, fb->gem[i], handle));
}

int
xdrm_ioctl_getfb(struct xdrm_file *f, void *data)
{
	struct drm_mode_fb_cmd *r = data;
	struct xdrm_framebuffer *fb = xdrm_fb_find(f->dev, r->fb_id);
	unsigned cpp;

	if (fb == NULL)
		return (ENOENT);
	cpp = xdrm_format_cpp(fb->format);
	r->width = fb->width;
	r->height = fb->height;
	r->pitch = fb->pitches[0];
	r->bpp = cpp * 8;
	r->depth = fb->format == DRM_FORMAT_ARGB8888 ? 32 :
	    fb->format == DRM_FORMAT_XRGB2101010 ? 30 :
	    fb->format == DRM_FORMAT_RGB565 ? 16 :
	    fb->format == DRM_FORMAT_XRGB1555 ? 15 :
	    cpp == 1 ? 8 : 24;
	return (getfb_handle(f, fb, 0, &r->handle));
}

int
xdrm_ioctl_getfb2(struct xdrm_file *f, void *data)
{
	struct drm_mode_fb_cmd2 *r = data;
	struct xdrm_framebuffer *fb = xdrm_fb_find(f->dev, r->fb_id);
	unsigned i;
	int error;

	if (fb == NULL)
		return (ENOENT);
	memset(r->handles, 0, sizeof(r->handles));
	memset(r->pitches, 0, sizeof(r->pitches));
	memset(r->offsets, 0, sizeof(r->offsets));
	memset(r->modifier, 0, sizeof(r->modifier));
	r->width = fb->width;
	r->height = fb->height;
	r->pixel_format = fb->format;
	r->flags = fb->flags & DRM_MODE_FB_MODIFIERS;
	for (i = 0; i < fb->nplanes; i++) {
		r->pitches[i] = fb->pitches[i];
		r->offsets[i] = fb->offsets[i];
		if (r->flags & DRM_MODE_FB_MODIFIERS)
			r->modifier[i] = fb->modifier;
		error = getfb_handle(f, fb, i, &r->handles[i]);
		if (error != 0)
			return (error);
	}
	return (0);
}

int
xdrm_ioctl_dirtyfb(struct xdrm_file *f, void *data)
{
	struct drm_mode_fb_dirty_cmd *r = data;
	struct xdrm_device *dev = f->dev;
	struct xdrm_framebuffer *fb = xdrm_fb_find(dev, r->fb_id);
	struct drm_clip_rect *clips = NULL;
	unsigned i, n;
	int error;

	if (fb == NULL)
		return (ENOENT);
	if (r->flags & ~DRM_MODE_FB_DIRTY_FLAGS)
		return (EINVAL);
	if ((r->flags & DRM_MODE_FB_DIRTY_ANNOTATE_COPY) && (r->num_clips % 2))
		return (EINVAL);
	n = r->num_clips;
	if (n > DRM_MODE_FB_DIRTY_MAX_CLIPS)
		return (EINVAL);
	if (dev->driver->dirty == NULL)
		return (0);
	if (n > 0) {
		clips = xdrm_zalloc(n * sizeof(*clips));
		if (clips == NULL)
			return (ENOMEM);
		error = xdrm_copyin(r->clips_ptr, clips, n * sizeof(*clips));
		if (error != 0) {
			xdrm_free(clips);
			return (error);
		}
		for (i = 0; i < n; i++) {
			if (clips[i].x2 > fb->width)
				clips[i].x2 = (unsigned short)fb->width;
			if (clips[i].y2 > fb->height)
				clips[i].y2 = (unsigned short)fb->height;
		}
	}
	/* Only a framebuffer that is on screen needs flushing. */
	for (i = 0; i < dev->nplanes; i++) {
		if (dev->planes[i]->state->fb == fb) {
			dev->driver->dirty(dev, fb, clips, n);
			break;
		}
	}
	xdrm_free(clips);
	return (0);
}
