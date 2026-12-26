/*
 * xdrm_radeon — the 3D engine, for userland: the radeon driver's ioctls.
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The FreeBSD-X Project
 *
 * Buffers, as Mesa's r600 driver uses them on a card without an address space
 * for each program. What a program asks for ("video memory", "the machine's")
 * is only a wish, as with Linux: the driver puts a buffer where it can be.
 *
 * One that a program maps, passes on or shows on the screen stays in the
 * machine's memory from then on: nothing moves under a mapping. Mesa maps
 * what it fills or reads with the CPU; what it draws to and most textures it
 * fills by copying from another, and those are the ones for video memory.
 *
 * All of it runs under dev->lock, moves too.
 */
#include "xr_gem.h"

#include <drm/radeon_drm.h>

#define PAGE		4096ull
#define DOMAINS		(RADEON_GEM_DOMAIN_CPU | RADEON_GEM_DOMAIN_GTT | \
			    RADEON_GEM_DOMAIN_VRAM)
#define ALIGN_MAX	(1ull << 20)

struct gpu {
	struct xr_mem mem;
	uint64_t first, end;		/* of video memory, for buffers */
	unsigned bus_bits;
};

struct buffer {
	struct xr_buf b;
	uint32_t domain;		/* asked for */
};

static struct gpu *
gpu_of(struct xdrm_device *dev)
{

	return (dev->gpu_priv);
}

struct xr_mem *
xr_gem_mem(struct xdrm_device *dev)
{

	return (&gpu_of(dev)->mem);
}

/* The driver's part of a buffer. Made when first needed: a "dumb" one has
 * none until a program draws with it. */
static struct buffer *
part_of(struct xdrm_gem *g)
{
	struct buffer *p = g->gpu_priv;

	if (p != NULL)
		return (p);
	p = xdrm_zalloc(sizeof(*p));
	if (p == NULL)
		return (NULL);
	p->b.size = g->size;
	p->b.align = PAGE;
	p->b.pages = xdrm_gem_mem(g);
	p->b.at_home = g->wc;		/* (the CPU's, by its kind) */
	p->domain = RADEON_GEM_DOMAIN_GTT;
	g->gpu_priv = p;
	return (p);
}

struct xr_buf *
xr_gem_buf(struct xdrm_gem *g)
{
	struct buffer *p = part_of(g);

	return (p != NULL ? &p->b : NULL);
}

int
xr_gem_place(struct xdrm_gem *g, bool card, uint64_t *at)
{
	struct buffer *p = part_of(g);

	if (p == NULL)
		return (ENOMEM);
	return (xr_mem_place(&gpu_of(g->dev)->mem, &p->b, card, at));
}

/* ── What the core asks ──────────────────────────────────────────────── */

static void
gem_free(struct xdrm_gem *g)
{
	struct buffer *p = g->gpu_priv;

	xr_mem_forget(&gpu_of(g->dev)->mem, &p->b);
	g->gpu_priv = NULL;
	xdrm_free(p);
}

static int
gem_home(struct xdrm_gem *g)
{
	struct buffer *p = part_of(g);
	int error;

	if (p == NULL)
		return (ENOMEM);
	if (p->b.at_home)
		return (0);
	/* (Not waited for if it is home already: the CPU and the card may
	 * share it, and programs wait by WAIT_IDLE.) */
	if (p->b.on_card &&
	    (error = xr_mem_bring_home(&gpu_of(g->dev)->mem, &p->b)) != 0)
		return (error);
	p->b.at_home = true;
	return (0);
}

static void
gem_scanout(struct xdrm_file *f, struct xdrm_gem *g)
{

	(void)f;		/* (it is home, and memory is coherent) */
	g->scanout = true;
}

static void
gem_file_close(struct xdrm_file *f)
{

	(void)f;
}

static void
gem_handle_close(struct xdrm_file *f, struct xdrm_gem *g)
{

	(void)f;
	(void)g;
}

static void
gem_destroy(struct xdrm_device *dev)
{
	struct gpu *gpu = gpu_of(dev);
	struct xdrm_gem *g;

	xdrm_lock_lock(dev->lock);
	/* What is still shown outlives the engine. */
	LIST_FOREACH(g, &dev->gems, link)
		if (g->gpu_priv != NULL)
			gem_free(g);
	dev->gpu = NULL;
	dev->gpu_priv = NULL;
	xdrm_lock_unlock(dev->lock);
	xdrm_free(gpu);
}

/* ── The ioctls ──────────────────────────────────────────────────────── */

static int
ioctl_info(struct xdrm_file *f, void *data)
{
	struct drm_radeon_gem_info *r = data;
	const struct xr_mem *m = xr_gem_mem(xdrm_file_device(f));

	r->vram_size = r->vram_visible = m->vram.end - m->vram.start;
	r->gart_size = m->table.end - m->table.start;
	return (0);
}

