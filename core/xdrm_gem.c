/*
 * xdrm — FreeBSD-X's DRM framework.
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The FreeBSD-X Project
 *
 * GEM objects in system memory, per-file handles and dumb buffers.
 */
#include "xdrm_internal.h"

#define XDRM_MAX_HANDLES	65536
#define XDRM_MAX_DUMB_SIZE	(512ull * 1024 * 1024)
#define XDRM_PAGE_SIZE		4096ull

void
xdrm_gem_get(struct xdrm_gem *g)
{
	g->refcount++;
}

void
xdrm_gem_put(struct xdrm_gem *g)
{
	if (g == NULL || --g->refcount > 0)
		return;
	if (g->gpu_priv != NULL && g->dev->gpu != NULL)
		g->dev->gpu->gem_free(g);
	LIST_REMOVE(g, link);
	g->dev->gem_bytes -= g->size;
	xdrm_mem_free(g->mem);
	xdrm_free(g);
}

/* Its pages are to be what it holds, from now on. */
bool
xdrm_gem_home(struct xdrm_gem *g)
{
	const struct xdrm_gpu *gpu = g->dev->gpu;

	return (gpu == NULL || gpu->gem_home == NULL || gpu->gem_home(g) == 0);
}

struct xdrm_mem *
xdrm_gem_mem(struct xdrm_gem *g)
{
	return (g->mem);
}

static struct xdrm_gem *
gem_alloc(struct xdrm_device *dev, uint64_t size, bool wc)
{
	struct xdrm_gem *g;

	if (size > XDRM_MAX_DUMB_SIZE)
		return (NULL);
	size = (size + XDRM_PAGE_SIZE - 1) & ~(XDRM_PAGE_SIZE - 1);
	if (size == 0 || (dev->gem_limit != 0 &&
	    dev->gem_bytes + size > dev->gem_limit))
		return (NULL);
	g = xdrm_zalloc(sizeof(*g));
	if (g == NULL)
		return (NULL);
	g->mem = xdrm_mem_alloc((size_t)size, wc, &g->kva);
	if (g->mem == NULL) {
		xdrm_free(g);
		return (NULL);
	}
	g->dev = dev;
	g->size = (size_t)size;
	g->wc = wc;
	g->id = ++dev->next_gem_id;
	dev->gem_bytes += g->size;
	g->refcount = 1;
	LIST_INSERT_HEAD(&dev->gems, g, link);
	return (g);
}

struct xdrm_gem *
xdrm_gem_lookup(struct xdrm_file *f, uint32_t handle)
{
	struct xdrm_gem *g;

	if (handle == 0 || handle > f->nhandles)
		return (NULL);
	g = f->handles[handle - 1];
	if (g != NULL)
		xdrm_gem_get(g);
	return (g);
}

int
xdrm_gem_handle_create(struct xdrm_file *f, struct xdrm_gem *g,
    uint32_t *handle)
{
	uint32_t i;

	for (i = 0; i < f->nhandles; i++)
		if (f->handles[i] == NULL)
			break;
	if (i == f->nhandles) {
		uint32_t ncap = f->nhandles ? f->nhandles * 2 : 16;
		struct xdrm_gem **n;

		if (ncap > XDRM_MAX_HANDLES)
			return (ENOSPC);
		n = xdrm_zalloc(ncap * sizeof(*n));
		if (n == NULL)
			return (ENOMEM);
		if (f->handles != NULL) {
			memcpy(n, f->handles, f->nhandles * sizeof(*n));
			xdrm_free(f->handles);
		}
		f->handles = n;
		f->nhandles = ncap;
	}
	xdrm_gem_get(g);
	f->handles[i] = g;
	*handle = i + 1;
	return (0);
}

int
xdrm_gem_create(struct xdrm_file *f, uint64_t size, bool wc,
    uint32_t *handle, uint64_t *real_size)
{
	struct xdrm_gem *g;
	int error;

	if (size == 0)
		return (EINVAL);
	g = gem_alloc(f->dev, size, wc);
	if (g == NULL)
		return (ENOMEM);
	error = xdrm_gem_handle_create(f, g, handle);
	*real_size = g->size;
	xdrm_gem_put(g);
	return (error);
}

