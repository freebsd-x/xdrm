/*
 * xdrm_intel — the sockets for monitors.
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The FreeBSD-X Project
 *
 * Which there are, the firmware's table says (xi_vbt.c). A monitor holds a
 * wire high when it is plugged in; the south display watches that wire once
 * told to. Its description (EDID) comes over two more, an I2C bus, which
 * the GMBUS controller drives. Register use follows Linux's i915 (MIT).
 */
#include "xi_ports.h"
#include "xi_regs.h"

#define EDID_ADDR	0x50
#define EDID_BLOCK	128
#define EDID_TRIES	3	/* until it is plugged in again */
#define GONE_LOOKS	2

static inline uint32_t
rd(const struct xi_hw *hw, uint32_t reg)
{

	return (hw->rd(hw->arg, reg));
}

static inline void
wr(const struct xi_hw *hw, uint32_t reg, uint32_t val)
{

	hw->wr(hw->arg, reg, val);
}

/* ── The I2C bus ─────────────────────────────────────────────────────── */

/* Until any of these bits, 50 ms at most. False: not in time, or refused. */
static bool
gmbus_wait(const struct xi_hw *hw, uint32_t bits)
{
	unsigned i;
	uint32_t v;

	for (i = 0; i < 500; i++) {
		v = rd(hw, XI_GMBUS2);
		if (v & XI_GMBUS_NAK)
			return (false);
		if (v & bits)
			return (true);
		hw->delay_us(hw->arg, 100);
	}
	return (false);
}

static void
gmbus_idle(const struct xi_hw *hw)
{
	unsigned i;

	for (i = 0; i < 100 && (rd(hw, XI_GMBUS2) & XI_GMBUS_ACTIVE); i++)
		hw->delay_us(hw->arg, 100);
}

static bool
gmbus_try(const struct xi_hw *hw, unsigned pin, unsigned addr, unsigned from,
    uint8_t *buf, unsigned len)
{
	unsigned i;
	uint32_t v = 0;
	bool ok = true;

	wr(hw, XI_GMBUS5, 0);
	wr(hw, XI_GMBUS4, 0);			/* no interrupts */
	wr(hw, XI_GMBUS0, XI_GMBUS_100KHZ | pin);
	wr(hw, XI_GMBUS1, XI_GMBUS_READY | XI_GMBUS_WAIT | XI_GMBUS_INDEX |
	    len << 16 | from << 8 | addr << 1 | XI_GMBUS_READ);
	for (i = 0; ok && i < len; i++) {
		if (i % 4 == 0) {
			ok = gmbus_wait(hw, XI_GMBUS_HW_READY);
			if (ok)
				v = rd(hw, XI_GMBUS3);
		}
		buf[i] = (uint8_t)(v >> (i % 4 * 8));
	}
	if (ok)
		ok = gmbus_wait(hw, XI_GMBUS_WAITING);
	if (ok) {
		wr(hw, XI_GMBUS1, XI_GMBUS_READY | XI_GMBUS_STOP);
		gmbus_idle(hw);
	} else {
		/* Idle first, or the bus stays busy; this takes the refusal back. */
		gmbus_idle(hw);
		wr(hw, XI_GMBUS1, XI_GMBUS_CLEAR);
		wr(hw, XI_GMBUS1, 0);
	}
	wr(hw, XI_GMBUS0, 0);
	return (ok);
}

bool
xi_gmbus_read(const struct xi_hw *hw, unsigned pin, unsigned addr,
    unsigned from, uint8_t *buf, unsigned len)
{
	uint32_t gate = rd(hw, XI_SOUTH_GATE);
	bool ok;

	/* Its clock must not be stopped on gen9 (Linux: WA 0868). */
	wr(hw, XI_SOUTH_GATE, gate | XI_GMBUS_GATE_OFF);
	ok = gmbus_try(hw, pin, addr, from, buf, len) ||
	    /* (Some adapters refuse the first time.) */
	    gmbus_try(hw, pin, addr, from, buf, len);
	wr(hw, XI_SOUTH_GATE, gate);
	return (ok);
}

/* ── Plugged in ──────────────────────────────────────────────────────── */

static unsigned
shift(const struct xi_vbt_port *port)
{

	return ((unsigned)(port->ddi - 'B') * 8);
}

void
xi_ports_init(struct xi_ports *p, const struct xi_hw *hw,
    const struct xi_vbt *vbt)
{
	unsigned i;

	memset(p, 0, sizeof(*p));
	p->hw = hw;
	for (i = 0; vbt != NULL && i < vbt->nports; i++)
		if (!vbt->port[i].panel && vbt->port[i].ddi >= 'B' &&
		    vbt->port[i].ddi <= 'D')
			p->at[p->n++].port = vbt->port[i];
}

