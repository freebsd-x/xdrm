/*
 * xdrm_intel — the link to a laptop's panel, and the panel's power.
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The FreeBSD-X Project
 *
 * The firmware's link, stopped and started: its rate, its lanes and the
 * clocks behind it stay what they were (the clocks keep running), so do the
 * voltages its levels stand for. What a panel forgets without power is how
 * to receive; that is link training. The source sends a pattern, the panel
 * says which lanes it reads and what voltage it would like, until it reads
 * them all: first a clock (pattern 1), then symbols (2 or 3).
 *
 * The sequences follow Linux's i915 (MIT): intel_ddi.c, intel_pps.c,
 * intel_dp_link_training.c.
 */
#include "xi_aux.h"
#include "xi_link.h"
#include "xi_regs.h"

#define PORT	0		/* a panel is always on port A... */
#define TRANS	XI_TRANS_EDP	/* ...of this transcoder */

#define PAT_NORMAL	0
#define PAT_NO_SCRAMBLE	0x20

static inline uint32_t
rd(struct xi_link *l, uint32_t reg)
{

	return (l->hw->rd(l->hw->arg, reg));
}

static inline void
wr(struct xi_link *l, uint32_t reg, uint32_t val)
{

	l->hw->wr(l->hw->arg, reg, val);
}

static void
wait_us(struct xi_link *l, unsigned us)
{

	l->hw->delay_us(l->hw->arg, us);
}

static bool
wait_for(struct xi_link *l, uint32_t reg, uint32_t mask, uint32_t val,
    unsigned ms)
{
	unsigned i;

	for (i = 0; i <= ms; i++) {
		if ((rd(l, reg) & mask) == val)
			return (true);
		wait_us(l, 1000);
	}
	return (false);
}

static void
say(struct xi_link *l, const char *what)
{

	if (l->hw->log != NULL)
		l->hw->log(l->hw->arg, what);
}

static struct xi_aux
aux_on(struct xi_link *l)
{
	struct xi_aux a;

	xi_aux_init(&a, l->hw, PORT);
	return (a);
}

bool
xi_link_init(struct xi_link *l, const struct xi_hw *hw, unsigned trans)
{
	struct xi_aux a;
	uint8_t caps[15], set[2];

	memset(l, 0, sizeof(*l));
	l->hw = hw;
	if (trans != TRANS)
		return (false);
	l->conf = rd(l, XI_TRANSCONF(TRANS));
	l->func = rd(l, XI_DDI_FUNC_CTL(TRANS));
	l->buf = rd(l, XI_DDI_BUF_CTL(PORT));
	l->tp = rd(l, XI_DP_TP_CTL(PORT));
	a = aux_on(l);
	if (xi_dpcd_read(&a, XI_DPCD_REV, caps, sizeof(caps)) != 0 ||
	    xi_dpcd_read(&a, XI_DPCD_LINK_BW, set, 2) != 0 ||
	    xi_dpcd_read(&a, XI_DPCD_DOWNSPREAD, l->spread, 2) != 0 ||
	    xi_dpcd_read(&a, XI_DPCD_EDP_CONF, &l->edp_conf, 1) != 0 ||
	    xi_dpcd_read(&a, XI_DPCD_RATE_SET, &l->rate, 1) != 0)
		return (false);
	l->rev = caps[0];
	l->tps3 = (caps[2] & 0x40) != 0;
	l->rd_interval = caps[14] & 0x7f;
	if (l->rd_interval > 4)
		l->rd_interval = 4;
	l->bw = set[0];
	l->lane_set = set[1];
	l->lanes = set[1] & 0x1f;
	return ((l->conf & XI_CONF_ENABLE) != 0 &&
	    (l->func & XI_DDI_ENABLE) != 0 &&
	    XI_DDI_MODE(l->func) == XI_DDI_MODE_DP_SST &&
	    XI_DDI_LANES(l->func) == l->lanes &&
	    XI_DDI_LANES(l->buf) == l->lanes &&
	    (l->lanes == 1 || l->lanes == 2 || l->lanes == 4) &&
	    (l->buf & XI_BUF_ENABLE) != 0 && (l->tp & XI_TP_ENABLE) != 0 &&
	    (l->tp & XI_TP_PATTERN_MASK) == XI_TP_NORMAL &&
	    /* Its rate, in one way of saying it or the other. */
	    (l->bw == 6 || l->bw == 10 || l->bw == 20 ||
	    (l->bw == 0 && caps[0] >= 0x13)));
}

/* ── Training ────────────────────────────────────────────────────────── */

