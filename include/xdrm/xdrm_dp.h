/*
 * xdrm — DisplayPort, the parts every driver's alike in: the AUX channel's
 * messages (the panel's registers, its EDID) and link training. A driver
 * gives the hardware's side: one AUX message out and its answer back, and
 * the port's training pattern and levels.
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The FreeBSD-X Project
 */
#ifndef XDRM_DP_H
#define XDRM_DP_H

#include "xdrm/xdrm.h"

/* The panel's registers (DPCD). */
#define XDRM_DPCD_REV		0x000	/* then: max rate, max lanes, ... */
#define XDRM_DPCD_LINK_BW	0x100	/* then: lanes in use */
#define XDRM_DPCD_PATTERN	0x102
#define XDRM_DPCD_LANE_SET	0x103	/* to 0x106 */
#define XDRM_DPCD_DOWNSPREAD	0x107	/* then: channel coding */
#define XDRM_DPCD_EDP_CONF	0x10a
#define XDRM_DPCD_RATE_SET	0x115
#define XDRM_DPCD_STATUS	0x202	/* to 0x207 */
#define XDRM_DPCD_POWER		0x600	/* 1: on, 2: asleep */

#define XDRM_DP_MSG_MAX		20	/* bytes in an AUX message, header too */

struct xdrm_dp_aux {
	/* One message out, its answer back: the answer's length, 0 if none
	 * came (busy, timed out, garbled). */
	unsigned (*exchange)(void *arg, const uint8_t *msg, unsigned len,
	    uint8_t *answer);
	void (*delay_us)(void *arg, unsigned us);
	void *arg;
	unsigned budget;	/* failures and defers still put up with */
};

void xdrm_dp_aux_init(struct xdrm_dp_aux *a, unsigned (*exchange)(void *,
    const uint8_t *, unsigned, uint8_t *), void (*delay_us)(void *, unsigned),
    void *arg);
/* The panel's registers. 0 or EIO. */
int xdrm_dpcd_read(struct xdrm_dp_aux *a, uint32_t addr, uint8_t *buf,
    size_t len);
int xdrm_dpcd_write(struct xdrm_dp_aux *a, uint32_t addr, const uint8_t *buf,
    size_t len);	/* up to 16 bytes */
/* Its EDID, up to size bytes (two blocks at most). How many are good. */
size_t xdrm_dp_edid_read(struct xdrm_dp_aux *a, uint8_t *buf, size_t size);

/* Training patterns: as the panel numbers them; idle is the source's own. */
#define XDRM_DP_PAT_NORMAL	0
#define XDRM_DP_PAT_IDLE	4

struct xdrm_dp_link {
	/* As the panel has it set up (xdrm_dp_link_read). */
	unsigned lanes;
	uint8_t rev, rd_interval, bw, lane_set, rate, edp_conf, spread[2];
	bool tps3;
	/* The source: its highest voltage swing (2 or 3), how to send a
	 * pattern and set a level on every lane, and where to say why
	 * training failed (optional). */
	unsigned vmax;
	void (*pattern)(void *arg, unsigned pat);
	void (*level)(void *arg, unsigned swing, unsigned preemph);
	void (*log)(void *arg, const char *line);
	void *arg;
	/* What training came to. */
	unsigned swing, preemph;
};

/* What the panel says of its link as it is. 0 or EIO. */
int xdrm_dp_link_read(struct xdrm_dp_aux *a, struct xdrm_dp_link *l);
/*
 * Train the link: the source sends pattern 1 already, its levels at 0, the
 * panel awake. Clock, then symbols, then normal. Whether the panel reads
 * every lane.
 */
bool xdrm_dp_train(struct xdrm_dp_aux *a, struct xdrm_dp_link *l);

#endif
