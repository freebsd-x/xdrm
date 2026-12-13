/*
 * xdrm — DisplayPort, the parts every driver's alike in.
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The FreeBSD-X Project
 *
 * AUX messages are of up to 20 bytes: a header (a command, an address, a
 * length) and data. The answer's first byte says whether it was taken; the
 * panel may also ask to be asked again (defer). An EDID comes over the same
 * wire, as I2C in such messages. The panel must have power.
 *
 * Link training: the source sends a pattern, the panel says which lanes it
 * reads and what levels it would like, until it reads them all: first a
 * clock (pattern 1), then symbols (2 or 3). As the DisplayPort standard
 * has it; the order of steps follows Linux's drm_dp_helper.c and
 * intel_dp_link_training.c (MIT).
 */
#include "xdrm/xdrm_dp.h"

#define DATA_MAX	16

#define CMD_I2C_WRITE	0x0
#define CMD_I2C_READ	0x1
#define CMD_I2C_MORE	0x4	/* the I2C transaction goes on */
#define CMD_DPCD_WRITE	0x8
#define CMD_DPCD_READ	0x9

#define REPLY_ACK	0x0	/* high half of the first byte */
#define REPLY_DEFER	0x2
#define REPLY_I2C_DEFER	0x8

#define I2C_EDID	0x50
#define EDID_BLOCK	128

#define PAT_NO_SCRAMBLE	0x20

void
xdrm_dp_aux_init(struct xdrm_dp_aux *a, unsigned (*exchange)(void *,
    const uint8_t *, unsigned, uint8_t *), void (*delay_us)(void *, unsigned),
    void *arg)
{

	a->exchange = exchange;
	a->delay_us = delay_us;
	a->arg = arg;
	a->budget = 32;
}

/*
 * A command, until it is answered. A read gets up to len bytes into in; a
 * write sends len bytes of out; with neither it is just an address.
 * Returns the bytes moved, or -1.
 */
static int
command(struct xdrm_dp_aux *a, unsigned cmd, uint32_t addr, const uint8_t *out,
    uint8_t *in, unsigned len)
{
	uint8_t msg[XDRM_DP_MSG_MAX], answer[XDRM_DP_MSG_MAX];
	unsigned n, size = 3;

	msg[0] = (uint8_t)(cmd << 4 | ((addr >> 16) & 0xf));
	msg[1] = (uint8_t)(addr >> 8);
	msg[2] = (uint8_t)addr;
	if (len > 0)
		msg[size++] = (uint8_t)(len - 1);
	if (out != NULL) {
		memcpy(msg + size, out, len);
		size += len;
	}
	for (;;) {
		memset(answer, 0, sizeof(answer));
		n = a->exchange(a->arg, msg, size, answer);
		if (n > XDRM_DP_MSG_MAX)
			n = 0;
		if (n > 0) {
			unsigned r = answer[0] >> 4;

			if (r == REPLY_ACK && (in == NULL || n > 1)) {
				if (in == NULL)
					return ((int)len);
				n = n - 1 < len ? n - 1 : len;
				memcpy(in, answer + 1, n);
				return ((int)n);
			}
			if (r != REPLY_ACK && r != REPLY_DEFER &&
			    r != REPLY_I2C_DEFER)
				return (-1);	/* no, it says */
		}
		if (a->budget == 0)
			return (-1);
		a->budget--;
		a->delay_us(a->arg, 500);
	}
}

static bool
read_all(struct xdrm_dp_aux *a, unsigned cmd, uint32_t addr, bool addr_moves,
    uint8_t *buf, size_t len)
{
	size_t done = 0;

	while (done < len) {
		size_t want = len - done < DATA_MAX ? len - done : DATA_MAX;
		int n = command(a, cmd, addr_moves ? addr + (uint32_t)done :
		    addr, NULL, buf + done, (unsigned)want);

		if (n < 0)
			return (false);
		done += (size_t)n;
	}
	return (true);
}

int
xdrm_dpcd_read(struct xdrm_dp_aux *a, uint32_t addr, uint8_t *buf, size_t len)
{

	return (read_all(a, CMD_DPCD_READ, addr, true, buf, len) ? 0 : EIO);
}

int
xdrm_dpcd_write(struct xdrm_dp_aux *a, uint32_t addr, const uint8_t *buf,
    size_t len)
{

	return (len <= DATA_MAX && command(a, CMD_DPCD_WRITE, addr, buf, NULL,
	    (unsigned)len) == (int)len ? 0 : EIO);
}