uint64_t
xdrm_gem_mmap_offset(struct xdrm_gem *g)
{
	if (g->mmap_offset == 0) {
		g->mmap_offset = g->dev->next_mmap_offset;
		g->dev->next_mmap_offset += g->size;
	}
	return (g->mmap_offset);
}

static int
handle_delete(struct xdrm_file *f, uint32_t handle)
{
	struct xdrm_gem *g;

	if (handle == 0 || handle > f->nhandles ||
	    f->handles[handle - 1] == NULL)
		return (EINVAL);
	g = f->handles[handle - 1];
	f->handles[handle - 1] = NULL;
	if (f->dev->gpu != NULL)
		f->dev->gpu->handle_close(f, g);
	xdrm_gem_put(g);
	return (0);
}

void
xdrm_gem_file_release(struct xdrm_file *f)
{
	uint32_t i;

	for (i = 0; i < f->nhandles; i++)
		if (f->handles[i] != NULL)
			xdrm_gem_put(f->handles[i]);
	xdrm_free(f->handles);
	f->handles = NULL;
	f->nhandles = 0;
}

/* Mapping: only buffers the file holds a handle to (as Linux checks). */
struct xdrm_gem *
xdrm_gem_lookup_mmap(struct xdrm_file *f, uint64_t offset, size_t size)
{
	struct xdrm_gem *g;
	uint32_t i;

	for (i = 0; i < f->nhandles; i++) {
		g = f->handles[i];
		if (g == NULL || g->mmap_offset == 0 || g->mmap_offset != offset)
			continue;
		if (size > g->size || !xdrm_gem_home(g))
			return (NULL);
		xdrm_gem_get(g);
		return (g);
	}
	return (NULL);
}

int xdrm_ioctl_create_dumb(struct xdrm_file *f, void *data);
int xdrm_ioctl_map_dumb(struct xdrm_file *f, void *data);
int xdrm_ioctl_destroy_dumb(struct xdrm_file *f, void *data);
int xdrm_ioctl_gem_close(struct xdrm_file *f, void *data);

int
xdrm_ioctl_create_dumb(struct xdrm_file *f, void *data)
{
	struct drm_mode_create_dumb *r = data;
	struct xdrm_gem *g;
	uint64_t cpp, pitch, size;
	int error;

	if (r->flags != 0 || r->width == 0 || r->height == 0 || r->bpp == 0)
		return (EINVAL);
	if (r->width > 16384 || r->height > 16384 || r->bpp > 64)
		return (EINVAL);
	cpp = (r->bpp + 7) / 8;
	pitch = ((uint64_t)r->width * cpp + 63) & ~63ull;
	size = pitch * r->height;
	g = gem_alloc(f->dev, size, f->dev->wc_buffers);
	if (g == NULL)
		return (ENOMEM);
	error = xdrm_gem_handle_create(f, g, &r->handle);
	xdrm_gem_put(g);	/* the handle holds it now */
	if (error != 0)
		return (error);
	r->pitch = (uint32_t)pitch;
	r->size = g->size;
	return (0);
}

int
xdrm_ioctl_map_dumb(struct xdrm_file *f, void *data)
{
	struct drm_mode_map_dumb *r = data;
	struct xdrm_gem *g;

	if (r->pad != 0)
		return (EINVAL);
	g = xdrm_gem_lookup(f, r->handle);
	if (g == NULL)
		return (ENOENT);
	r->offset = xdrm_gem_mmap_offset(g);
	xdrm_gem_put(g);
	return (0);
}

int
xdrm_ioctl_destroy_dumb(struct xdrm_file *f, void *data)
{
	struct drm_mode_destroy_dumb *r = data;

	return (handle_delete(f, r->handle));
}

int
xdrm_ioctl_gem_close(struct xdrm_file *f, void *data)
{
	struct drm_gem_close *r = data;

	if (r->pad != 0)
		return (EINVAL);
	return (handle_delete(f, r->handle));
}
