/*
 * xdrm_intel — gen9 display watermarks, worked out from memory latencies.
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The FreeBSD-X Project
 */
#ifndef XI_WM_H
#define XI_WM_H

#ifdef _KERNEL
#include <sys/param.h>
#include <sys/systm.h>
#else
#include <stdbool.h>
#include <stdint.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

#define XI_WM_NLEVELS	8

/*
 * Memory latency of each level, microseconds, as the firmware reports it
 * (pcode), made fit to use: after a 0 none, never less than the level
 * below, read latency added if level 0's is 0, and 1 more for big DIMMs.
 * Returns how many levels are usable.
 */
unsigned xi_wm_adjust_latency(uint16_t lat[XI_WM_NLEVELS]);

/* What a plane reads. */
struct xi_wm_plane {
	uint32_t width;		/* pixels read per line */
	uint32_t cpp;		/* bytes per pixel */
	uint32_t htotal;	/* the pipe's line, pixels */
	uint32_t pixel_khz;	/* the pipe's pixel clock */
	bool x_tiled, y_tiled;
	bool ipc;		/* isochronous priority control is on */
};

struct xi_wm_level {
	bool enable;
	uint16_t blocks;	/* display buffer blocks before memory is asked */
	uint8_t lines;
};

/*
 * Each level for a plane with ddb blocks of the display buffer. A level
 * that does not fit, and every deeper one, is off. Returns how many are on.
 */
unsigned xi_wm_levels(const struct xi_wm_plane *p,
    const uint16_t lat[XI_WM_NLEVELS], uint32_t ddb,
    struct xi_wm_level out[XI_WM_NLEVELS]);

/* The register value of one level. */
uint32_t xi_wm_reg(const struct xi_wm_level *l);

#ifdef __cplusplus
}
#endif

#endif
