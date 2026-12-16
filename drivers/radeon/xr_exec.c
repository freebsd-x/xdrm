/*
 * xdrm_radeon — running the video BIOS's command tables.
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The FreeBSD-X Project
 */
#if defined(__FreeBSD__) && defined(_KERNEL)
#include <sys/param.h>
#include <sys/systm.h>
#else
#include <string.h>
#endif

#include "xr_exec.h"
#include "xr_regs.h"

#define MAX_STEPS	5000000u	/* of all it calls, too */
#define MAX_NS		5000000000ull
#define MAX_DEPTH	16
#define WORK_WORDS	64

/* Where an operand is */
enum { REG, PS, WS, FB, ID, IMM, PLL, MC };
enum { SAY_ALWAYS, SAY_EQ, SAY_BELOW, SAY_ABOVE, SAY_BE, SAY_AE, SAY_NE };
enum op {
	BAD, MOVE, AND, OR, SHIFT_LEFT, SHIFT_RIGHT, MUL, DIV, ADD, SUB,
	MASK, XOR, SHL, SHR, CLEAR, COMPARE, TEST,
};

/* Which bits of the word: all, 16 at 0, 8, 16, 8 at 0, 8, 16, 24. */
static const uint32_t part_mask[8] = {
	0xffffffff, 0xffff, 0xffff00, 0xffff0000,
	0xff, 0xff00, 0xff0000, 0xff000000,
};
static const uint8_t part_shift[8] = { 0, 0, 8, 16, 0, 8, 16, 24 };
/* The destination's part, from the source's and two bits more. */
static const uint8_t dst_part[8][4] = {
	{ 0, 0, 0, 0 }, { 1, 2, 3, 0 }, { 1, 2, 3, 0 }, { 1, 2, 3, 0 },
	{ 4, 5, 6, 7 }, { 4, 5, 6, 7 }, { 4, 5, 6, 7 }, { 4, 5, 6, 7 },
};
static const uint8_t default_dst[8] = { 0, 0, 1, 2, 0, 1, 2, 3 };
static const uint8_t arg_of[6] = { REG, PS, WS, FB, PLL, MC };

struct run {
	struct xr_exec *x;
	uint32_t ws[WORK_WORDS];
	uint32_t *ps;
	unsigned nps, nws, shift;
	uint32_t start, at;		/* the table; the next byte */
};

static void
stop(struct run *r, const char *why)
{

	if (r->x->why == NULL) {
		r->x->why = why;
		r->x->where = (uint16_t)r->at;
	}
}

/* Another step; also in a wait that has no delay in it. */
static void
count(struct run *r)
{
	struct xr_exec *x = r->x;

	if (++x->steps > MAX_STEPS || (x->now_ns != NULL &&
	    x->steps % 256 == 0 && x->now_ns() - x->since > MAX_NS))
		stop(r, "it does not end");
}

/* ── The image ───────────────────────────────────────────────────────── */

static uint32_t
get(struct run *r, uint32_t at, unsigned bytes)
{
	const struct xr_atom *a = r->x->atom;
	uint32_t v = 0;
	unsigned i;

	if (at > a->len || bytes > a->len - at) {
		stop(r, "past the end of the image");
		return (0);
	}
	for (i = 0; i < bytes; i++)
		v |= (uint32_t)a->rom[at + i] << (8 * i);
	return (v);
}

static uint32_t
next(struct run *r, unsigned bytes)
{
	uint32_t v = get(r, r->at, bytes);

	r->at += bytes;
	return (v);
}

static uint32_t
immediate(struct run *r, unsigned part)
{

	return (next(r, part == 0 ? 4 : part < 4 ? 2 : 1));
}

/* ── Registers ───────────────────────────────────────────────────────── */

static uint32_t
reg_rd(struct xr_exec *x, uint32_t i)
{

	if (i * 4 < XR_MMIO_SIZE)
		return (x->rd(x->arg, i * 4));
	x->wr(x->arg, XR_MM_INDEX, i * 4);
	return (x->rd(x->arg, XR_MM_DATA));
}

static void
reg_wr(struct xr_exec *x, uint32_t i, uint32_t v)
{

	if (i * 4 < XR_MMIO_SIZE) {
		x->wr(x->arg, i * 4, v);
		return;
	}
	x->wr(x->arg, XR_MM_INDEX, i * 4);
	x->wr(x->arg, XR_MM_DATA, v);
}