/* What happened is cleared by writing it back: other ports' are left. */
static void
watch(struct xi_ports *p, uint32_t clear)
{
	uint32_t v = rd(p->hw, XI_HOTPLUG) & ~XI_HOTPLUG_EVENTS;
	unsigned i;

	for (i = 0; i < p->n; i++)
		v |= XI_HOTPLUG_ON_B << shift(&p->at[i].port);
	wr(p->hw, XI_HOTPLUG, v | clear);
}

void
xi_ports_start(struct xi_ports *p)
{

	if (p->n == 0)
		return;
	watch(p, 0);
	p->hw->delay_us(p->hw->arg, 10000);	/* the wires settle */
}

static void
read_edid(const struct xi_ports *p, const struct xi_vbt_port *port,
    struct xi_monitor *m)
{
	unsigned pin = port->ddc_pin, len = EDID_BLOCK;

	m->tries++;
	if (!xi_gmbus_read(p->hw, pin, EDID_ADDR, 0, m->edid, EDID_BLOCK))
		return;
	if (m->edid[126] != 0 && xi_gmbus_read(p->hw, pin, EDID_ADDR,
	    EDID_BLOCK, m->edid + EDID_BLOCK, EDID_BLOCK))
		len += EDID_BLOCK;
	m->edid_len = xdrm_edid_fix(m->edid, len);
}

bool
xi_ports_look(struct xi_ports *p, int asleep)
{
	uint32_t live, events;
	bool changed = false, now;
	unsigned i;

	if (p->n == 0)
		return (false);
	events = rd(p->hw, XI_HOTPLUG) & XI_HOTPLUG_EVENTS;
	if (events != 0)
		watch(p, events);
	live = rd(p->hw, XI_SDEISR);
	for (i = 0; i < p->n; i++) {
		const struct xi_vbt_port *port = &p->at[i].port;
		struct xi_monitor *m = &p->at[i].mon;
		size_t had = m->edid_len;

		now = (live & XI_SDE_PLUGGED_B << (port->ddi - 'B')) != 0;
		/*
		 * Gone on two looks in a row, not one: a TV switching on (or to
		 * another input) lets go of the line for a moment, and switched
		 * off and on for it, it has to find the picture again.
		 */
		if (m->plugged && !now &&
		    ((int)i == asleep || ++p->at[i].gone < GONE_LOOKS))
			continue;
		p->at[i].gone = 0;
		/* Out and in again since the last look: maybe another one. */
		if (now != m->plugged ||
		    (events & XI_HOTPLUG_LONG_B << shift(port)) != 0) {
			const struct xi_monitor was = *m;

			memset(m, 0, sizeof(*m));
			m->plugged = now;
			/* The same one back (or one that can't say yet): as it was. */
			if (now && was.plugged && port->hdmi && port->ddc_pin != 0 &&
			    was.edid_len != 0) {
				read_edid(p, port, m);
				if (m->edid_len == 0 || (m->edid_len == was.edid_len &&
				    memcmp(m->edid, was.edid, was.edid_len) == 0)) {
					*m = was;
					continue;
				}
			}
			had = 0;
			changed = true;
		}
		if (m->plugged && port->hdmi && port->ddc_pin != 0 &&
		    m->edid_len == 0 && m->tries < EDID_TRIES)
			read_edid(p, port, m);
		if (m->edid_len != had)
			changed = true;
	}
	return (changed);
}

void
xi_ports_describe(const struct xi_ports *p, unsigned i, char *buf, size_t len)
{
	const struct xi_vbt_port *port = &p->at[i].port;
	const struct xi_monitor *m = &p->at[i].mon;
	const uint8_t *d = m->edid + 54;	/* its preferred mode */
	unsigned w, h, total, khz;
	char name[24];

	if (!m->plugged || m->edid_len == 0) {
		snprintf(buf, len, "DDI %c: %s", port->ddi, !m->plugged ?
		    "nothing" : !port->hdmi ? "something, not on HDMI" :
		    "something that does not say what it is");
		return;
	}
	xdrm_edid_name(m->edid, name, sizeof(name));
	khz = (d[0] | (unsigned)d[1] << 8) * 10;
	w = d[2] | (d[4] & 0xf0u) << 4;
	h = d[5] | (d[7] & 0xf0u) << 4;
	total = (w + (d[3] | (d[4] & 0x0fu) << 8)) *
	    (h + (d[6] | (d[7] & 0x0fu) << 8));
	if (khz == 0 || total == 0)
		snprintf(buf, len, "DDI %c: %s", port->ddi, name);
	else
		snprintf(buf, len, "DDI %c: %s, %ux%u at %u Hz, %u kHz",
		    port->ddi, name, w, h,
		    (unsigned)(((uint64_t)khz * 1000 + total / 2) / total), khz);
}
