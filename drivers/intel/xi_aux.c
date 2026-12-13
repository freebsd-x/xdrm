/*
 * xdrm_intel — the DisplayPort AUX channel.
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The FreeBSD-X Project
 *
 * The hardware's side: a message of up to 20 bytes into the channel's
 * data registers, sent, and the answer read back from them. What the
 * messages say is xdrm_dp's (core/xdrm_dp.c).
 * Register use follows Linux's i915 (MIT).
 */
#include "xi_aux.h"
#include "xi_regs.h"

#define MSG_MAX		XDRM_DP_MSG_MAX

static unsigned exchange(void *arg, const uint8_t *msg, unsigned len,
    uint8_t *answer);

static void
aux_delay(void *arg, unsigned us)
{
	struct xi_aux *a = arg;

	a->hw->delay_us(a->hw->arg, us);
}

void
xi_aux_init(struct xi_aux *a, const struct xi_hw *hw, unsigned port)
{

	a->hw = hw;
	a->ctl = XI_AUX_CTL(port);
	xdrm_dp_aux_init(&a->dp, exchange, aux_delay, a);
}

static uint32_t
aux_wait(struct xi_aux *a)
{
	uint32_t v = 0;
	unsigned i;

	/* The hardware gives up by itself after 1.6 ms. */
	for (i = 0; i < 100; i++) {
		v = a->hw->rd(a->hw->arg, a->ctl);
		if ((v & XI_AUX_BUSY) == 0)
			break;
		a->hw->delay_us(a->hw->arg, 100);
	}
	return (v);
}

/* One message and its answer. Returns the answer's length, 0 if none. */
static unsigned
exchange(void *arg, const uint8_t *msg, unsigned len, uint8_t *answer)
{
	struct xi_aux *a = arg;
	const struct xi_hw *hw = a->hw;
	uint32_t v;
	unsigned i, n;

	if (aux_wait(a) & XI_AUX_BUSY)
		return (0);
	for (i = 0; i < len; i += 4) {
		v = (uint32_t)msg[i] << 24;
		if (i + 1 < len)
			v |= (uint32_t)msg[i + 1] << 16;
		if (i + 2 < len)
			v |= (uint32_t)msg[i + 2] << 8;
		if (i + 3 < len)
			v |= msg[i + 3];
		hw->wr(hw->arg, a->ctl + 4 + i, v);
	}
	hw->wr(hw->arg, a->ctl, XI_AUX_BUSY | XI_AUX_DONE | XI_AUX_INTERRUPT |
	    XI_AUX_TIMEOUT | XI_AUX_ERROR | XI_AUX_TIMEOUT_MAX |
	    XI_AUX_SIZE(len) | XI_AUX_SYNC);
	v = aux_wait(a);
	if (v & XI_AUX_BUSY)
		return (0);
	/* What happened is cleared by writing it. */
	hw->wr(hw->arg, a->ctl, v | XI_AUX_DONE | XI_AUX_TIMEOUT |
	    XI_AUX_ERROR);
	if ((v & XI_AUX_DONE) == 0 || (v & (XI_AUX_TIMEOUT | XI_AUX_ERROR)))
		return (0);
	n = XI_AUX_SIZE_OF(v);
	if (n == 0 || n > MSG_MAX)
		return (0);
	for (i = 0; i < n; i++) {
		if (i % 4 == 0)
			v = hw->rd(hw->arg, a->ctl + 4 + i);
		answer[i] = (uint8_t)(v >> (24 - i % 4 * 8));
	}
	return (n);
}
