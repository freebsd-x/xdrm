/*
 * xdrm_intel — the sockets for monitors: what is plugged in, and what it
 * says about itself. Nothing here lights a monitor.
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The FreeBSD-X Project
 */
#ifndef XI_PORTS_H
#define XI_PORTS_H

#include "xi_drv.h"
#include "xi_vbt.h"

struct xi_monitor {
	bool plugged;
	unsigned tries;		/* at reading its description */
	size_t edid_len;	/* 0: not read */
	uint8_t edid[256];
};

struct xi_ports {
	const struct xi_hw *hw;
	unsigned n;
	struct {
		struct xi_vbt_port port;
		struct xi_monitor mon;
		unsigned gone;	/* looks it has been missing on, in a row */
	} at[XI_VBT_MAX_PORTS];
};

/* The table's sockets on DDI B, C and D that this can watch. */
void xi_ports_init(struct xi_ports *p, const struct xi_hw *hw,
    const struct xi_vbt *vbt);
/* Have the hardware notice monitors: at the start and after a power loss. */
void xi_ports_start(struct xi_ports *p);
/*
 * Look at all of them, and read the description of a monitor that is new.
 * True if anything changed. Sleeps; no deep sleep of the display meanwhile
 * (the caller's to see to).
 */
bool xi_ports_look(struct xi_ports *p, int asleep);
/* (asleep: the one, by index, whose monitor a program has switched off, or -1.
 * Many let go of the line while switched off, and wake only when lit again:
 * that one stays, whatever the line says, till it's lit.) */
/* One in words. */
void xi_ports_describe(const struct xi_ports *p, unsigned i, char *buf,
    size_t len);

/* Bytes from a device (7-bit address) on a pin's two wires, from its
 * register `from` on. False if it does not answer. */
bool xi_gmbus_read(const struct xi_hw *hw, unsigned pin, unsigned addr,
    unsigned from, uint8_t *buf, unsigned len);

#endif
