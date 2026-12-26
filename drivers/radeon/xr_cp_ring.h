/*
 * xdrm_radeon — the command processor and its ring, as the tries share them:
 * that of the 3D engine (xr_cp.c, where all of this is) and that of the
 * card's page table (xr_gart.c).
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The FreeBSD-X Project
 */
#ifndef XR_CP_RING_H
#define XR_CP_RING_H

#include "xr_cp.h"

#ifdef __cplusplus
extern "C" {
#endif

/* The ring is 64 KB: 16 pages of 4 KB, which need not follow each other for
 * the CPU. For the card they do. */
#define XR_CP_RING_PAGES	16u
#define XR_CP_PAGE_WORDS	1024u
#define XR_CP_RING_WORDS	(XR_CP_RING_PAGES * XR_CP_PAGE_WORDS)

/* How many registers xr_cp.c keeps (it checks these two numbers). */
#define XR_CP_KEPT		30u
#define XR_CP_ONCE		123u

struct xr_cp_ring {
	const struct xr_engine_hw *hw;
	/* The ring: as the CPU reaches each page of it, and where it begins as
	 * the card counts addresses (a multiple of 256). */
	volatile uint32_t *ring[XR_CP_RING_PAGES];
	uint64_t ring_at;
	/* Where the card would copy its read pointer out to, and the scratch
	 * registers it writes, as it counts addresses; and whether it is to. */
	uint64_t rptr_at, scratch_at;
	bool notes;
	uint32_t wptr;			/* words */
	uint32_t was[XR_CP_KEPT];	/* (xr_cp_keep()) */
	/* xr_cp.c's own, for its drawings: */
	volatile uint32_t *mem;		/* the scratch part */
	uint64_t base;			/* its address, as the card counts */
	bool once_saved;
	uint32_t once_was[XR_CP_ONCE];
};

/* The two programs are what they should be. */
bool xr_cp_fw_ok(const struct xr_cp_fw *fw);
/* Reads the registers a stop puts back. Before anything is written. */
void xr_cp_keep(struct xr_cp_ring *c);
/* Loads the two programs, both processors halted. */
void xr_cp_load(struct xr_cp_ring *c, const struct xr_cp_fw *fw);
/* Starts it, or starts it again, with the ring empty. */
bool xr_cp_start(struct xr_cp_ring *c);
/* Has it write one register, as Linux tries a ring: three words. */
bool xr_cp_word(struct xr_cp_ring *c, uint32_t *took_us);
/* Puts n commands that do nothing into the ring, of two words each; and has
 * it read what was put, waiting until it has. */
void xr_cp_put_nothing(struct xr_cp_ring *c, unsigned n);
bool xr_cp_run(struct xr_cp_ring *c, unsigned most_ms);
/* Has it run the commands there: a multiple of 8 words. Six words. */
#define XR_CP_COMMANDS_WORDS	6u
void xr_cp_put_commands(struct xr_cp_ring *c, uint64_t where, uint32_t words);
/* For the driver (xr_gt.c). Commands are put, then seen by a kick; the caller
 * sees to it that there is room. */
void xr_cp_put_fence(struct xr_cp_ring *c, uint64_t where, uint32_t seq);
void xr_cp_put_wait(struct xr_cp_ring *c, uint64_t where, uint32_t what);
/* Copies memory (addresses as the card counts them, multiples of 4), after all
 * before it is drawn; what comes after waits for it. XR_CP_COPY_WORDS. */
void xr_cp_put_copy(struct xr_cp_ring *c, uint64_t from, uint64_t to,
    uint64_t bytes);
#define XR_CP_COPY_PIECE	(1u << 20)
#define XR_CP_COPY_WORDS(bytes)	(6u * (uint32_t)(((bytes) + XR_CP_COPY_PIECE - \
				    1) / XR_CP_COPY_PIECE) + 6u)
void xr_cp_kick(struct xr_cp_ring *c);
uint32_t xr_cp_room(const struct xr_cp_ring *c);
/* Halted, and nothing at work: as the firmware leaves it. */
bool xr_cp_at_rest(const struct xr_cp_ring *c);
/* All of the 3D engine reset, and halted. False: still not at rest. */
bool xr_cp_reset(const struct xr_cp_ring *c);
/* The one-time registers written, and the state a drawing context is cleared
 * to put into the ring (not run yet). After each start. */
void xr_cp_set_up(struct xr_cp_ring *c);
/* The try's rectangle and triangle, in c->mem (at c->base for the card), of
 * which XR_CP_TRY_BYTES are used: prepared, put, looked at. */
#define XR_CP_TRY_BYTES		(2u << 20)
void xr_cp_try_prepare(struct xr_cp_ring *c);
void xr_cp_try_put(struct xr_cp_ring *c, bool triangle);
bool xr_cp_try_right(const struct xr_cp_ring *c);

/* Halts it and puts the kept registers back. False if one of them does not
 * read as it was, or it would not halt. */
bool xr_cp_stop(struct xr_cp_ring *c);

#ifdef __cplusplus
}
#endif

#endif
