/*
 * xdrm_radeon — the 3D engine, on for as long as the driver wants it.
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The FreeBSD-X Project
 *
 * The card's page table and command processor are those of the tries
 * (xr_gart.c, xr_cp.c), which passed on the iMac; here they stay on. New here
 * are the "done" signals (the card writes a number to memory once all before
 * it is drawn), the interrupt that comes with one, and the recovery of an
 * engine that hangs while the screen is in use.
 *
 * Interrupts, as Linux 3.8's r600_irq_init and evergreen_irq_set: the card
 * writes what happened into a ring in memory, 16 bytes each, and raises one
 * message; it raises the next only once it is told how far the ring was
 * read. A program of AMD's (the "RLC") has to run for that. All interrupts of
 * the display are off: the driver doesn't use them.
 */
#include "xr_gt.h"

#ifdef _KERNEL
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#else
#include <errno.h>
#include <stdio.h>
#include <string.h>
#endif

#define IH_RB_CNTL		0x3e00u
#define  IH_RB_ENABLE		(1u << 0)
#define  IH_RB_SIZE(x)		((uint32_t)(x) << 1)	/* log2(words) */
#define  IH_WPTR_OVERFLOW_ENABLE (1u << 16)
#define  IH_WPTR_OVERFLOW_CLEAR	(1u << 31)
#define IH_RB_BASE		0x3e04u		/* address / 256 */
#define IH_RB_RPTR		0x3e08u		/* bytes */
#define IH_RB_WPTR		0x3e0cu
#define  RB_OVERFLOW		(1u << 0)
#define IH_RB_WPTR_ADDR_HI	0x3e10u
#define IH_RB_WPTR_ADDR_LO	0x3e14u
#define IH_CNTL			0x3e18u
#define  ENABLE_INTR		(1u << 0)
#define  RPTR_REARM		(1u << 4)
#define  MC_WRREQ_CREDIT(x)	((uint32_t)(x) << 15)
#define  MC_WR_CLEAN_CNT(x)	((uint32_t)(x) << 20)
#define RLC_CNTL		0x3f00u
#define  RLC_ENABLE		(1u << 0)
#define RLC_HB_CNTL		0x3f0cu
#define RLC_HB_BASE		0x3f10u
#define RLC_HB_WPTR_LSB_ADDR	0x3f14u
#define RLC_HB_WPTR_MSB_ADDR	0x3f18u
#define RLC_HB_WPTR		0x3f1cu
#define RLC_HB_RPTR		0x3f20u
#define RLC_UCODE_ADDR		0x3f2cu
#define RLC_UCODE_DATA		0x3f30u
#define RLC_MC_CNTL		0x3f44u
#define RLC_UCODE_CNTL		0x3f48u
#define INTERRUPT_CNTL		0x5468u
#define  IH_DUMMY_RD_OVERRIDE	(1u << 0)
#define  IH_REQ_NONSNOOP_EN	(1u << 3)
#define INTERRUPT_CNTL2		0x546cu		/* address / 256 */
#define GRBM_INT_CNTL		0x8060u
#define CP_INT_CNTL		0xc124u
#define  CNTX_BUSY_INT_ENABLE	(1u << 19)
#define  CNTX_EMPTY_INT_ENABLE	(1u << 20)
#define  TIME_STAMP_INT_ENABLE	(1u << 26)
#define  RB_INT_ENABLE		(1u << 31)
#define DMA_CNTL		0xd02cu
#define  TRAP_ENABLE		(1u << 0)
#define DC_HPD1_INT_CONTROL	0x6020u		/* six, 12 bytes apart */
#define  DC_HPDx_INT_EN		(1u << 16)
#define  DC_HPDx_RX_INT_EN	(1u << 24)
/* Of each of the six CRTCs: */
#define GRPH_INT_CONTROL	0x685cu
#define INT_MASK		0x6b40u

#define CP_NO_INTS		(CNTX_BUSY_INT_ENABLE | CNTX_EMPTY_INT_ENABLE)
#define CP_INTS			(CP_NO_INTS | RB_INT_ENABLE | TIME_STAMP_INT_ENABLE)

/* What happened, in an entry of the ring. */
#define SOURCE_CP_EOP		181u		/* a "done" signal */

