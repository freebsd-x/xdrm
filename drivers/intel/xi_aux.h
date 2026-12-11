/*
 * xdrm_intel — the DisplayPort AUX channel: the wire next to the picture's,
 * by which to read and set up a panel.
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The FreeBSD-X Project
 */
#ifndef XI_AUX_H
#define XI_AUX_H

#include "xi_drv.h"

struct xi_aux {
	const struct xi_hw *hw;
	uint32_t ctl;		/* XI_AUX_CTL(port) */
	unsigned budget;	/* failures still put up with */
};

void xi_aux_init(struct xi_aux *a, const struct xi_hw *hw, unsigned port);
/* The panel's own registers (DPCD). 0 or errno. */
int xi_dpcd_read(struct xi_aux *a, uint32_t addr, uint8_t *buf, size_t len);
int xi_dpcd_write(struct xi_aux *a, uint32_t addr, const uint8_t *buf,
    size_t len);	/* up to 16 bytes */
/* Its EDID, up to size bytes. Returns how many are good; 0: none. */
size_t xi_edid_read(struct xi_aux *a, uint8_t *buf, size_t size);

#endif
