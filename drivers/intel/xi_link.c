/*
 * xdrm_intel — the link to a laptop's panel, and the panel's power.
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The FreeBSD-X Project
 *
 * The firmware's link, stopped and started: its rate, its lanes and the
 * clocks behind it stay what they were (the clocks keep running), so do the
 * voltages its levels stand for. What a panel forgets without power is how
 * to receive; that is link training (xdrm_dp's: this is the port's part of
 * it, its patterns and levels, and the panel's power).
 *
 * The sequences follow Linux's i915 (MIT): intel_ddi.c, intel_pps.c,
 * intel_dp_link_training.c.
 */
#include "xi_aux.h"
#include "xi_link.h"
#include "xi_regs.h"

#define PORT	0		/* a panel is always on port A... */
#define TRANS	XI_TRANS_EDP	/* ...of this transcoder */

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

static void
aux_on(struct xi_link *l, struct xi_aux *a)
{

	xi_aux_init(a, l->hw, PORT);
}

bool
xi_link_init(struct xi_link *l, const struct xi_hw *hw, unsigned trans)
{
	struct xi_aux a;
	const struct xdrm_dp_link *d = &l->dp;

	memset(l, 0, sizeof(*l));
	l->hw = hw;
	if (trans != TRANS)
		return (false);
	l->conf = rd(l, XI_TRANSCONF(TRANS));
	l->func = rd(l, XI_DDI_FUNC_CTL(TRANS));
	l->buf = rd(l, XI_DDI_BUF_CTL(PORT));
	l->tp = rd(l, XI_DP_TP_CTL(PORT));
	aux_on(l, &a);
	if (xdrm_dp_link_read(&a.dp, &l->dp) != 0)
		return (false);
	return ((l->conf & XI_CONF_ENABLE) != 0 &&
	    (l->func & XI_DDI_ENABLE) != 0 &&
	    XI_DDI_MODE(l->func) == XI_DDI_MODE_DP_SST &&
	    XI_DDI_LANES(l->func) == d->lanes &&
	    XI_DDI_LANES(l->buf) == d->lanes &&
	    (d->lanes == 1 || d->lanes == 2 || d->lanes == 4) &&
	    (l->buf & XI_BUF_ENABLE) != 0 && (l->tp & XI_TP_ENABLE) != 0 &&
	    (l->tp & XI_TP_PATTERN_MASK) == XI_TP_NORMAL &&
	    /* Its rate, in one way of saying it or the other. */
	    (d->bw == 6 || d->bw == 10 || d->bw == 20 ||
	    (d->bw == 0 && d->rev >= 0x13)));
}

/* ── Training ────────────────────────────────────────────────────────── */

/* The port: this pattern now (xdrm_dp tells the panel). */
static void
port_pattern(void *arg, unsigned pat)
{
	static const uint32_t src[] = {
		XI_TP_NORMAL, XI_TP_PAT1, XI_TP_PAT2, XI_TP_PAT3, XI_TP_IDLE,
	};
	struct xi_link *l = arg;

	wr(l, XI_DP_TP_CTL(PORT), (rd(l, XI_DP_TP_CTL(PORT)) &
	    ~XI_TP_PATTERN_MASK) | src[pat]);
}

/* Voltage swing v, pre-emphasis p, on every lane: the firmware's table's
 * entry for it. */
static void
port_level(void *arg, unsigned v, unsigned p)
{
	static const uint8_t first[] = { 0, 4, 7, 9 };	/* entry of v, p = 0 */
	struct xi_link *l = arg;

	wr(l, XI_DDI_BUF_CTL(PORT), (rd(l, XI_DDI_BUF_CTL(PORT)) &
	    ~XI_BUF_LEVEL_MASK) | XI_BUF_LEVEL((uint32_t)first[v] + p));
	(void)rd(l, XI_DDI_BUF_CTL(PORT));
}

static void
link_say(void *arg, const char *what)
{

	say(arg, what);
}

static bool
train_once(struct xi_link *l)
{
	struct xi_aux a;

	aux_on(l, &a);
	/* The last level is there only if the firmware's table has it. */
	l->dp.vmax = XI_BUF_LEVEL_OF(l->buf) == 9 ? 3 : 2;
	l->dp.pattern = port_pattern;
	l->dp.level = port_level;
	l->dp.log = link_say;
	l->dp.arg = l;
	/* The port sends pattern 1 from the start. */
	wr(l, XI_DP_TP_CTL(PORT), XI_TP_ENABLE | (l->tp & XI_TP_ENHANCED) |
	    XI_TP_PAT1);
	(void)rd(l, XI_DP_TP_CTL(PORT));
	wr(l, XI_DDI_BUF_CTL(PORT), (l->buf & ~XI_BUF_LEVEL_MASK) |
	    XI_BUF_ENABLE);
	(void)rd(l, XI_DDI_BUF_CTL(PORT));
	wait_us(l, 600);
	if (!xdrm_dp_train(&a.dp, &l->dp))
		return (false);
	snprintf(l->said, sizeof(l->said), "link: trained, swing %u "
	    "pre-emphasis %u (the firmware's level %u)", l->dp.swing,
	    l->dp.preemph, XI_BUF_LEVEL_OF(l->buf));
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
xi_link_off(struct xi_link *l, bool wait)
{
	struct xi_aux a;
	uint8_t sleep = 2;
	uint32_t pp;

	aux_on(l, &a);
	/* The pipe. */
	wr(l, XI_TRANSCONF(TRANS), rd(l, XI_TRANSCONF(TRANS)) &
	    ~XI_CONF_ENABLE);
	if (!wait_for(l, XI_TRANSCONF(TRANS), XI_CONF_STATE, 0, 100))
		say(l, "the pipe does not stop");
	wr(l, XI_DDI_FUNC_CTL(TRANS), l->func & ~(XI_DDI_ENABLE |
	    XI_DDI_PORT_MASK | XI_DDI_MODE_MASK));
	/* The panel is told before its link goes. */
	(void)xi_dpcd_write(&a, XDRM_DPCD_POWER, &sleep, 1);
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
	/*
	 * Only for a suspend, the machine's power going next: otherwise the
	 * sequencer takes it down by itself (half a second on the ZenBook,
	 * the desktop standing still that long each time the screen went
	 * dark), and xi_link_on waits for that, and the cycle after, before
	 * the power comes back.
	 */
	if (wait && !wait_for(l, XI_PP_STATUS, XI_PP_ON | XI_PP_BUSY |
	    XI_PP_STATE, 0, 5000))
		say(l, "the panel's power does not go off");
}

bool
xi_link_on(struct xi_link *l)
{
	struct xi_aux a;
	uint8_t wake = 1;
	unsigned light, try;
	bool ok = false;

	/* A panel must be off, and have been for a while, before it is on again. */
	if (!wait_for(l, XI_PP_STATUS, XI_PP_ON | XI_PP_BUSY | XI_PP_WAITING |
	    XI_PP_STATE, 0, 5000))
		say(l, "the panel's power did not go off");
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
		aux_on(l, &a);
		(void)xi_dpcd_write(&a, XDRM_DPCD_POWER, &wake, 1);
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