/* Which of the given pages is what. */
#define PAGE_RING		1u		/* (0: the dummy page) */
#define PAGE_NOTES		(PAGE_RING + XR_CP_RING_PAGES)
#define PAGE_IH			(PAGE_NOTES + 1)
/* In the page the card copies out to; bytes. */
#define NOTES_SCRATCH		0u
#define NOTES_RPTR		1024u
#define NOTES_IH_WPTR		2048u
#define NOTES_DONE		3072u		/* the last "done" signal */
#define NOTES_NEVER		3584u		/* a word nobody writes */

#define IH_BYTES		(XR_GT_IH_PAGES * XR_GART_PAGE)
#define IH_LOG2_WORDS		14u
_Static_assert(IH_BYTES / 4 == 1u << IH_LOG2_WORDS, "the interrupts' ring");
#define SETTLE_MS		1000u		/* no drawing takes that long */

/* Where the six CRTCs' registers are (evergreen_reg.h). */
static const uint32_t crtc_at[6] = { 0, 0xc00, 0x9800, 0xa400, 0xb000, 0xbc00 };

/* Kept while the interrupts are on. The RLC's aren't: its program is
 * overwritten, so it stays stopped. */
static uint32_t
saved_reg(unsigned k)
{
	static const uint32_t one[] = { INTERRUPT_CNTL2, INTERRUPT_CNTL,
	    IH_RB_BASE, IH_RB_WPTR_ADDR_LO, IH_RB_WPTR_ADDR_HI, IH_RB_CNTL,
	    IH_CNTL, CP_INT_CNTL, GRBM_INT_CNTL, DMA_CNTL };
	const unsigned n = sizeof(one) / sizeof(one[0]);

	if (k < n)
		return (one[k]);
	k -= n;
	if (k < 6)
		return (DC_HPD1_INT_CONTROL + 12 * k);
	k -= 6;
	if (k < 6)
		return (INT_MASK + crtc_at[k]);
	k -= 6;
	return (k < 6 ? GRPH_INT_CONTROL + crtc_at[k] : 0);
}

static uint32_t rd(const struct xr_gt *g, uint32_t r) { return (g->hw.rd(g->hw.arg, r)); }
static void wr(const struct xr_gt *g, uint32_t r, uint32_t v) { g->hw.wr(g->hw.arg, r, v); }

static void
say(const struct xr_gt *g, const char *fmt, uint64_t a, uint64_t b)
{
	char line[160];

	if (g->hw.log == NULL)
		return;
	snprintf(line, sizeof(line), fmt, (unsigned long long)a,
	    (unsigned long long)b);
	g->hw.log(g->hw.arg, line);
}

static volatile uint32_t *
note(const struct xr_gt *g, uint32_t at)
{

	return ((volatile uint32_t *)g->pages.cpu[PAGE_NOTES] + at / 4);
}

/* Where a byte of the pages is, as the card counts addresses. */
static uint64_t
card_at(const struct xr_gt *g, unsigned page, uint32_t at)
{

	return (g->table.first + (uint64_t)page * XR_GART_PAGE + at);
}

/* ── Commands ────────────────────────────────────────────────────────── */

int
xr_gt_room(struct xr_gt *g, uint32_t words)
{
	const uint64_t t0 = g->hw.now_ns(g->hw.arg);

	words += 16;		/* the "done" signal */
	if (!g->on || words >= XR_CP_RING_WORDS)
		return (EIO);
	while (xr_cp_room(&g->cp) < words) {
		if (g->hw.now_ns(g->hw.arg) - t0 > SETTLE_MS * 1000000ull)
			return (ETIMEDOUT);
		g->hw.delay_us(g->hw.arg, 50);
	}
	return (0);
}

uint32_t
xr_gt_fence(struct xr_gt *g)
{

	xr_cp_put_fence(&g->cp, card_at(g, PAGE_NOTES, NOTES_DONE), ++g->seq);
	xr_cp_kick(&g->cp);
	return (g->seq);
}

bool
xr_gt_done(const struct xr_gt *g, uint32_t seq)
{

	return ((int32_t)(*note(g, NOTES_DONE) - seq) >= 0);
}