/* Source and panel: this pattern now. */
static bool
send_pattern(struct xi_link *l, struct xi_aux *a, unsigned pat)
{
	static const uint32_t src[] = {
		XI_TP_NORMAL, XI_TP_PAT1, XI_TP_PAT2, XI_TP_PAT3,
	};
	uint8_t b = (uint8_t)pat;

	if (pat != PAT_NORMAL)
		b |= PAT_NO_SCRAMBLE;
	wr(l, XI_DP_TP_CTL(PORT), (rd(l, XI_DP_TP_CTL(PORT)) &
	    ~XI_TP_PATTERN_MASK) | src[pat]);
	return (xi_dpcd_write(a, XI_DPCD_PATTERN, &b, 1) == 0);
}

/* Voltage swing v, pre-emphasis p: from now on, on every lane. */
static bool
send_level(struct xi_link *l, struct xi_aux *a, unsigned v, unsigned p,
    unsigned vmax)
{
	static const uint8_t first[] = { 0, 4, 7, 9 };	/* entry of v, p = 0 */
	uint8_t b[4];
	unsigned i;

	wr(l, XI_DDI_BUF_CTL(PORT), (rd(l, XI_DDI_BUF_CTL(PORT)) &
	    ~XI_BUF_LEVEL_MASK) | XI_BUF_LEVEL((uint32_t)first[v] + p));
	(void)rd(l, XI_DDI_BUF_CTL(PORT));
	for (i = 0; i < l->lanes; i++)
		b[i] = (uint8_t)(v | (v == vmax ? 4 : 0) | p << 3 |
		    (p == 3 ? 0x20 : 0));
	return (xi_dpcd_write(a, XI_DPCD_LANE_SET, b, l->lanes) == 0);
}

/* The panel's link status: lanes 0-1, 2-3, aligned, -, wishes 0-1, 2-3. */
static bool
lanes_have(struct xi_link *l, const uint8_t *st, unsigned bits)
{
	unsigned i;

	for (i = 0; i < l->lanes; i++)
		if (((st[i / 2] >> (i % 2 * 4)) & bits) != bits)
			return (false);
	return (true);
}

static bool
train_once(struct xi_link *l)
{
	struct xi_aux a = aux_on(l);
	/* The last level is there only if the firmware's table has it. */
	unsigned vmax = XI_BUF_LEVEL_OF(l->buf) == 9 ? 3 : 2;
	unsigned v = 0, p = 0, phase, try, same = 0, i;
	uint8_t b[2], st[6];
	bool at_max = false;

	/* The port sends pattern 1 from the start. */
	wr(l, XI_DP_TP_CTL(PORT), XI_TP_ENABLE | (l->tp & XI_TP_ENHANCED) |
	    XI_TP_PAT1);
	(void)rd(l, XI_DP_TP_CTL(PORT));
	wr(l, XI_DDI_BUF_CTL(PORT), (l->buf & ~XI_BUF_LEVEL_MASK) |
	    XI_BUF_ENABLE);
	(void)rd(l, XI_DDI_BUF_CTL(PORT));
	wait_us(l, 600);

	if (xi_dpcd_write(&a, XI_DPCD_DOWNSPREAD, l->spread, 2) != 0)
		return (false);
	if (l->edp_conf != 0 &&
	    xi_dpcd_write(&a, XI_DPCD_EDP_CONF, &l->edp_conf, 1) != 0)
		return (false);
	b[0] = l->bw;
	b[1] = l->lane_set;
	if (l->bw != 0) {
		if (xi_dpcd_write(&a, XI_DPCD_LINK_BW, b, 2) != 0)
			return (false);
	} else if (xi_dpcd_write(&a, XI_DPCD_LINK_BW + 1, &b[1], 1) != 0 ||
	    xi_dpcd_write(&a, XI_DPCD_RATE_SET, &l->rate, 1) != 0)
		return (false);

	for (phase = 1; phase <= 2; phase++) {
		if (phase == 1 && !send_level(l, &a, v, p, vmax))
			return (false);
		if (!send_pattern(l, &a, phase == 1 ? 1 : l->tps3 ? 3 : 2))
			return (false);
		for (try = 0;; try++) {
			unsigned nv = 0, np = 0;

			if (try == (phase == 1 ? 20 : 6)) {
				say(l, phase == 1 ? "link: no clock" :
				    "link: no symbols");
				return (false);
			}
			wait_us(l, l->rd_interval != 0 &&
			    (phase == 2 || l->rev < 0x14) ?
			    l->rd_interval * 4000u : phase == 1 ? 100 : 400);
			if (xi_dpcd_read(&a, XI_DPCD_STATUS, st, 6) != 0)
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
			if (nv > vmax)
				nv = vmax;
			same = nv == v && np == p ? same + 1 : 0;
			at_max = nv == vmax;
			v = nv;
			p = np;
			if (!send_level(l, &a, v, p, vmax))
				return (false);
		}
	}
	/* Idle, then whatever the pipe sends. */
	wr(l, XI_DP_TP_CTL(PORT), (rd(l, XI_DP_TP_CTL(PORT)) &
	    ~XI_TP_PATTERN_MASK) | XI_TP_IDLE);
	if (!send_pattern(l, &a, PAT_NORMAL))
		return (false);
	snprintf(l->said, sizeof(l->said), "link: trained, swing %u "
	    "pre-emphasis %u (the firmware's level %u)", v, p,
	    XI_BUF_LEVEL_OF(l->buf));
	say(l, l->said);
	return (true);
}

