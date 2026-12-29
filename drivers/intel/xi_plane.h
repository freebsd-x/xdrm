/*
 * xdrm_intel — pictures for the display's planes: how they lie in memory,
 * and where the display finds them. For the panel (xi_drv.c) and a monitor
 * (xi_mon.c).
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The FreeBSD-X Project
 */
#ifndef XI_PLANE_H
#define XI_PLANE_H

#include "xi_drv.h"

/* GGTT addresses: one slot per buffer that can be on screen or about to be. */
#define XI_SURF_SLOTS		3
#define XI_SURF_SLOT_SIZE	0x04000000u	/* 64 MB; surfaces need 256 KB alignment */
#define XI_CUR_SLOTS		3
#define XI_CUR_SLOT_SIZE	0x00040000u	/* 256x256x4 */

struct xi_slot {
	struct xdrm_gem *gem;	/* what the PTEs map (+1 ref), or NULL */
	size_t pages;
};

extern const uint32_t xi_primary_formats[2], xi_cursor_formats[1];
/* Tiles as the GPU draws them; with no bit-6 swizzling from gen8 on. */
extern const uint64_t xi_primary_modifiers[2];

/* A tile is 4 KB: X 512 bytes by 8 rows, Y 128 bytes by 32. */
uint32_t xi_tile_rows(uint64_t mod);
/* PLANE_STRIDE counts these. */
uint32_t xi_stride_unit(uint64_t mod);
/* What the display reads of it: whole rows of tiles. */
uint64_t xi_fb_bytes(const struct xdrm_framebuffer *fb);

void xi_slot_clear(struct xi_slot *s);
/*
 * Make gem's first `bytes` visible to the display, in a slot it is not
 * reading now. Returns the GGTT address.
 */
uint32_t xi_bind(const struct xi_hw *hw, struct xi_slot *slots,
    unsigned nslots, uint32_t base, uint32_t slot_size, unsigned *now,
    struct xdrm_gem *gem, size_t bytes);
/* After a power loss the GGTT may be the firmware's again: ours back in it. */
void xi_slots_back(const struct xi_hw *hw, struct xi_slot *slots,
    unsigned nslots, uint32_t base, uint32_t slot_size);

/* Can the plane fill a screen this big with it? (Not whether its
 * watermarks fit.) And can the cursor be it? */
bool xi_picture_ok(const struct xdrm_plane_state *p);
bool xi_covers(const struct xdrm_plane_state *p, uint32_t w, uint32_t h);
bool xi_cursor_ok(const struct xdrm_plane_state *c);

#endif
