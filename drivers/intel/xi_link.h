/*
 * xdrm_intel — the link to a laptop's panel, and the panel's power.
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The FreeBSD-X Project
 */
#ifndef XI_LINK_H
#define XI_LINK_H

#include "xi_drv.h"

struct xi_link {
	const struct xi_hw *hw;
	/* As the firmware set it up. */
	uint32_t conf, func, buf, tp;
	unsigned lanes;
	uint8_t rev, rd_interval;
	bool tps3;
	uint8_t bw, lane_set, spread[2], edp_conf, rate;
	char said[96];		/* what training came to */
};

/* Learn the link that is up. False: not one that could be brought up again. */
bool xi_link_init(struct xi_link *l, const struct xi_hw *hw, unsigned trans);
/*
 * Stop the pipe, the link and the panel; start them again. The planes must
 * be off and the light too. On: whether the panel says it sees the link.
 */
void xi_link_off(struct xi_link *l);
bool xi_link_on(struct xi_link *l);

#endif
