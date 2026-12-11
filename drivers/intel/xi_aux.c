/*
 * xdrm_intel — the DisplayPort AUX channel.
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The FreeBSD-X Project
 *
 * Messages of up to 20 bytes: a 4-byte header (a command, an address, a
 * length) and data. The answer's first byte says whether it was taken; the
 * panel may also ask to be asked again (defer). An EDID comes over the same
 * wire, as I2C in such messages. The panel must have power.
 * Register use follows Linux's i915 (MIT).
 */
#include "xi_aux.h"
#include "xi_regs.h"

#define MSG_MAX		20
#define DATA_MAX	16

#define CMD_I2C_WRITE	0x0
#define CMD_I2C_READ	0x1
#define CMD_I2C_MORE	0x4	/* the I2C transaction goes on */
#define CMD_DPCD_WRITE	0x8
#define CMD_DPCD_READ	0x9

#define REPLY_ACK	0x0	/* high half of the first byte */
#define REPLY_DEFER	0x2	/* or, from the I2C side, 8 */
#define REPLY_I2C_DEFER	0x8

#define I2C_EDID	0x50
#define EDID_BLOCK	128

void
xi_aux_init(struct xi_aux *a, const struct xi_hw *hw, unsigned port)
{

	a->hw = hw;
	a->ctl = XI_AUX_CTL(port);
	a->budget = 32;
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
exchange(struct xi_aux *a, const uint8_t *msg, unsigned len, uint8_t *answer)
{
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

/*
 * A command, until it is answered. A read gets up to len bytes into in; a
 * write sends len bytes of out; with neither it is just an address.
 * Returns the bytes moved, or -1.
 */
static int
command(struct xi_aux *a, unsigned cmd, uint32_t addr, const uint8_t *out,
    uint8_t *in, unsigned len)
{
	uint8_t msg[MSG_MAX], answer[MSG_MAX];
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
		n = exchange(a, msg, size, answer);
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
		a->hw->delay_us(a->hw->arg, 500);
	}
}

static bool
read_all(struct xi_aux *a, unsigned cmd, uint32_t addr, bool addr_moves,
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
xi_dpcd_read(struct xi_aux *a, uint32_t addr, uint8_t *buf, size_t len)
{

	return (read_all(a, CMD_DPCD_READ, addr, true, buf, len) ? 0 : EIO);
}

int
xi_dpcd_write(struct xi_aux *a, uint32_t addr, const uint8_t *buf, size_t len)
{

	return (len <= DATA_MAX && command(a, CMD_DPCD_WRITE, addr, buf, NULL,
	    (unsigned)len) == (int)len ? 0 : EIO);
}

static bool
edid_block(struct xi_aux *a, uint8_t start, uint8_t *buf)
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
xi_edid_read(struct xi_aux *a, uint8_t *buf, size_t size)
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
