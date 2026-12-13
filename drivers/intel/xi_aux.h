/*
 * xdrm_intel — the DisplayPort AUX channel: the wire next to the picture's,
 * by which to read and set up a panel. The messages are xdrm_dp's; this is
 * the hardware that carries them.
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The FreeBSD-X Project
 */
#ifndef XI_AUX_H
#define XI_AUX_H

#include "xi_drv.h"
#include "xdrm/xdrm_dp.h"

/*
 * A port's AUX channel: xdrm_dp's messages (dp) over this hardware. Lives
 * where it was set up: dp points back at it.
 */
struct xi_aux {
	struct xdrm_dp_aux dp;
	const struct xi_hw *hw;
	uint32_t ctl;		/* XI_AUX_CTL(port) */
};

void xi_aux_init(struct xi_aux *a, const struct xi_hw *hw, unsigned port);

static inline int
xi_dpcd_read(struct xi_aux *a, uint32_t addr, uint8_t *buf, size_t len)
{

	return (xdrm_dpcd_read(&a->dp, addr, buf, len));
}

static inline int
xi_dpcd_write(struct xi_aux *a, uint32_t addr, const uint8_t *buf, size_t len)
{

	return (xdrm_dpcd_write(&a->dp, addr, buf, len));
}

#endif
