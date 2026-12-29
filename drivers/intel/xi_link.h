/*
 * xdrm_intel — the link to a laptop's panel, and the panel's power.
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The FreeBSD-X Project
 */
#ifndef XI_LINK_H
#define XI_LINK_H

#include "xi_drv.h"
#include "xdrm/xdrm_dp.h"

struct xi_link {
	const struct xi_hw *hw;
	/* As the firmware set it up. */
	uint32_t conf, func, buf, tp;
	struct xdrm_dp_link dp;	/* the panel's side, and training */
	char said[96];		/* what training came to */
};

/* Learn the link that is up. False: not one that could be brought up again. */
bool xi_link_init(struct xi_link *l, const struct xi_hw *hw, unsigned trans);
/*
 * Stop the pipe, the link and the panel; start them again. The planes must
 * be off and the light too. On: whether the panel says it sees the link.
 */
void xi_link_off(struct xi_link *l, bool wait);
bool xi_link_on(struct xi_link *l);

#endif