int
xr_gt_wait(struct xr_gt *g, uint32_t seq, unsigned ms)
{
	const uint64_t t0 = g->hw.now_ns(g->hw.arg);
	const bool sleeps = g->irq_on && g->irqs != NULL &&
	    g->irq_wait != NULL;
	unsigned seen;

	for (;;) {
		seen = sleeps ? g->irqs(g->hw.arg) : 0;
		if (xr_gt_done(g, seq))
			return (0);
		if (g->hw.now_ns(g->hw.arg) - t0 > ms * 1000000ull)
			return (ETIMEDOUT);
		/* (Not for ever: should one get lost.) */
		if (sleeps)
			g->irq_wait(g->hw.arg, seen, 10000);
		else
			g->hw.delay_us(g->hw.arg, 50);
	}
}

/* ── Interrupts ──────────────────────────────────────────────────────── */

bool
xr_gt_irq(struct xr_gt *g)
{
	volatile uint32_t *entry;
	uint32_t wptr;
	bool ours = false;

	if (!g->irq_on)
		return (false);
	/* Reading it from the card, and not from memory, has what the card
	 * wrote to the ring before it arrive first. */
	while ((wptr = rd(g, IH_RB_WPTR)) != ~0u) {
		if ((wptr & RB_OVERFLOW) != 0) {
			g->lost_irqs++;
			g->ih_rptr = (wptr + 16) & (IH_BYTES - 1) & ~15u;
			wr(g, IH_RB_CNTL, rd(g, IH_RB_CNTL) |
			    IH_WPTR_OVERFLOW_CLEAR);
		}
		wptr &= (IH_BYTES - 1) & ~15u;
		if (wptr == g->ih_rptr)
			break;
		ours = true;
		__sync_synchronize();
		while (g->ih_rptr != wptr) {
			entry = (volatile uint32_t *)g->pages.cpu[PAGE_IH +
			    g->ih_rptr / XR_GART_PAGE] +
			    g->ih_rptr % XR_GART_PAGE / 4;
			if ((entry[0] & 0xff) == SOURCE_CP_EOP)
				g->done_irqs++;
			else
				g->other_irqs++;
			g->ih_rptr = (g->ih_rptr + 16) & (IH_BYTES - 1);
		}
		wr(g, IH_RB_RPTR, wptr);	/* (and the next may come) */
	}
	return (ours);
}

/* r600_disable_interrupts */
static void
ih_off(struct xr_gt *g)
{

	wr(g, IH_RB_CNTL, rd(g, IH_RB_CNTL) & ~IH_RB_ENABLE);
	wr(g, IH_CNTL, rd(g, IH_CNTL) & ~ENABLE_INTR);
	(void)rd(g, IH_CNTL);
	wr(g, IH_RB_RPTR, 0);
	wr(g, IH_RB_WPTR, 0);
	g->ih_rptr = 0;
}

/* evergreen_disable_interrupt_state: nothing raises one. */
static void
sources_off(struct xr_gt *g)
{
	unsigned i;

	wr(g, CP_INT_CNTL, CP_NO_INTS);
	wr(g, DMA_CNTL, rd(g, DMA_CNTL) & ~TRAP_ENABLE);
	wr(g, GRBM_INT_CNTL, 0);
	for (i = 0; i < 6; i++) {
		wr(g, INT_MASK + crtc_at[i], 0);
		wr(g, GRPH_INT_CONTROL + crtc_at[i], 0);
		wr(g, DC_HPD1_INT_CONTROL + 12 * i,
		    rd(g, DC_HPD1_INT_CONTROL + 12 * i) &
		    ~(DC_HPDx_INT_EN | DC_HPDx_RX_INT_EN));
	}
}