static int
ioctl_create(struct xdrm_file *f, void *data)
{
	struct drm_radeon_gem_create *r = data;
	const struct xr_mem *m = xr_gem_mem(xdrm_file_device(f));
	struct xdrm_gem *g;
	struct buffer *p;
	uint64_t size;
	int error;

	if (r->size == 0 || (r->initial_domain & ~DOMAINS) != 0 ||
	    (r->alignment & (r->alignment - 1)) != 0 ||
	    r->alignment > ALIGN_MAX ||
	    (r->flags & ~(uint32_t)(RADEON_GEM_NO_BACKING_STORE |
	    RADEON_GEM_GTT_UC | RADEON_GEM_GTT_WC | RADEON_GEM_CPU_ACCESS |
	    RADEON_GEM_NO_CPU_ACCESS)) != 0)
		return (EINVAL);
	/* It must be able to pass through the page table. */
	if (r->size > m->table.end - m->table.start)
		return (ENOMEM);
	error = xdrm_gem_create(f, r->size, false, &r->handle, &size);
	if (error != 0)
		return (error);
	g = xdrm_gem_lookup(f, r->handle);
	p = part_of(g);
	if (p == NULL) {	/* (its handle goes with the file) */
		xdrm_gem_put(g);
		return (ENOMEM);
	}
	if (r->alignment > PAGE)
		p->b.align = r->alignment;
	if (r->initial_domain != 0)
		p->domain = r->initial_domain;
	r->size = size;
	xdrm_gem_put(g);
	return (0);
}

/* (Mapped at the "address" it gives, of the device. The buffer comes home
 * when it is mapped, not now.) */
static int
ioctl_mmap(struct xdrm_file *f, void *data)
{
	struct drm_radeon_gem_mmap *r = data;
	struct xdrm_gem *g = xdrm_gem_lookup(f, r->handle);

	if (g == NULL)
		return (ENOENT);
	r->addr_ptr = xdrm_gem_mmap_offset(g);
	xdrm_gem_put(g);
	return (0);
}

static uint32_t
domain_of(const struct xdrm_gem *g)
{
	const struct buffer *p = g->gpu_priv;

	return (p != NULL && p->b.on_card ? RADEON_GEM_DOMAIN_VRAM :
	    RADEON_GEM_DOMAIN_GTT);
}

static int
ioctl_busy(struct xdrm_file *f, void *data)
{
	struct drm_radeon_gem_busy *r = data;
	struct xdrm_gem *g = xdrm_gem_lookup(f, r->handle);
	const struct buffer *p;
	int error = 0;

	if (g == NULL)
		return (ENOENT);
	p = g->gpu_priv;
	r->domain = domain_of(g);
	if (p != NULL && xr_mem_busy(&gpu_of(g->dev)->mem, &p->b))
		error = EBUSY;
	xdrm_gem_put(g);
	return (error);
}

/* An engine that hangs is reset, and then nothing uses the buffer any more:
 * so this ends well even so. */
static int
wait_idle(struct xdrm_gem *g)
{
	struct buffer *p = g->gpu_priv;

	if (p != NULL)
		(void)xr_mem_wait(&gpu_of(g->dev)->mem, &p->b);
	return (0);
}

static int
ioctl_wait_idle(struct xdrm_file *f, void *data)
{
	struct drm_radeon_gem_wait_idle *r = data;
	struct xdrm_gem *g = xdrm_gem_lookup(f, r->handle);
	int error;

	if (g == NULL)
		return (ENOENT);
	error = wait_idle(g);
	xdrm_gem_put(g);
	return (error);
}

/* As Linux: only "for the CPU" means anything, and that is to wait. */
static int
ioctl_set_domain(struct xdrm_file *f, void *data)
{
	struct drm_radeon_gem_set_domain *r = data;
	struct xdrm_gem *g = xdrm_gem_lookup(f, r->handle);
	uint32_t domain = r->write_domain != 0 ? r->write_domain :
	    r->read_domains;
	int error = 0;

	if (g == NULL)
		return (ENOENT);
	if (domain == RADEON_GEM_DOMAIN_CPU)
		error = wait_idle(g);
	xdrm_gem_put(g);
	return (error);
}

/* How its picture is laid out: a note for who gets the buffer passed, and for
 * the checks of what is drawn with it. As radeon_bo_set_tiling_flags has it. */
static bool
tiling_ok(uint32_t t)
{
	const uint32_t w = t >> RADEON_TILING_EG_BANKW_SHIFT &
	    RADEON_TILING_EG_BANKW_MASK;
	const uint32_t h = t >> RADEON_TILING_EG_BANKH_SHIFT &
	    RADEON_TILING_EG_BANKH_MASK;
	const uint32_t a = t >> RADEON_TILING_EG_MACRO_TILE_ASPECT_SHIFT &
	    RADEON_TILING_EG_MACRO_TILE_ASPECT_MASK;

	/* (0 or a power of two: 1, 2, 4, 8) */
	return ((w & (w - 1)) == 0 && (h & (h - 1)) == 0 &&
	    (a & (a - 1)) == 0 &&
	    (t >> RADEON_TILING_EG_TILE_SPLIT_SHIFT &
	    RADEON_TILING_EG_TILE_SPLIT_MASK) <= 6 &&
	    (t >> RADEON_TILING_EG_STENCIL_TILE_SPLIT_SHIFT &
	    RADEON_TILING_EG_STENCIL_TILE_SPLIT_MASK) <= 6);
}