static bool
edid_block(struct xdrm_dp_aux *a, uint8_t start, uint8_t *buf)
{
	bool ok;

	ok = command(a, CMD_I2C_WRITE | CMD_I2C_MORE, I2C_EDID, &start, NULL,
	    1) == 1 &&
	    read_all(a, CMD_I2C_READ | CMD_I2C_MORE, I2C_EDID, false, buf,
	    EDID_BLOCK);
	/* An address without "more" ends the transaction. */
	(void)command(a, CMD_I2C_READ, I2C_EDID, NULL, NULL, 0);
	return (ok);
}

size_t
xdrm_dp_edid_read(struct xdrm_dp_aux *a, uint8_t *buf, size_t size)
{
	size_t len = 0, want = EDID_BLOCK;

	/* (Beyond two blocks takes a segment pointer; panels have one or two.) */
	while (len < want && len + EDID_BLOCK <= size &&
	    len < 2 * EDID_BLOCK) {
		if (!edid_block(a, (uint8_t)len, buf + len))
			break;
		len += EDID_BLOCK;
		want = ((size_t)buf[126] + 1) * EDID_BLOCK;
	}
	return (xdrm_edid_fix(buf, len));
}

/* ── Link training ───────────────────────────────────────────────────── */

int
xdrm_dp_link_read(struct xdrm_dp_aux *a, struct xdrm_dp_link *l)
{
	uint8_t caps[15], set[2];

	if (xdrm_dpcd_read(a, XDRM_DPCD_REV, caps, sizeof(caps)) != 0 ||
	    xdrm_dpcd_read(a, XDRM_DPCD_LINK_BW, set, 2) != 0 ||
	    xdrm_dpcd_read(a, XDRM_DPCD_DOWNSPREAD, l->spread, 2) != 0 ||
	    xdrm_dpcd_read(a, XDRM_DPCD_EDP_CONF, &l->edp_conf, 1) != 0 ||
	    xdrm_dpcd_read(a, XDRM_DPCD_RATE_SET, &l->rate, 1) != 0)
		return (EIO);
	l->rev = caps[0];
	l->tps3 = (caps[2] & 0x40) != 0;
	l->rd_interval = caps[14] & 0x7f;
	if (l->rd_interval > 4)
		l->rd_interval = 4;
	l->bw = set[0];
	l->lane_set = set[1];
	l->lanes = set[1] & 0x1f;
	return (0);
}

static void
say(struct xdrm_dp_link *l, const char *what)
{

	if (l->log != NULL)
		l->log(l->arg, what);
}

/* Source and panel: this pattern now. */
static bool
send_pattern(struct xdrm_dp_aux *a, struct xdrm_dp_link *l, unsigned pat)
{
	uint8_t b = (uint8_t)pat;

	if (pat != XDRM_DP_PAT_NORMAL)
		b |= PAT_NO_SCRAMBLE;
	l->pattern(l->arg, pat);
	return (xdrm_dpcd_write(a, XDRM_DPCD_PATTERN, &b, 1) == 0);
}

/* Voltage swing v, pre-emphasis p: from now on, on every lane. */
static bool
send_level(struct xdrm_dp_aux *a, struct xdrm_dp_link *l, unsigned v,
    unsigned p)
{
	uint8_t b[4];
	unsigned i;

	l->level(l->arg, v, p);
	for (i = 0; i < l->lanes; i++)
		b[i] = (uint8_t)(v | (v == l->vmax ? 4 : 0) | p << 3 |
		    (p == 3 ? 0x20 : 0));
	return (xdrm_dpcd_write(a, XDRM_DPCD_LANE_SET, b, l->lanes) == 0);
}

/* The panel's link status: lanes 0-1, 2-3, aligned, -, wishes 0-1, 2-3. */
static bool
lanes_have(const struct xdrm_dp_link *l, const uint8_t *st, unsigned bits)
{
	unsigned i;

	for (i = 0; i < l->lanes; i++)
		if (((st[i / 2] >> (i % 2 * 4)) & bits) != bits)
			return (false);
	return (true);
}