/* r600_rlc_init, for this card. */
static void
rlc_start(struct xr_gt *g)
{
	const uint8_t *p = g->rlc;
	uint32_t i;

	say(g, "the interrupts' program: its control was 0x%llx",
	    rd(g, RLC_CNTL), 0);
	wr(g, RLC_CNTL, 0);
	wr(g, RLC_HB_CNTL, 0);
	wr(g, RLC_HB_BASE, 0);
	wr(g, RLC_HB_RPTR, 0);
	wr(g, RLC_HB_WPTR, 0);
	wr(g, RLC_HB_WPTR_LSB_ADDR, 0);
	wr(g, RLC_HB_WPTR_MSB_ADDR, 0);
	wr(g, RLC_MC_CNTL, 0);
	wr(g, RLC_UCODE_CNTL, 0);
	for (i = 0; i < XR_GT_RLC_BYTES / 4; i++, p += 4) {
		wr(g, RLC_UCODE_ADDR, i);
		wr(g, RLC_UCODE_DATA, (uint32_t)p[0] << 24 |
		    (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]);
	}
	wr(g, RLC_UCODE_ADDR, 0);
	wr(g, RLC_CNTL, RLC_ENABLE);
}

/* r600_irq_init, r600_enable_interrupts, evergreen_irq_set. */
static void
irqs_on(struct xr_gt *g)
{
	unsigned i;

	for (i = 0; i < XR_GT_SAVED && saved_reg(i) != 0; i++)
		g->saved[i] = rd(g, saved_reg(i));
	g->irq_saved = true;
	ih_off(g);
	rlc_start(g);
	/* (Where it reads for nothing: any address of ours will do.) */
	wr(g, INTERRUPT_CNTL2, (uint32_t)(card_at(g, PAGE_IH, 0) >> 8));
	wr(g, INTERRUPT_CNTL, rd(g, INTERRUPT_CNTL) &
	    ~(IH_DUMMY_RD_OVERRIDE | IH_REQ_NONSNOOP_EN));
	wr(g, IH_RB_BASE, (uint32_t)(card_at(g, PAGE_IH, 0) >> 8));
	wr(g, IH_RB_WPTR_ADDR_LO, (uint32_t)card_at(g, PAGE_NOTES,
	    NOTES_IH_WPTR) & 0xfffffffcu);
	wr(g, IH_RB_WPTR_ADDR_HI, (uint32_t)(card_at(g, PAGE_NOTES,
	    NOTES_IH_WPTR) >> 32) & 0xff);
	wr(g, IH_RB_CNTL, IH_WPTR_OVERFLOW_ENABLE | IH_WPTR_OVERFLOW_CLEAR |
	    IH_RB_SIZE(IH_LOG2_WORDS));
	wr(g, IH_RB_RPTR, 0);
	wr(g, IH_RB_WPTR, 0);
	wr(g, IH_CNTL, MC_WRREQ_CREDIT(0x10) | MC_WR_CLEAN_CNT(0x10) |
	    RPTR_REARM);
	sources_off(g);
	g->irq_on = true;	/* before one can come */
	__sync_synchronize();
	wr(g, IH_CNTL, rd(g, IH_CNTL) | ENABLE_INTR);
	wr(g, IH_RB_CNTL, rd(g, IH_RB_CNTL) | IH_RB_ENABLE);
	wr(g, CP_INT_CNTL, CP_INTS);
	(void)rd(g, CP_INT_CNTL);
}

/* False if a register isn't as it was. */
static bool
irqs_off(struct xr_gt *g)
{
	unsigned i;
	bool ok = true;

	g->irq_on = false;
	if (!g->irq_saved)
		return (true);
	g->irq_saved = false;
	ih_off(g);
	sources_off(g);
	wr(g, RLC_CNTL, 0);
	for (i = 0; i < XR_GT_SAVED && saved_reg(i) != 0; i++)
		wr(g, saved_reg(i), g->saved[i]);
	for (i = 0; i < XR_GT_SAVED && saved_reg(i) != 0; i++)
		/* (That one bit is a command, not kept.) */
		if (((rd(g, saved_reg(i)) ^ g->saved[i]) &
		    ~(saved_reg(i) == IH_RB_CNTL ? IH_WPTR_OVERFLOW_CLEAR :
		    0)) != 0) {
			say(g, "register 0x%llx reads 0x%llx,", saved_reg(i),
			    rd(g, saved_reg(i)));
			say(g, "  not 0x%llx as before", g->saved[i], 0);
			ok = false;
		}
	return (ok);
}

