/*
 * xdrm_intel — pictures for the display's planes.
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The FreeBSD-X Project
 */
#include "xi_plane.h"
#include "xi_regs.h"

const uint32_t xi_primary_formats[2] = {
	DRM_FORMAT_XRGB8888, DRM_FORMAT_XBGR8888,
};
const uint32_t xi_cursor_formats[1] = { DRM_FORMAT_ARGB8888 };
const uint64_t xi_primary_modifiers[2] = {
	I915_FORMAT_MOD_X_TILED, I915_FORMAT_MOD_Y_TILED,
};

uint32_t
xi_tile_rows(uint64_t mod)
{

	return (mod == I915_FORMAT_MOD_X_TILED ? 8 :
	    mod == I915_FORMAT_MOD_Y_TILED ? 32 : 1);
}

uint32_t
xi_stride_unit(uint64_t mod)
{

	return (mod == I915_FORMAT_MOD_X_TILED ? 512 :
	    mod == I915_FORMAT_MOD_Y_TILED ? 128 : 64);
}

uint64_t
xi_fb_bytes(const struct xdrm_framebuffer *fb)
{
	uint32_t rows = xi_tile_rows(fb->modifier);

	return ((uint64_t)fb->pitches[0] * ((fb->height + rows - 1) / rows * rows));
}

void
xi_slot_clear(struct xi_slot *s)
{

	if (s->gem != NULL)
		xdrm_gem_put(s->gem);
	s->gem = NULL;
	s->pages = 0;
}

uint32_t
xi_bind(const struct xi_hw *hw, struct xi_slot *slots, unsigned nslots, uint32_t base,
    uint32_t slot_size, unsigned *now, struct xdrm_gem *gem, size_t bytes)
{
	size_t pages = (bytes + 4095) / 4096, i;
	uint32_t addr;
	unsigned n;

	for (n = 0; n < nslots; n++)
		if (slots[n].gem == gem && slots[n].pages >= pages) {
			*now = n;
			return (base + n * slot_size);
		}
	/* Slots are used in turn, so the next is the longest unseen. */
	n = (*now + 1) % nslots;
	xi_slot_clear(&slots[n]);
	addr = base + n * slot_size;
	for (i = 0; i < pages; i++)
		hw->wr64(hw->arg, XI_GGTT_PTE(addr + (uint32_t)i * 4096),
		    xdrm_mem_paddr(xdrm_gem_mem(gem), i) | XI_PTE_PRESENT);
	hw->wr(hw->arg, XI_GFX_FLSH, 1);
	(void)hw->rd(hw->arg, XI_GFX_FLSH);
	xdrm_gem_get(gem);
	slots[n].gem = gem;
	slots[n].pages = pages;
	*now = n;
	return (addr);
}

void
xi_slots_back(const struct xi_hw *hw, struct xi_slot *slots, unsigned nslots, uint32_t base,
    uint32_t slot_size)
{
	size_t i;
	unsigned n;

	for (n = 0; n < nslots; n++)
		for (i = 0; slots[n].gem != NULL && i < slots[n].pages; i++)
			hw->wr64(hw->arg, XI_GGTT_PTE(base + n * slot_size +
			    (uint32_t)i * 4096), xdrm_mem_paddr(
			    xdrm_gem_mem(slots[n].gem), i) | XI_PTE_PRESENT);
	hw->wr(hw->arg, XI_GFX_FLSH, 1);
	(void)hw->rd(hw->arg, XI_GFX_FLSH);
}

static bool
one_to_one(const struct xdrm_plane_state *s)
{

	return (s->src_w == s->crtc_w << 16 && s->src_h == s->crtc_h << 16 &&
	    (s->src_x & 0xffff) == 0 && (s->src_y & 0xffff) == 0);
}

/* The display does not see the caches. */
static bool
in_memory(const struct xdrm_gem *g)
{

	return (g->wc || g->scanout);
}

bool
xi_picture_ok(const struct xdrm_plane_state *p)
{
	uint32_t unit = xi_stride_unit(p->fb->modifier);

	return (in_memory(p->fb->gem[0]) && p->fb->offsets[0] == 0 &&
	    p->fb->pitches[0] % unit == 0 && p->fb->pitches[0] / unit <= 0x3ff &&
	    xi_fb_bytes(p->fb) <= XI_SURF_SLOT_SIZE &&
	    p->src_x >> 16 <= 0x1fff && p->src_y >> 16 <= 0x1fff);
}

bool
xi_covers(const struct xdrm_plane_state *p, uint32_t w, uint32_t h)
{

	return (p->visible && p->crtc_x == 0 && p->crtc_y == 0 &&
	    p->crtc_w == w && p->crtc_h == h && one_to_one(p));
}

bool
xi_cursor_ok(const struct xdrm_plane_state *c)
{

	return (in_memory(c->fb->gem[0]) && c->fb->offsets[0] == 0 &&
	    c->fb->width == c->fb->height && (c->fb->width == 64 ||
	    c->fb->width == 128 || c->fb->width == 256) &&
	    c->fb->pitches[0] == c->fb->width * 4 && c->src_x == 0 &&
	    c->src_y == 0 && c->crtc_w == c->fb->width &&
	    c->crtc_h == c->fb->height && one_to_one(c));
}