/* Small programs for registers behind others. */
static void
find_iio(struct run *r)
{
	static const uint8_t length[10] = { 1, 2, 3, 3, 3, 3, 4, 4, 4, 3 };
	struct xr_exec *x = r->x;
	struct xr_table t;
	uint32_t at, op;

	if (x->iio_known)
		return;
	x->iio_known = true;
	if (!xr_atom_data(x->atom, 23, &t))
		return;
	at = t.at + 4u;
	while (x->why == NULL && get(r, at, 1) == 1) {
		x->iio[get(r, at + 1, 1)] = (uint16_t)(at + 2);
		at += 2;
		while (x->why == NULL && (op = get(r, at, 1)) != 9) {
			if (op > 9) {
				stop(r, "unknown indirect instruction");
				return;
			}
			at += length[op];
		}
		at += 3;
	}
}

static uint32_t
run_iio(struct run *r, uint32_t which, uint32_t index, uint32_t data)
{
	struct xr_exec *x = r->x;
	uint32_t at, op, n, from, to, mask, src, v = 0;

	find_iio(r);
	at = x->iio[which & 0xff];
	if (at == 0) {
		stop(r, "unknown port");
		return (0);
	}
	while (x->why == NULL) {
		count(r);
		op = get(r, at, 1);
		switch (op) {
		case 0:
			at++;
			continue;
		case 1:
			at += 2;
			continue;
		case 2:
			v = reg_rd(x, get(r, at + 1, 2));
			at += 3;
			continue;
		case 3:
			reg_wr(x, get(r, at + 1, 2), v);
			at += 3;
			continue;
		case 9:
			return (v);
		case 4: case 5: case 6: case 7: case 8:
			break;
		default:
			stop(r, "unknown indirect instruction");
			continue;
		}
		n = get(r, at + 1, 1);
		from = get(r, at + 2, 1);
		to = op < 6 ? from : get(r, at + 3, 1);
		if (n == 0 || n > 32 || from > 31 || to > 31) {
			stop(r, "bad field in an indirect instruction");
			break;
		}
		mask = 0xffffffffu >> (32 - n);
		src = op == 5 ? mask : op == 6 ? index >> from :
		    op == 7 ? (uint32_t)x->io_attr >> from :
		    op == 8 ? data >> from : 0;
		v = (v & ~(mask << to)) | (src & mask) << to;
		at += op < 6 ? 3 : 4;
	}
	return (0);
}

/* ── Operands ────────────────────────────────────────────────────────── */

static uint32_t *
scratch(struct run *r, uint32_t i)
{
	uint64_t at = (uint64_t)r->x->fb_base / 4 + i;

	if (r->x->scratch == NULL || at >= XR_SCRATCH) {
		stop(r, "outside the scratch memory");
		return (NULL);
	}
	return (&r->x->scratch[at]);
}

/* The whole word the operand at r->at is in. */
static uint32_t
word(struct run *r, unsigned arg)
{
	struct xr_exec *x = r->x;
	uint32_t i, *p;

	switch (arg) {
	case REG:
		i = next(r, 2) + x->reg_block;
		if (x->why != NULL)
			return (0);
		return (x->port == 0 ? reg_rd(x, i) :
		    run_iio(r, x->port & 0x7f, i, 0));
	case PS:
		i = next(r, 1);
		if (i < r->nps)
			return (r->ps[i]);
		stop(r, "no such parameter");
		return (0);
	case WS:
		i = next(r, 1);
		switch (i) {
		case 0x40: return (x->divmul[0]);
		case 0x41: return (x->divmul[1]);
		case 0x42: return (x->data_block);
		case 0x43: return (x->shift);
		case 0x44: return (1u << (x->shift & 31));
		case 0x45: return (~(1u << (x->shift & 31)));
		case 0x46: return (x->fb_base);
		case 0x47: return (x->io_attr);
		case 0x48: return (x->reg_block);
		}
		if (i < r->nws)
			return (r->ws[i]);
		stop(r, "no such work space");
		return (0);
	case FB:
		p = scratch(r, next(r, 1));
		return (p != NULL ? *p : 0);
	case ID:
		return (get(r, next(r, 2) + x->data_block, 4));
	default:
		stop(r, "a kind of register this card has not");
		return (0);
	}
}

static uint32_t
source(struct run *r, unsigned attr)
{
	unsigned part = attr >> 3 & 7;

	if ((attr & 7) == IMM)
		return (immediate(r, part));
	return ((word(r, attr & 7) & part_mask[part]) >> part_shift[part]);
}

