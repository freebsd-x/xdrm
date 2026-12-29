/*
 * xdrm_radeon — where buffers are: in the machine's memory, or on the card.
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The FreeBSD-X Project
 *
 * A buffer comes to the card with what its pages hold, zeros if it is new: so
 * nothing another program left in video memory is ever seen.
 */
#include "xr_mem.h"

#ifdef _KERNEL
#include <sys/systm.h>
#include <sys/errno.h>
#else
#include <errno.h>
#include <string.h>
#endif

#define PAGE		XR_GART_PAGE
#define MOVE_MS		5000u	/* what was asked for before, and the move */

/* ── Addresses ───────────────────────────────────────────────────────── */

static void
space_init(struct xr_space *s, uint64_t start, uint64_t end)
{

	TAILQ_INIT(&s->runs);
	s->start = start;
	s->end = end;
	s->used = 0;
}

bool
xr_mem_near(const struct xr_mem *m, uint64_t addr, uint64_t *at,
    uint64_t *size)
{
	const struct xr_run *r, *found = NULL;

	TAILQ_FOREACH(r, &m->table.runs, link)
		if (r->at <= addr)
			found = r;
	if (found == NULL)
		return (false);
	*at = found->at;
	*size = found->size;
	return (true);
}

/* The first placed above an address. */
bool
xr_mem_above(const struct xr_mem *m, uint64_t addr, uint64_t *at,
    uint64_t *size)
{
	const struct xr_run *r, *found = NULL;

	TAILQ_FOREACH(r, &m->table.runs, link)
		if (r->at > addr && (found == NULL || r->at < found->at))
			found = r;
	if (found == NULL)
		return (false);
	*at = found->at;
	*size = found->size;
	return (true);
}

bool
xr_mem_was(const struct xr_mem *m, uint64_t addr, uint64_t *at,
    uint64_t *size, uint32_t *seq)
{
	const struct xr_space *s = &m->table;
	uint32_t i, k;

	for (i = 0; i < XR_MEM_GONE && i < s->freed; i++) {
		k = (s->freed - 1 - i) % XR_MEM_GONE;
		if (addr >= s->gone[k].at &&
		    addr - s->gone[k].at < s->gone[k].size) {
			*at = s->gone[k].at;
			*size = s->gone[k].size;
			*seq = s->gone[k].seq;
			return (true);
		}
	}
	return (false);
}

const uint32_t *
xr_mem_was_uses(const struct xr_mem *m, uint64_t addr)
{
	const struct xr_space *s = &m->table;
	uint32_t i, k;

	for (i = 0; i < XR_MEM_GONE && i < s->freed; i++) {
		k = (s->freed - 1 - i) % XR_MEM_GONE;
		if (addr >= s->gone[k].at &&
		    addr - s->gone[k].at < s->gone[k].size)
			return (s->gone[k].uses);
	}
	return (NULL);
}

/* The first gap it fits in. */
static bool
take(struct xr_space *s, struct xr_run *r, uint64_t size, uint64_t align)
{
	struct xr_run *next;
	uint64_t at = s->start;

	TAILQ_FOREACH(next, &s->runs, link) {
		at = (at + align - 1) & ~(align - 1);
		if (at + size <= next->at)
			break;
		at = next->at + next->size;
	}
	at = (at + align - 1) & ~(align - 1);
	if (next == NULL && (at > s->end || size > s->end - at))
		return (false);
	r->at = at;
	r->size = size;
	if (next != NULL)
		TAILQ_INSERT_BEFORE(next, r, link);
	else
		TAILQ_INSERT_TAIL(&s->runs, r, link);
	s->used += size;
	return (true);
}

static void
give_back(struct xr_space *s, struct xr_run *r, const uint32_t *uses)
{
	uint32_t k;

	if (r->size == 0)
		return;
	TAILQ_REMOVE(&s->runs, r, link);
	s->used -= r->size;
	s->gone[s->freed % XR_MEM_GONE].at = r->at;
	s->gone[s->freed % XR_MEM_GONE].size = r->size;
	s->gone[s->freed % XR_MEM_GONE].seq = s->seq != NULL ? *s->seq : 0;
	for (k = 0; k < XR_MEM_USES; k++)
		s->gone[s->freed % XR_MEM_GONE].uses[k] =
		    uses != NULL ? uses[k] : 0;
	s->freed++;
	r->size = 0;
}

void
xr_mem_init(struct xr_mem *m, struct xr_gt *gt, uint64_t first, uint64_t end,
    uint64_t (*bus)(void *pages, size_t i))
{
	const uint64_t vram = gt->table.table_at - gt->hw.scratch;

	memset(m, 0, sizeof(*m));
	m->gt = gt;
	m->bus = bus;
	m->bus_bits = 40;
	space_init(&m->table, gt->table.first + (uint64_t)XR_GT_PAGES * PAGE,
	    gt->table.last + 1);
	space_init(&m->vram, vram + first, vram + end);
	m->table.seq = &gt->seq;
	TAILQ_INIT(&m->bufs);
}