void
xr_gt_irqs(struct xr_gt *g, bool on)
{

	if (!on) {
		if (!irqs_off(g))
			g->dirty = true;
	} else if (g->on && !g->irq_on && g->rlc != NULL &&
	    g->rlc_size == XR_GT_RLC_BYTES)
		irqs_on(g);
}

/* ── On and off ──────────────────────────────────────────────────────── */

/* The processor started, the engine set up, and a first "done" signal. */
static bool
begin(struct xr_gt *g)
{
	uint32_t us;

	if (!xr_cp_start(&g->cp) || !xr_cp_word(&g->cp, &us))
		return (false);
	if (g->irq_on)
		wr(g, CP_INT_CNTL, CP_INTS);	/* (the reset cleared it) */
	xr_cp_set_up(&g->cp);
	if (xr_gt_wait(g, xr_gt_fence(g), SETTLE_MS) != 0) {
		say(g, "no \"done\" signal: memory has %llu, not %llu",
		    *note(g, NOTES_DONE), g->seq);
		return (false);
	}
	return (true);
}

int
xr_gt_start(struct xr_gt *g)
{
	struct xr_cp_ring *c = &g->cp;
	unsigned i, k;

	if (g->on)
		return (0);
	g->dirty = false;
	if (!xr_cp_fw_ok(&g->fw) || g->pages.count != XR_GT_PAGES ||
	    g->hw.scratch_size < XR_GT_VRAM) {
		say(g, "no 3D: its programs, pages or video memory aren't what"
		    " they should be", 0, 0);
		return (ENODEV);
	}
	if (!xr_gart_check(&g->table, &g->hw, &g->pages, XR_GT_RANGE))
		return (ENODEV);
	memset(c, 0, sizeof(*c));
	c->hw = &g->hw;
	if (!xr_cp_at_rest(c) && !xr_cp_reset(c)) {
		say(g, "no 3D: the engine doesn't come to rest", 0, 0);
		return (ENODEV);
	}
	xr_cp_keep(c);
	c->mem = (volatile uint32_t *)(void *)((uint8_t *)g->hw.vram +
	    g->hw.scratch + XR_GART_ROOM(XR_GT_RANGE));
	c->base = g->table.table_at + XR_GART_ROOM(XR_GT_RANGE);
	for (i = 0; i < XR_CP_RING_PAGES; i++)
		c->ring[i] = (volatile uint32_t *)g->pages.cpu[PAGE_RING + i];
	c->ring_at = card_at(g, PAGE_RING, 0);
	c->scratch_at = card_at(g, PAGE_NOTES, NOTES_SCRATCH);
	c->rptr_at = card_at(g, PAGE_NOTES, NOTES_RPTR);
	c->notes = true;
	for (k = 0; k < g->pages.count; k++)
		for (i = 0; i < XR_GART_PAGE / 4; i++)
			((volatile uint32_t *)g->pages.cpu[k])[i] = 0;
	g->seq = 0;

	g->on = true;
	if (!xr_gart_fill(&g->table) || !xr_gart_on(&g->table))
		goto failed;
	/* What it refused when it was on before is not this time's. */
	{
		uint32_t page, old = xr_gart_refused_new(&g->table, &page);

		if (old != 0)
			say(g, "the page table had refused an access before "
			    "now: status 0x%llx, page 0x%llx", old, page);
	}
	xr_cp_load(c, &g->fw);
	if (!begin(g))
		goto failed;
	say(g, "the 3D engine is on", 0, 0);
	return (0);
failed:
	say(g, "no 3D: it did not start", 0, 0);
	xr_gt_stop(g);
	return (EIO);
}

void
xr_gt_stop(struct xr_gt *g)
{
	bool ok;

	if (!g->on)
		return;
	/* (Nothing was asked of a table that never came on.) */
	if (g->table.begun && !xr_gt_done(g, g->seq) &&
	    xr_gt_wait(g, g->seq, SETTLE_MS) != 0 && !xr_cp_reset(&g->cp))
		g->dirty = true;
	ok = irqs_off(g);
	if (!xr_cp_stop(&g->cp))
		ok = false;
	if (!xr_cp_at_rest(&g->cp))
		ok = false;
	if (!xr_gart_off(&g->table))
		ok = false;
	if (!ok)
		g->dirty = true;
	g->on = false;
	say(g, g->dirty ? "the 3D engine is off, but NOT as it was found" :
	    "the 3D engine is off, as it was found", 0, 0);
}