/* part of the word at `at`; the rest of it stays as in old. */
static void
put(struct run *r, unsigned arg, unsigned part, uint32_t at, uint32_t v,
    uint32_t old)
{
	struct xr_exec *x = r->x;
	uint32_t i, *p;

	v = (v << part_shift[part] & part_mask[part]) |
	    (old & ~part_mask[part]);
	i = get(r, at, arg == REG ? 2 : 1);
	if (x->why != NULL)
		return;
	switch (arg) {
	case REG:
		i += x->reg_block;
		if (x->port != 0)
			(void)run_iio(r, x->port | 0x80, i, v);
		else	/* the index register counts bytes, they words */
			reg_wr(x, i, i == 0 ? v << 2 : v);
		return;
	case PS:
		if (i < r->nps)
			r->ps[i] = v;
		else
			stop(r, "no such parameter");
		return;
	case WS:
		switch (i) {
		case 0x40: x->divmul[0] = v; return;
		case 0x41: x->divmul[1] = v; return;
		case 0x42: x->data_block = (uint16_t)v; return;
		case 0x43: x->shift = (uint8_t)v; return;
		case 0x44: case 0x45: return;
		case 0x46: x->fb_base = v; return;
		case 0x47: x->io_attr = (uint16_t)v; return;
		case 0x48: x->reg_block = (uint16_t)v; return;
		}
		if (i < r->nws)
			r->ws[i] = v;
		else
			stop(r, "no such work space");
		return;
	case FB:
		if ((p = scratch(r, i)) != NULL)
			*p = v;
		return;
	default:
		stop(r, "a kind of register this card has not");
	}
}

/* ── Instructions ────────────────────────────────────────────────────── */

/* Those on two operands: six of each, for where the first is. */
static enum op
two_operands(unsigned code, unsigned *arg)
{
	static const struct { uint8_t first, op; } ops[] = {
		{ 1, MOVE }, { 7, AND }, { 13, OR }, { 19, SHIFT_LEFT },
		{ 25, SHIFT_RIGHT }, { 31, MUL }, { 37, DIV }, { 43, ADD },
		{ 49, SUB }, { 60, COMPARE }, { 74, TEST }, { 84, CLEAR },
		{ 92, MASK }, { 103, XOR }, { 109, SHL }, { 115, SHR },
	};
	unsigned i;

	for (i = 0; i < sizeof(ops) / sizeof(ops[0]); i++)
		if (code >= ops[i].first && code < ops[i].first + 6u) {
			*arg = arg_of[code - ops[i].first];
			return ((enum op)ops[i].op);
		}
	return (BAD);
}

static uint32_t
shifted(uint32_t v, uint32_t by, bool left)
{

	return (by > 31 ? 0 : left ? v << by : v >> by);
}

static void
operate(struct run *r, enum op op, unsigned arg)
{
	struct xr_exec *x = r->x;
	unsigned attr = next(r, 1), part;
	uint32_t at, old = 0, d, s, mask;

	if (op == CLEAR || op == SHIFT_LEFT || op == SHIFT_RIGHT)
		attr = (attr & 0x38) | (unsigned)default_dst[attr >> 3 & 7] << 6;
	part = dst_part[attr >> 3 & 7][attr >> 6 & 3];
	at = r->at;
	if (op == MOVE && part == 0)	/* all of it: not read first */
		r->at += arg == REG ? 2 : 1;
	else
		old = word(r, arg);
	d = (old & part_mask[part]) >> part_shift[part];
	switch (op) {
	case CLEAR:
		d = 0;
		break;
	case SHIFT_LEFT: case SHIFT_RIGHT:
		d = shifted(d, next(r, 1), op == SHIFT_LEFT);
		break;
	case MASK:
		mask = immediate(r, attr >> 3 & 7);
		d = (d & mask) | source(r, attr);
		break;
	default:
		s = source(r, attr);
		switch (op) {
		case MOVE: d = s; break;
		case AND: d &= s; break;
		case OR: d |= s; break;
		case XOR: d ^= s; break;
		case ADD: d += s; break;
		case SUB: d -= s; break;
		case SHL: case SHR:	/* of the whole word */
			d = (shifted(old, s & 0xff, op == SHL) &
			    part_mask[part]) >> part_shift[part];
			break;
		case MUL:
			x->divmul[0] = d * s;
			return;
		case DIV:
			x->divmul[0] = s != 0 ? d / s : 0;
			x->divmul[1] = s != 0 ? d % s : 0;
			return;
		case COMPARE:
			x->equal = d == s;
			x->above = d > s;
			return;
		default:	/* TEST */
			x->equal = (d & s) == 0;
			return;
		}
	}
	if (x->why == NULL)
		put(r, arg, part, at, d, old);
}