static void
port_off(struct xi_link *l)
{

	wr(l, XI_DDI_BUF_CTL(PORT), rd(l, XI_DDI_BUF_CTL(PORT)) &
	    ~XI_BUF_ENABLE);
	wr(l, XI_DP_TP_CTL(PORT), rd(l, XI_DP_TP_CTL(PORT)) & ~XI_TP_ENABLE);
	(void)wait_for(l, XI_DDI_BUF_CTL(PORT), XI_BUF_IDLE, XI_BUF_IDLE, 2);
}

/* ── Off and on ──────────────────────────────────────────────────────── */

void
xi_link_off(struct xi_link *l)
{
	struct xi_aux a = aux_on(l);
	uint8_t sleep = 2;
	uint32_t pp;

	/* The pipe. */
	wr(l, XI_TRANSCONF(TRANS), rd(l, XI_TRANSCONF(TRANS)) &
	    ~XI_CONF_ENABLE);
	if (!wait_for(l, XI_TRANSCONF(TRANS), XI_CONF_STATE, 0, 100))
		say(l, "the pipe does not stop");
	wr(l, XI_DDI_FUNC_CTL(TRANS), l->func & ~(XI_DDI_ENABLE |
	    XI_DDI_PORT_MASK | XI_DDI_MODE_MASK));
	/* The panel is told before its link goes. */
	(void)xi_dpcd_write(&a, XI_DPCD_POWER, &sleep, 1);
	port_off(l);
	/*
	 * Its power. Forced on first, and the two let go of together: panels
	 * have been seen not to come back otherwise.
	 */
	pp = rd(l, XI_PP_CONTROL);
	wr(l, XI_PP_CONTROL, pp | XI_PP_VDD);
	(void)rd(l, XI_PP_CONTROL);
	wr(l, XI_PP_CONTROL, pp & ~(XI_PP_POWER | XI_PP_RESET | XI_PP_LIGHT |
	    XI_PP_VDD));
	if (!wait_for(l, XI_PP_STATUS, XI_PP_ON | XI_PP_BUSY | XI_PP_STATE, 0,
	    5000))
		say(l, "the panel's power does not go off");
}

bool
xi_link_on(struct xi_link *l)
{
	struct xi_aux a;
	uint8_t wake = 1;
	unsigned light, try;
	bool ok = false;

	/* A panel must have been off for a while before it is on again. */
	(void)wait_for(l, XI_PP_STATUS, XI_PP_ON | XI_PP_BUSY | XI_PP_WAITING |
	    XI_PP_STATE, 0, 5000);
	wr(l, XI_PP_CONTROL, rd(l, XI_PP_CONTROL) | XI_PP_POWER | XI_PP_RESET);
	if (!wait_for(l, XI_PP_STATUS, XI_PP_ON | XI_PP_BUSY | XI_PP_STATE,
	    XI_PP_ON | XI_PP_STATE_ON, 5000))
		say(l, "the panel's power does not come on");
	/* The light must not be lit before this. */
	light = XI_PP_LIGHT_ON(rd(l, XI_PP_ON_DELAYS)) / 10;
	wait_us(l, (light < 500 ? light : 500) * 1000);

	for (try = 0; try < 3 && !ok; try++) {
		if (try > 0) {
			port_off(l);
			wait_us(l, 10000);
		}
		a = aux_on(l);
		(void)xi_dpcd_write(&a, XI_DPCD_POWER, &wake, 1);
		wait_us(l, 1000);
		ok = train_once(l);
	}
	if (!ok) {
		say(l, "link: not trained");
		/* Some show a picture all the same. */
		wr(l, XI_DP_TP_CTL(PORT), l->tp);
		wr(l, XI_DDI_BUF_CTL(PORT), l->buf);
		wait_us(l, 600);
	}
	wr(l, XI_DDI_FUNC_CTL(TRANS), l->func);
	wr(l, XI_TRANSCONF(TRANS), l->conf & ~XI_CONF_STATE);
	(void)wait_for(l, XI_TRANSCONF(TRANS), XI_CONF_STATE, XI_CONF_STATE,
	    100);
	return (ok);
}