static int
ioctl_set_tiling(struct xdrm_file *f, void *data)
{
	struct drm_radeon_gem_set_tiling *r = data;
	struct xdrm_gem *g;

	if (!tiling_ok(r->tiling_flags))
		return (EINVAL);
	g = xdrm_gem_lookup(f, r->handle);
	if (g == NULL)
		return (ENOENT);
	g->tiling = r->tiling_flags;
	g->stride = r->pitch;
	xdrm_gem_put(g);
	return (0);
}

static int
ioctl_get_tiling(struct xdrm_file *f, void *data)
{
	struct drm_radeon_gem_get_tiling *r = data;
	struct xdrm_gem *g = xdrm_gem_lookup(f, r->handle);

	if (g == NULL)
		return (ENOENT);
	r->tiling_flags = g->tiling;
	r->pitch = g->stride;
	xdrm_gem_put(g);
	return (0);
}

static int
ioctl_op(struct xdrm_file *f, void *data)
{
	struct drm_radeon_gem_op *r = data;
	struct xdrm_gem *g = xdrm_gem_lookup(f, r->handle);
	struct buffer *p;
	int error = 0;

	if (g == NULL)
		return (ENOENT);
	p = part_of(g);
	if (p == NULL)
		error = ENOMEM;
	else if (r->op == RADEON_GEM_OP_GET_INITIAL_DOMAIN)
		r->value = p->domain;
	else if (r->op == RADEON_GEM_OP_SET_INITIAL_DOMAIN)
		p->domain = (uint32_t)r->value & DOMAINS;
	else
		error = EINVAL;
	xdrm_gem_put(g);
	return (error);
}

/* (Mesa takes EACCES, at its first try, for "there is such a thing".) */
static int
ioctl_userptr(struct xdrm_file *f, void *data)
{

	(void)f;
	(void)data;
	return (ENODEV);
}

#define IOCTL(c, f) { DRM_IOCTL_RADEON_##c, XDRM_IOCTL_RENDER, f, "RADEON_" #c }

static const struct xdrm_ioctl_desc gem_ioctls[] = {
	IOCTL(GEM_INFO, ioctl_info),
	IOCTL(GEM_CREATE, ioctl_create),
	IOCTL(GEM_MMAP, ioctl_mmap),
	IOCTL(GEM_SET_DOMAIN, ioctl_set_domain),
	IOCTL(GEM_WAIT_IDLE, ioctl_wait_idle),
	IOCTL(GEM_BUSY, ioctl_busy),
	IOCTL(GEM_SET_TILING, ioctl_set_tiling),
	IOCTL(GEM_GET_TILING, ioctl_get_tiling),
	IOCTL(GEM_OP, ioctl_op),
	IOCTL(GEM_USERPTR, ioctl_userptr),
};

static const struct xdrm_gpu xr_gpu = {
	.name = "radeon",
	.major = 2,
	.minor = 50,			/* what Mesa asks for */
	.ioctls = gem_ioctls,
	.nioctls = XDRM_ARRAY_SIZE(gem_ioctls),
	.file_close = gem_file_close,
	.handle_close = gem_handle_close,
	.scanout = gem_scanout,
	.gem_free = gem_free,
	.gem_home = gem_home,
	.destroy = gem_destroy,
};

static uint64_t
page_bus(void *pages, size_t i)
{

	return (xdrm_mem_paddr(pages, i));
}

int
xr_gem_attach(struct xdrm_device *dev, struct xr_gt *gt, uint64_t first,
    uint64_t end, unsigned bus_bits)
{
	struct gpu *gpu = xdrm_zalloc(sizeof(*gpu));

	if (gpu == NULL)
		return (ENOMEM);
	gpu->first = first;
	gpu->end = end;
	gpu->bus_bits = bus_bits;
	xr_mem_init(&gpu->mem, gt, first, end, page_bus);
	gpu->mem.bus_bits = bus_bits;
	dev->gpu_priv = gpu;
	dev->gpu = &xr_gpu;
	return (0);
}

int
xr_gem_suspend(struct xdrm_device *dev)
{
	int error;

	if (dev->gpu == NULL)
		return (0);
	xdrm_lock_lock(dev->lock);
	error = xr_mem_empty(&gpu_of(dev)->mem);
	xdrm_lock_unlock(dev->lock);
	return (error);
}

void
xr_gem_resume(struct xdrm_device *dev)
{
	struct gpu *gpu = gpu_of(dev);

	if (dev->gpu == NULL)
		return;
	xdrm_lock_lock(dev->lock);
	/* (Its table may have moved. Nothing is placed: xr_gem_suspend().) */
	xr_mem_init(&gpu->mem, gpu->mem.gt, gpu->first, gpu->end, page_bus);
	gpu->mem.bus_bits = gpu->bus_bits;
	xdrm_lock_unlock(dev->lock);
}