/* ── The page table ──────────────────────────────────────────────────── */

static uint32_t
entry_of(const struct xr_mem *m, uint64_t at)
{

	return ((uint32_t)((at - m->gt->table.first) / PAGE));
}

int
xr_mem_wait(struct xr_mem *m, struct xr_buf *b)
{
	int error;

	if (!b->was_used)
		return (0);
	if (!m->gt->on)
		return (EIO);
	error = xr_gt_wait(m->gt, b->used, MOVE_MS);
	if (error == ETIMEDOUT)		/* (then all counts as done) */
		error = xr_gt_recover(m->gt);
	if (error == 0)
		b->was_used = false;
	return (error);
}

bool
xr_mem_busy(struct xr_mem *m, const struct xr_buf *b)
{

	return (b->was_used && m->gt->on && !xr_gt_done(m->gt, b->used));
}

/* The card isn't using it (or is off, and has forgotten the table). */
static bool
unbind(struct xr_mem *m, struct xr_buf *b)
{
	uint64_t i;
	bool ok = true;

	if (b->home.size == 0)
		return (true);
	if (m->gt->on) {
		for (i = 0; i < b->size / PAGE; i++)
			xr_gart_set(&m->gt->table, entry_of(m, b->home.at) +
			    (uint32_t)i, 0);
		ok = xr_gart_flush(&m->gt->table);
	}
	give_back(&m->table, &b->home, b->uses);
	return (ok);
}

/* Its pages in the table; those unwanted for long make room. */
static int
bind(struct xr_mem *m, struct xr_buf *b)
{
	struct xr_buf *o;
	uint64_t i, bus;
	int error;

	if (b->home.size != 0)
		return (0);
	for (i = 0; i < b->size / PAGE; i++)
		if ((m->bus(b->pages, i) & (PAGE - 1)) != 0 ||
		    m->bus(b->pages, i) == 0 ||
		    m->bus(b->pages, i) >> m->bus_bits != 0)
			return (ENOMEM);	/* (out of the card's reach) */
	/* Where it asked to be, as on the card: a tiled picture off its alignment
	 * has the card read below its start (the "accesses refused" one or two
	 * pages below a buffer in use, 2026-12-28). */
	while (!take(&m->table, &b->home, b->size, b->align > PAGE ? b->align :
	    PAGE)) {
		TAILQ_FOREACH(o, &m->bufs, link)
			if (o->home.size != 0 && o->group != m->group)
				break;
		if (o == NULL)
			return (ENOMEM);
		if ((error = xr_mem_wait(m, o)) != 0)
			return (error);
		if (!unbind(m, o))
			return (EIO);
	}
	for (i = 0; i < b->size / PAGE; i++) {
		bus = m->bus(b->pages, i);
		xr_gart_set(&m->gt->table, entry_of(m, b->home.at) +
		    (uint32_t)i, bus);
	}
	if (!xr_gart_flush(&m->gt->table)) {
		(void)unbind(m, b);
		return (EIO);
	}
	return (0);
}

/* ── Moves ───────────────────────────────────────────────────────────── */

/* Copied, and done. If the engine hangs, at this or at what was asked of it
 * before, it is reset and the copy done once more. */
static int
move(struct xr_mem *m, uint64_t from, uint64_t to, uint64_t bytes)
{
	int error = EIO, i;

	for (i = 0; i < 2; i++) {
		error = xr_gt_room(m->gt, XR_CP_COPY_WORDS(bytes));
		if (error == 0) {
			xr_cp_put_copy(&m->gt->cp, from, to, bytes);
			error = xr_gt_wait(m->gt, xr_gt_fence(m->gt), MOVE_MS);
		}
		if (error != ETIMEDOUT)
			return (error);
		if (xr_gt_recover(m->gt) != 0)
			return (EIO);
	}
	return (EIO);
}

/* Off the card, if it is there. */
static int
move_out(struct xr_mem *m, struct xr_buf *b)
{
	int error;

	if (!b->on_card)
		return (0);
	if ((error = xr_mem_wait(m, b)) != 0 || (error = bind(m, b)) != 0 ||
	    (error = move(m, b->card.at, b->home.at, b->size)) != 0)
		return (error);
	m->moved_out += b->size;
	b->on_card = false;
	give_back(&m->vram, &b->card, b->uses);
	return (0);
}

/* EAGAIN: no room for it now. */
static int
move_in(struct xr_mem *m, struct xr_buf *b)
{
	struct xr_buf *o;
	int error;

	if (b->size > m->vram.end - m->vram.start)
		return (EAGAIN);
	while (!take(&m->vram, &b->card, b->size, b->align)) {
		TAILQ_FOREACH(o, &m->bufs, link)
			if (o->on_card && o->group != m->group)
				break;
		if (o == NULL)
			return (EAGAIN);
		if ((error = move_out(m, o)) != 0)
			return (error == ENOMEM ? EAGAIN : error);
		m->evicted++;
	}
	if ((error = xr_mem_wait(m, b)) == 0 && (error = bind(m, b)) == 0)
		error = move(m, b->home.at, b->card.at, b->size);
	if (error != 0) {
		give_back(&m->vram, &b->card, b->uses);
		return (error);
	}
	m->moved_in += b->size;
	b->on_card = true;
	return (0);
}

