/*
 * xdrm_radeon — the card's copy engine ("async DMA") for programs: their
 * copies looked through, and run one job at a time.
 * SPDX-License-Identifier: BSD-2-Clause AND MIT
 * Copyright (c) 2026 The FreeBSD-X Project
 *
 * Mesa sends this engine the copies it thinks it does better than the 3D
 * one: between buffers, and between a picture laid out in tiles and one in
 * rows. No kernel in it: it is tested as an ordinary program.
 */
#ifndef XR_DMA_H
#define XR_DMA_H

#include "xr_cs.h"
#include "xr_engine.h"

#ifdef __cplusplus
extern "C" {
#endif

#define XR_DMA_NOP		0xf0000000u	/* a word that does nothing */

/*
 * True: these copies may run, and the addresses in them are now the card's.
 * Each copy names its two buffers by taking the next two of bufs: the one it
 * reads, then the one it writes. The words must be the kernel's own copy.
 */
bool xr_dma_check(uint32_t *words, uint32_t count, const struct xr_cs_buf *bufs,
    uint32_t nbufs, const struct xr_cs_card *card, struct xr_cs_why *why);

/* The engine, with its ring of commands: a power of two of words, 65536 at
 * most, at a multiple of 256 where the card counts, that the caller keeps
 * there. */
struct xr_dma {
	const struct xr_engine_hw *hw;
	uint32_t *ring;
	uint64_t at;
	uint32_t words;
	/* xr_dma.c's own */
	uint32_t wptr;
	bool on;
};

/* Reset and started, as Linux does (r600_dma_resume): no firmware. The 3D
 * engine is set up by then: this one is told to lay out tiles as it does. */
void xr_dma_start(struct xr_dma *d);
/*
 * Runs these commands, 32 fewer than the ring holds at most, and waits for
 * them, at most so long. ETIMEDOUT: it hangs; it is off, and is to be started again.
 */
int xr_dma_run(struct xr_dma *d, const uint32_t *words, uint32_t count,
    unsigned ms);
/* Off: it reads its ring no more. */
void xr_dma_stop(struct xr_dma *d);

#ifdef __cplusplus
}
#endif

#endif