bool
xdrm_dp_train(struct xdrm_dp_aux *a, struct xdrm_dp_link *l)
{
	unsigned v = 0, p = 0, phase, try, same = 0, i;
	uint8_t b[2], st[6];
	bool at_max = false;

	if (l->lanes == 0 || l->lanes > 4)
		return (false);
	if (xdrm_dpcd_write(a, XDRM_DPCD_DOWNSPREAD, l->spread, 2) != 0)
		return (false);
	if (l->edp_conf != 0 &&
	    xdrm_dpcd_write(a, XDRM_DPCD_EDP_CONF, &l->edp_conf, 1) != 0)
		return (false);
	b[0] = l->bw;
	b[1] = l->lane_set;
	if (l->bw != 0) {
		if (xdrm_dpcd_write(a, XDRM_DPCD_LINK_BW, b, 2) != 0)
			return (false);
	} else if (xdrm_dpcd_write(a, XDRM_DPCD_LINK_BW + 1, &b[1], 1) != 0 ||
	    xdrm_dpcd_write(a, XDRM_DPCD_RATE_SET, &l->rate, 1) != 0)
		return (false);

	for (phase = 1; phase <= 2; phase++) {
		if (phase == 1 && !send_level(a, l, v, p))
			return (false);
		if (!send_pattern(a, l, phase == 1 ? 1 : l->tps3 ? 3 : 2))
			return (false);
		for (try = 0;; try++) {
			unsigned nv = 0, np = 0;

			if (try == (phase == 1 ? 20 : 6)) {
				say(l, phase == 1 ? "link: no clock" :
				    "link: no symbols");
				return (false);
			}
			a->delay_us(a->arg, l->rd_interval != 0 &&
			    (phase == 2 || l->rev < 0x14) ?
			    l->rd_interval * 4000u : phase == 1 ? 100 : 400);
			if (xdrm_dpcd_read(a, XDRM_DPCD_STATUS, st, 6) != 0)
				return (false);
			if (phase == 1 && lanes_have(l, st, 1))
				break;
			if (phase == 2 && !lanes_have(l, st, 1)) {
				say(l, "link: the clock was lost");
				return (false);
			}
			if (phase == 2 && lanes_have(l, st, 7) && (st[2] & 1))
				break;
			if (phase == 1 && (at_max || same == 5)) {
				say(l, "link: no clock");
				return (false);
			}
			/* What it would like: the most of any lane. */
			for (i = 0; i < l->lanes; i++) {
				unsigned w = st[4 + i / 2] >> (i % 2 * 4);

				if ((w & 3) > nv)
					nv = w & 3;
				if ((w >> 2 & 3) > np)
					np = w >> 2 & 3;
			}
			if (nv > 3 - np)	/* together, only so much */
				nv = 3 - np;
			if (nv > l->vmax)
				nv = l->vmax;
			same = nv == v && np == p ? same + 1 : 0;
			at_max = nv == l->vmax;
			v = nv;
			p = np;
			if (!send_level(a, l, v, p))
				return (false);
		}
	}
	/* Idle, then whatever the pipe sends. */
	l->pattern(l->arg, XDRM_DP_PAT_IDLE);
	if (!send_pattern(a, l, XDRM_DP_PAT_NORMAL))
		return (false);
	l->swing = v;
	l->preemph = p;
	return (true);
}

/* ── Panel self refresh ──────────────────────────────────────────────── */

#define PSR_ENABLE	0x01
#define PSR_CRC		0x04	/* CRC checks; the main link may go off */

int
xdrm_dp_psr_read(struct xdrm_dp_aux *a, struct xdrm_dp_psr *p)
{
	/* 0x071 bits 3:1: the setup time, in steps of 55 us down from 330. */
	static const unsigned setup[8] = { 330, 275, 220, 165, 110, 55, 0,
	    330 };
	uint8_t b[2], sync;

	memset(p, 0, sizeof(*p));
	if (xdrm_dpcd_read(a, XDRM_DPCD_PSR_SUPPORT, b, sizeof(b)) != 0)
		return (EIO);
	if (b[0] == 0)
		return (0);
	p->can = true;
	p->setup_us = setup[b[1] >> 1 & 7];
	if (xdrm_dpcd_read(a, XDRM_DPCD_SYNC_LATENCY, &sync, 1) == 0)
		p->sync_frames = sync & 15;
	return (0);
}

int
xdrm_dp_psr_enable(struct xdrm_dp_aux *a)
{
	uint8_t v = PSR_CRC;

	/* Set up first, then on: as the standard has it. */
	if (xdrm_dpcd_write(a, XDRM_DPCD_PSR_CONF, &v, 1) != 0)
		goto fail;
	v |= PSR_ENABLE;
	if (xdrm_dpcd_write(a, XDRM_DPCD_PSR_CONF, &v, 1) != 0)
		goto fail;
	v = 1;			/* D0 */
	(void)xdrm_dpcd_write(a, XDRM_DPCD_POWER, &v, 1);
	return (0);
fail:
	xdrm_dp_psr_disable(a);
	return (EIO);
}

void
xdrm_dp_psr_disable(struct xdrm_dp_aux *a)
{
	uint8_t v = 0;

	(void)xdrm_dpcd_write(a, XDRM_DPCD_PSR_CONF, &v, 1);
}