/* ── For the driver ──────────────────────────────────────────────────── */

void
xr_mem_begin(struct xr_mem *m)
{

	if (++m->group == 0)	/* (0: a buffer never wanted) */
		m->group = 1;
}

int
xr_mem_place(struct xr_mem *m, struct xr_buf *b, bool card, uint64_t *at)
{
	int error;

	if (!m->gt->on)
		return (EIO);
	if (b->listed)
		TAILQ_REMOVE(&m->bufs, b, link);
	TAILQ_INSERT_TAIL(&m->bufs, b, link);
	b->listed = true;
	b->group = m->group;
	if (card && !b->at_home && !b->on_card) {
		error = move_in(m, b);
		if (error != 0 && error != EAGAIN)
			return (error);
	}
	if (b->on_card) {
		*at = b->card.at;
		return (0);
	}
	if ((error = bind(m, b)) != 0)
		return (error);
	*at = b->home.at;
	return (0);
}

void
xr_mem_used(struct xr_mem *m, struct xr_buf *b, uint32_t seq)
{

	(void)m;
	b->used = seq;
	b->was_used = true;
}

int
xr_mem_bring_home(struct xr_mem *m, struct xr_buf *b)
{
	int error;

	if (b->on_card) {
		if (!m->gt->on)
			return (EIO);
		xr_mem_begin(m);	/* (bind() leaves it alone) */
		b->group = m->group;
		return (move_out(m, b));
	}
	error = xr_mem_wait(m, b);
	return (m->gt->on ? error : 0);	/* (off: nobody uses it) */
}

void
xr_mem_forget(struct xr_mem *m, struct xr_buf *b)
{

	(void)xr_mem_wait(m, b);
	(void)unbind(m, b);
	give_back(&m->vram, &b->card, b->uses);
	b->on_card = b->was_used = false;
	if (b->listed)
		TAILQ_REMOVE(&m->bufs, b, link);
	b->listed = false;
}

int
xr_mem_empty(struct xr_mem *m)
{
	struct xr_buf *b;
	int error, first = 0;

	TAILQ_FOREACH(b, &m->bufs, link) {
		error = xr_mem_bring_home(m, b);
		if (error != 0 && first == 0)
			first = error;
	}
	while ((b = TAILQ_FIRST(&m->bufs)) != NULL)
		xr_mem_forget(m, b);
	return (first);
}

/* ── The try ─────────────────────────────────────────────────────────── */

static uint32_t
word(unsigned which, uint64_t i)
{

	return ((uint32_t)i * 0x9e3779b1u ^ (0x1f351f35u * (which + 1)));
}

static uint32_t
count_wrong(const uint32_t *p, unsigned which, uint64_t size)
{
	uint64_t i;
	uint32_t n = 0;

	for (i = 0; i < size / 4; i++)
		n += p[i] != word(which, i);
	return (n);
}

int
xr_mem_test(struct xr_mem *m, void *const pages[3], uint32_t *const cpu[3],
    uint64_t size, struct xr_mem_report *r)
{
	struct xr_buf b[3];
	const struct xr_engine_hw *hw = &m->gt->hw;
	const uint64_t end = m->vram.end;
	uint64_t at, i, t;
	unsigned k;
	int error = 0;

	memset(r, 0, sizeof(*r));
	if (size * 2 > end - m->vram.start)
		return (ENOSPC);
	memset(b, 0, sizeof(b));
	m->vram.end = m->vram.start + 2 * size;	/* two fit, the third not */
	for (k = 0; k < 3 && error == 0; k++) {
		b[k].size = size;
		b[k].align = PAGE;
		b[k].pages = pages[k];
		for (i = 0; i < size / 4; i++)
			cpu[k][i] = word(k, i);
		xr_mem_begin(m);
		t = hw->now_ns(hw->arg);
		error = xr_mem_place(m, &b[k], true, &at);
		if (k == 0)
			r->in_us = (unsigned)((hw->now_ns(hw->arg) - t) / 1000);
		if (error == 0 && !b[k].on_card)
			error = ENOSPC;
		if (error == 0)		/* only the card has it now */
			memset(cpu[k], 0xa5, size);
	}
	if (error == 0 && b[0].on_card)
		error = EIO;
	for (k = 0; k < 3 && error == 0; k++) {
		t = hw->now_ns(hw->arg);
		error = xr_mem_bring_home(m, &b[k]);
		if (k == 1)
			r->out_us = (unsigned)((hw->now_ns(hw->arg) - t) / 1000);
		if (error == 0)
			r->wrong += count_wrong(cpu[k], k, size);
	}
	for (k = 0; k < 3; k++)
		xr_mem_forget(m, &b[k]);
	m->vram.end = end;
	return (error != 0 ? error : r->wrong != 0 ? EIO : 0);
}