static void
jump(struct run *r, unsigned when)
{
	const struct xr_exec *x = r->x;
	uint32_t to = next(r, 2);
	bool go = true;

	switch (when) {
	case SAY_EQ: go = x->equal; break;
	case SAY_BELOW: go = !x->above && !x->equal; break;
	case SAY_ABOVE: go = x->above; break;
	case SAY_BE: go = !x->above; break;
	case SAY_AE: go = x->above || x->equal; break;
	case SAY_NE: go = !x->equal; break;
	}
	if (go)
		r->at = r->start + to;
}

static void
choose(struct run *r)
{
	unsigned attr = next(r, 1);
	uint32_t v = source(r, attr), c, to;

	while (r->x->why == NULL && get(r, r->at, 2) != 0x5a5a) {
		if (next(r, 1) != 0x63) {
			stop(r, "a choice that makes no sense");
			return;
		}
		c = immediate(r, attr >> 3 & 7);
		to = next(r, 2);
		if (c == v) {
			r->at = r->start + to;
			return;
		}
	}
	r->at += 2;
}

static void run_table(struct xr_exec *x, unsigned i, uint32_t *ps,
    unsigned nps);

/* False: that was the end. */
static bool
step(struct run *r)
{
	struct xr_exec *x = r->x;
	unsigned code = next(r, 1), arg = 0, i;
	struct xr_table t;
	enum op op = two_operands(code, &arg);

	if (op != BAD) {
		operate(r, op, arg);
		return (true);
	}
	switch (code) {
	case 55:			/* through a port */
		x->port = (uint16_t)next(r, 2);
		break;
	case 58:
		x->reg_block = (uint16_t)next(r, 2);
		break;
	case 59:
		x->fb_base = source(r, next(r, 1));
		break;
	case 66:
		choose(r);
		break;
	case 67: case 68: case 69: case 70: case 71: case 72: case 73:
		jump(r, code - 67);
		break;
	case 80:
		x->delay_us(x->arg, next(r, 1) * 1000);
		break;
	case 81:
		x->delay_us(x->arg, next(r, 1));
		break;
	case 82:			/* one that isn't there: go on */
		i = next(r, 1);
		if (get(r, x->atom->cmds + 4u + 2 * i, 2) == 0)
			break;
		if (x->why == NULL)
			run_table(x, i, r->ps + r->shift, r->nps - r->shift);
		break;
	case 90: case 99:		/* nothing; a beep */
		break;
	case 98:			/* a code for a POST card */
		(void)next(r, 1);
		break;
	case 91:
		return (false);
	case 102:
		i = next(r, 1);
		if (i == 0)
			x->data_block = 0;
		else if (i == 255)
			x->data_block = (uint16_t)r->start;
		else if (xr_atom_data(x->atom, i, &t))
			x->data_block = t.at;
		else
			stop(r, "a data table that isn't there");
		break;
	default:
		r->at--;
		stop(r, "unknown instruction");
	}
	return (true);
}

static void
run_table(struct xr_exec *x, unsigned i, uint32_t *ps, unsigned nps)
{
	struct xr_table t;
	struct run r;

	memset(&r, 0, sizeof(r));
	r.x = x;
	if (!xr_atom_command(x->atom, i, &t) || t.len < 6) {
		stop(&r, "no such table");
		return;
	}
	r.start = t.at;
	r.at = t.at;
	if (x->depth >= MAX_DEPTH) {
		stop(&r, "calls too deep");
		return;
	}
	r.nws = get(&r, r.start + 4, 1);
	if (r.nws > WORK_WORDS)
		r.nws = WORK_WORDS;	/* the rest have other meanings */
	r.shift = (get(&r, r.start + 5, 1) & 0x7f) / 4;
	r.ps = ps;
	r.nps = nps;
	if (r.shift > nps)
		r.shift = nps;
	r.at = r.start + 6;
	x->depth++;
	while (x->why == NULL) {
		count(&r);
		if (x->why == NULL && !step(&r))
			break;
	}
	x->depth--;
}

bool
xr_exec(struct xr_exec *x, unsigned i, uint32_t *params, unsigned n)
{

	x->why = NULL;
	x->where = 0;
	x->steps = 0;
	x->since = x->now_ns != NULL ? x->now_ns() : 0;
	x->depth = 0;
	x->data_block = x->reg_block = x->io_attr = x->port = 0;
	x->fb_base = 0;
	x->shift = 0;
	x->divmul[0] = x->divmul[1] = 0;
	x->equal = x->above = false;
	if (n > XR_PARAMS)
		n = XR_PARAMS;
	memset(x->params, 0, sizeof(x->params));
	if (n > 0)
		memcpy(x->params, params, n * sizeof(*params));
	run_table(x, i, x->params, XR_PARAMS);
	if (n > 0)
		memcpy(params, x->params, n * sizeof(*params));
	return (x->why == NULL);
}
