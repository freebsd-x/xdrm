/*
 * xdrm_radeon — a first try of the card's copy engine ("async DMA").
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The FreeBSD-X Project
 */
#ifndef XR_ENGINE_H
#define XR_ENGINE_H

#ifdef _KERNEL
#include <sys/types.h>
#include <sys/stdint.h>
#else
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* The machine. */
struct xr_engine_hw {
	void *arg;
	uint32_t (*rd)(void *arg, uint32_t reg);
	void (*wr)(void *arg, uint32_t reg, uint32_t val);
	void (*delay_us)(void *arg, unsigned us);
	uint64_t (*now_ns)(void *arg);
	/* Registers beyond the 128 KB that are mapped. Optional: without, they
	 * are reached by rd and wr through the index and data pair, which is
	 * wrong if anyone else uses that pair at the same time. */
	uint32_t (*rd_far)(void *arg, uint32_t reg);
	void (*wr_far)(void *arg, uint32_t reg, uint32_t val);
	/* Called after each step, with what it found: to be kept somewhere
	 * that outlives a machine that stops. */
	void (*log)(void *arg, const char *line);
	/* Video memory from its start, as far as the CPU sees it. */
	void *vram;
	uint64_t vram_size;
	/* Of it, a part nothing else uses: at least XR_ENGINE_SCRATCH, on a
	 * 64 KB boundary. All the try writes of video memory is in it. */
	uint64_t scratch;
	uint64_t scratch_size;
	/* The picture to time: a screen's. */
	uint32_t width, height;
};

#define XR_ENGINE_SCRATCH	(32ull << 20)

enum xr_engine_step {
	XR_ENGINE_CHECKS,	/* nothing written yet */
	XR_ENGINE_START,
	XR_ENGINE_WORD,		/* it writes one word */
	XR_ENGINE_FILL,		/* a rectangle, row by row */
	XR_ENGINE_COPY,		/* to another place */
	XR_ENGINE_TIMES,
	XR_ENGINE_DONE
};

struct xr_engine_report {
	enum xr_engine_step reached;	/* the first step not passed */
	bool restored;			/* its registers are as they were */
	/* A whole picture, in microseconds: as one run, row by row, and
	 * the CPU's own copy for comparison. */
	uint32_t copy_us, rows_us, cpu_us, fill_us;
};

/*
 * 0 if every step passed. ENODEV: the checks found a reason not to begin, and
 * nothing was written. EIO: a step failed; the engine was stopped, and reset
 * if it would not stop.
 */
int xr_engine_try(const struct xr_engine_hw *hw, struct xr_engine_report *rep);

#ifdef __cplusplus
}
#endif

#endif