int
xr_gt_recover(struct xr_gt *g)
{

	if (!g->on)
		return (EIO);
	g->resets++;
	g->hung_after = *note(g, NOTES_DONE);
	say(g, "the 3D engine hangs: at \"done\" signal %llu of %llu",
	    *note(g, NOTES_DONE), g->seq);
	if (xr_cp_reset(&g->cp)) {
		*note(g, NOTES_DONE) = g->seq;
		__sync_synchronize();
		if (begin(g)) {
			say(g, "it runs again", 0, 0);
			return (0);
		}
	}
	say(g, "it does NOT run again: 3D is off", 0, 0);
	xr_gt_stop(g);
	return (EIO);
}

/* ── The test ────────────────────────────────────────────────────────── */

static int
draw(struct xr_gt *g, uint32_t *took_us)
{
	uint64_t t0;
	uint32_t seq;
	int error;

	if ((error = xr_gt_room(g, 2048)) != 0)
		return (error);
	xr_cp_try_prepare(&g->cp);
	t0 = g->hw.now_ns(g->hw.arg);
	xr_cp_try_put(&g->cp, false);
	xr_cp_try_put(&g->cp, true);
	seq = xr_gt_fence(g);
	if ((error = xr_gt_wait(g, seq, SETTLE_MS)) != 0) {
		say(g, "the drawing hangs", 0, 0);
		return (error);
	}
	*took_us = (uint32_t)((g->hw.now_ns(g->hw.arg) - t0) / 1000);
	return (xr_cp_try_right(&g->cp) ? 0 : EIO);
}

int
xr_gt_test(struct xr_gt *g, bool hang, struct xr_gt_report *rep)
{
	const unsigned before = g->done_irqs;
	uint64_t t0;
	uint32_t us, page_no;
	unsigned i;
	int error;

	memset(rep, 0, sizeof(*rep));
	if (!g->on)
		return (EIO);
	if ((error = draw(g, &rep->draw_us)) == ETIMEDOUT) {
		(void)xr_gt_recover(g);
		return (EIO);
	}
	rep->drew = error == 0;
	for (i = 0; g->irq_on && i < 100 && g->done_irqs == before; i++)
		g->hw.delay_us(g->hw.arg, 1000);
	rep->interrupts = g->done_irqs != before;
	say(g, rep->drew ? "it drew right, in %llu us; interrupts so far: %llu" :
	    "it drew WRONG, in %llu us; interrupts so far: %llu", rep->draw_us,
	    g->done_irqs);
	if (hang && rep->drew) {
		say(g, "now it is hung on purpose", 0, 0);
		*note(g, NOTES_NEVER) = 0;
		if ((error = xr_gt_room(g, 16)) != 0)
			return (error);
		xr_cp_put_wait(&g->cp, card_at(g, PAGE_NOTES, NOTES_NEVER), 1);
		rep->hung = xr_gt_wait(g, xr_gt_fence(g), 200) == ETIMEDOUT;
		if (!rep->hung) {
			say(g, "it did not hang", 0, 0);
			return (EIO);
		}
		t0 = g->hw.now_ns(g->hw.arg);
		rep->recovered = xr_gt_recover(g) == 0;
		rep->recover_us = (uint32_t)((g->hw.now_ns(g->hw.arg) - t0) /
		    1000);
		if (!rep->recovered)
			return (EIO);
		if ((error = draw(g, &us)) == ETIMEDOUT) {
			(void)xr_gt_recover(g);
			return (EIO);
		}
		rep->drew_after = error == 0;
		say(g, rep->drew_after ? "after %llu us it ran again, and drew"
		    " right" : "after %llu us it ran again, but drew WRONG",
		    rep->recover_us, 0);
	}
	rep->refused = xr_gart_refused_new(&g->table, &page_no);
	if (rep->refused != 0)
		say(g, "the page table refused an access: status 0x%llx, page"
		    " 0x%llx", rep->refused, page_no);
	return (rep->drew && rep->refused == 0 &&
	    (!hang || rep->drew_after) ? 0 : EIO);
}
