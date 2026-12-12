/*
 * xdrm_intel — the display state the firmware (or another driver) left.
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The FreeBSD-X Project
 */
#ifndef XI_READOUT_H
#define XI_READOUT_H

#ifdef _KERNEL
#include <sys/param.h>
#include <sys/systm.h>
#else
#include <stdbool.h>
#include <stdint.h>
#endif

#ifndef _KERNEL
#include <string.h>
#endif

#include "xi_regs.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Reads one register; never writes. */
typedef uint32_t (*xi_read_fn)(void *arg, uint32_t reg);

struct xi_pipe {
	bool active;
	unsigned trans;		/* transcoder driving it: 0-2, XI_TRANS_EDP */
	unsigned port;		/* DDI: 0 = A (the laptop panel) */
	unsigned mode;		/* XI_DDI_MODE_* */
	unsigned lanes, bpc;	/* bpc 0: unknown */
	bool interlaced;
	uint32_t hdisplay, hsync_start, hsync_end, htotal;
	uint32_t vdisplay, vsync_start, vsync_end, vtotal;
	uint32_t src_w, src_h;	/* differ from the mode: panel scaling */
	uint32_t link_khz;	/* DP symbol clock; 0: unknown */
	uint32_t dotclock_khz;	/* 0: unknown */
	uint32_t refresh_mhz;	/* thousandths of a Hz; 0: unknown */

	bool plane_on;
	uint32_t plane_ctl, ggtt, stride;	/* stride in bytes, linear only */
	uint32_t plane_w, plane_h;
	bool cursor_on;
	bool fit;	/* scaler 0 fits the picture to the panel */
	bool extra_planes, scaler, psr, fbc;
};

struct xi_state {
	bool pw2;		/* pipes B and C have power */
	struct xi_pipe pipe[XI_PIPES];
};

void xi_readout(xi_read_fn rd, void *arg, struct xi_state *st);

/*
 * What the firmware set for the pipe it lit, register by register, to set
 * again after the display lost its power (suspend): the display core's
 * clocks, the panel's power sequencer and backlight, port A's buffers and
 * clock, the transcoder's timings, the pipe's size. In the order they are
 * to be written back. Then what the driver starts from but sets itself: the
 * power wells the firmware asked for, how it split the display buffer, the
 * plane's and cursor's watermarks. The planes, PSR and deep sleep are not in
 * it.
 */
#define XI_RECORD_MAX	96
struct xi_record {
	unsigned n;
	uint32_t reg[XI_RECORD_MAX], val[XI_RECORD_MAX];
};
void xi_record_take(xi_read_fn rd, void *arg, const struct xi_pipe *p,
    unsigned pipe, struct xi_record *r);
/* Its value for reg; false if reg is not in it. */
bool xi_record_get(const struct xi_record *r, uint32_t reg, uint32_t *val);
/*
 * Can the driver take this pipe over as it is (keep the mode, replace only
 * the picture)? NULL if so, else the reason it cannot.
 */
const char *xi_takeover_blocker(const struct xi_pipe *p);

#ifdef __cplusplus
}
#endif

#endif
