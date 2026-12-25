/*
 * xdrm_radeon — a first try of the card's copy engine ("async DMA").
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The FreeBSD-X Project
 *
 * Turks has an engine beside its 3D one that copies and fills memory. It runs
 * commands from a ring in the card's memory and needs no firmware. This starts
 * it, has it write a word, fill and copy a rectangle, times it on a picture
 * the size of the screen, and stops it again.
 *
 * Everything is in video memory: the ring, and what is filled and copied. The
 * card's page table stays off (the try refuses if it is on), so the engine
 * cannot be given an address in main memory.
 *
 * Registers, their order and the commands follow Linux 6.12 radeon (MIT):
 * r600_dma.c, evergreen_dma.c, evergreen_cs.c, evergreend.h. Linux keeps the
 * ring in main memory, behind the page table; whether the engine takes one in
 * video memory is what this is to find out. Copying a rectangle in one
 * command came with the next generation: here it is a command a row.
 */
#include "xr_engine.h"

#ifdef _KERNEL
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#else
#include <errno.h>
#include <stdio.h>
#include <string.h>
#endif

#define CONFIG_MEMSIZE		0x5428u		/* MB */
#define MC_VM_FB_LOCATION	0x2024u		/* first, last: 16 MB units */
#define HDP_FLUSH		0x5480u		/* CPU and card agree on memory */
#define VM_CONTEXT0_CNTL	0x1410u
#define VM_CONTEXT1_CNTL	0x1414u
#define  VM_ENABLE		(1u << 0)
#define SRBM_SOFT_RESET		0x0e60u
#define  SOFT_RESET_DMA		(1u << 20)

#define DMA_RB_CNTL		0xd000u
#define  DMA_RB_ENABLE		(1u << 0)
#define DMA_RB_BASE		0xd004u		/* address / 256 */
#define DMA_RB_RPTR		0xd008u		/* bytes */
#define DMA_RB_WPTR		0xd00cu
#define DMA_RB_RPTR_ADDR_HI	0xd01cu
#define DMA_RB_RPTR_ADDR_LO	0xd020u
#define DMA_IB_CNTL		0xd024u
#define  DMA_IB_ENABLE		(1u << 0)
#define DMA_CNTL		0xd02cu
#define  CTXEMPTY_INT_ENABLE	(1u << 28)
#define DMA_STATUS		0xd034u
#define  DMA_IDLE		(1u << 0)
#define DMA_SEM_INCOMPLETE	0xd044u
#define DMA_SEM_WAIT_FAIL	0xd048u
#define DMA_MODE		0xd0bcu

#define CMD(c, n)		(((uint32_t)(c) << 28) | ((n) & 0xfffffu))
#define CMD_WRITE		0x2
#define CMD_COPY		0x3
#define CMD_FILL		0xd
#define CMD_NOP			0xf
#define CMD_MOST		0xfffffu	/* words in one command */

#define RING_LOG2		14		/* words: 64 KB */
#define RING_WORDS		(1u << RING_LOG2)
#define RING_BYTES_MASK		(RING_WORDS * 4 - 1)

/* Where things are in the scratch part. */
#define AT_RING			0u
#define AT_NOTES		(64u << 10)	/* the read pointer's copy, unused */
#define AT_WORD			(AT_NOTES + 64)
#define AT_RECTS		(1u << 20)	/* a small picture, 512 x 512 */
#define AT_FROM			(4ull << 20)	/* a screen's picture */
#define AT_TO			(16ull << 20)
#define RECT_PITCH		512u
#define RECT			128u

static const uint32_t kept[] = {
	DMA_SEM_INCOMPLETE, DMA_SEM_WAIT_FAIL, DMA_RB_CNTL, DMA_RB_RPTR_ADDR_HI,
	DMA_RB_RPTR_ADDR_LO, DMA_RB_BASE, DMA_IB_CNTL, DMA_CNTL, DMA_MODE
};

struct engine {
	const struct xr_engine_hw *hw;
	volatile uint32_t *mem;		/* the scratch part */
	uint64_t base;			/* its address, as the card counts */
	uint32_t wptr;			/* words */
	uint32_t was[sizeof(kept) / sizeof(kept[0])];
};

static void
say(const struct engine *e, const char *fmt, uint64_t a, uint64_t b)
{
	char line[160];

	if (e->hw->log == NULL)
		return;
	snprintf(line, sizeof(line), fmt, (unsigned long long)a,
	    (unsigned long long)b);
	e->hw->log(e->hw->arg, line);
}

static uint32_t rd(const struct engine *e, uint32_t r) { return (e->hw->rd(e->hw->arg, r)); }
static void wr(const struct engine *e, uint32_t r, uint32_t v) { e->hw->wr(e->hw->arg, r, v); }
static void flush(const struct engine *e) { wr(e, HDP_FLUSH, 1); }
static uint64_t now(const struct engine *e) { return (e->hw->now_ns(e->hw->arg)); }

static void
put(struct engine *e, uint32_t word)
{

	e->mem[(AT_RING / 4) + e->wptr] = word;
	e->wptr = (e->wptr + 1) & (RING_WORDS - 1);
}

/* Room for this many words more, with the engine at rest? (One is kept free.) */
static bool
fits(const struct engine *e, uint32_t words)
{

	(void)e;
	return (words < RING_WORDS - 1);
}

/* Run what was put, and wait for it. */
static bool
run(struct engine *e, unsigned most_ms)
{
	unsigned waited;

	flush(e);
	wr(e, DMA_RB_WPTR, (e->wptr << 2) & RING_BYTES_MASK);
	for (waited = 0; waited < most_ms * 20; waited++) {
		if ((rd(e, DMA_RB_RPTR) & RING_BYTES_MASK) >> 2 == e->wptr &&
		    (rd(e, DMA_STATUS) & DMA_IDLE) != 0) {
			flush(e);
			return (true);
		}
		e->hw->delay_us(e->hw->arg, 50);
	}
	say(e, "the engine did not finish: read pointer 0x%llx, status 0x%llx",
	    rd(e, DMA_RB_RPTR), rd(e, DMA_STATUS));
	return (false);
}

static void
fill(struct engine *e, uint64_t at, uint32_t value, uint32_t words)
{
	const uint64_t a = e->base + at;

	put(e, CMD(CMD_FILL, words));
	put(e, (uint32_t)a & 0xfffffffcu);
	put(e, value);
	put(e, ((uint32_t)(a >> 32) & 0xff) << 16);
}

static void
copy(struct engine *e, uint64_t to, uint64_t from, uint32_t words)
{
	const uint64_t d = e->base + to, s = e->base + from;

	put(e, CMD(CMD_COPY, words));
	put(e, (uint32_t)d & 0xfffffffcu);
	put(e, (uint32_t)s & 0xfffffffcu);
	put(e, (uint32_t)(d >> 32) & 0xff);
	put(e, (uint32_t)(s >> 32) & 0xff);
}

static void
stop(struct engine *e, struct xr_engine_report *rep)
{
	unsigned i;

	wr(e, DMA_RB_CNTL, rd(e, DMA_RB_CNTL) & ~DMA_RB_ENABLE);
	e->hw->delay_us(e->hw->arg, 50);
	if ((rd(e, DMA_STATUS) & DMA_IDLE) == 0) {
		/* As Linux resets it. */
		wr(e, SRBM_SOFT_RESET, rd(e, SRBM_SOFT_RESET) | SOFT_RESET_DMA);
		(void)rd(e, SRBM_SOFT_RESET);
		e->hw->delay_us(e->hw->arg, 50);
		wr(e, SRBM_SOFT_RESET, rd(e, SRBM_SOFT_RESET) & ~SOFT_RESET_DMA);
		(void)rd(e, SRBM_SOFT_RESET);
		e->hw->delay_us(e->hw->arg, 50);
		say(e, "the engine would not stop and was reset: status 0x%llx",
		    rd(e, DMA_STATUS), 0);
	}
	wr(e, DMA_RB_RPTR, 0);
	wr(e, DMA_RB_WPTR, 0);
	for (i = 0; i < sizeof(kept) / sizeof(kept[0]); i++)
		wr(e, kept[i], e->was[i] & (kept[i] == DMA_RB_CNTL ?
		    ~DMA_RB_ENABLE : ~0u));
	rep->restored = true;
	for (i = 0; i < sizeof(kept) / sizeof(kept[0]); i++)
		if (kept[i] != DMA_RB_CNTL && rd(e, kept[i]) != e->was[i]) {
			say(e, "register 0x%llx reads 0x%llx,", kept[i],
			    rd(e, kept[i]));
			say(e, "  not 0x%llx as before", e->was[i], 0);
			rep->restored = false;
		}
	if ((rd(e, DMA_RB_CNTL) & DMA_RB_ENABLE) != 0 ||
	    (rd(e, DMA_STATUS) & DMA_IDLE) == 0) {
		say(e, "still on or busy: control 0x%llx, status 0x%llx",
		    rd(e, DMA_RB_CNTL), rd(e, DMA_STATUS));
		rep->restored = false;
	}
	say(e, rep->restored ? "stopped; its registers are as they were" :
	    "stopped, but its registers are NOT as they were", 0, 0);
}

/* The small picture's pixel, as it should be before anything is drawn. */
static uint32_t
ground(uint32_t x, uint32_t y)
{

	return (0x40000000u | (y << 12) | x);
}

static bool
rect_is(const struct engine *e, uint32_t x0, uint32_t y0, uint32_t x1,
    uint32_t y1, uint32_t value, bool around, const char *what)
{
	const volatile uint32_t *p = e->mem + AT_RECTS / 4;
	uint32_t x, y, want, wrong = 0, first = 0;

	for (y = 0; y < RECT_PITCH; y++)
		for (x = 0; x < RECT_PITCH; x++) {
			if (x >= x0 && x < x1 && y >= y0 && y < y1)
				want = value != 0 ? value :
				    ground(x - x0, y - y0) ^ 0x00ffffffu;
			else if (around)
				want = ground(x, y);
			else
				continue;
			if (p[y * RECT_PITCH + x] != want && wrong++ == 0)
				first = y * RECT_PITCH + x;
		}
	if (wrong != 0) {
		char line[160];

		snprintf(line, sizeof(line), "%s: %u pixels wrong, the first at"
		    " %u,%u: 0x%08x", what, wrong, first % RECT_PITCH,
		    first / RECT_PITCH, p[first]);
		if (e->hw->log != NULL)
			e->hw->log(e->hw->arg, line);
	}
	return (wrong == 0);
}

int
xr_engine_try(const struct xr_engine_hw *hw, struct xr_engine_report *rep)
{
	struct engine e;
	const uint32_t fx = 40, fy = 24, cx = 300, cy = 310;
	const uint32_t value = 0xff2060c0u;
	uint64_t vram_first, vram_last, picture, t0;
	volatile uint32_t *from, *to;
	uint32_t i, x, y, loc, words, part;

	memset(rep, 0, sizeof(*rep));
	memset(&e, 0, sizeof(e));
	e.hw = hw;
	rep->reached = XR_ENGINE_CHECKS;

	/* Checks: only reads. */
	loc = rd(&e, MC_VM_FB_LOCATION);
	vram_first = (uint64_t)(loc & 0xffff) << 24;
	vram_last = (((uint64_t)(loc >> 16) + 1) << 24) - 1;
	say(&e, "video memory at 0x%llx-0x%llx, as the card counts", vram_first,
	    vram_last);
	picture = (uint64_t)hw->width * hw->height * 4;
	if (rd(&e, CONFIG_MEMSIZE) == 0 || rd(&e, CONFIG_MEMSIZE) == ~0u ||
	    vram_last <= vram_first) {
		say(&e, "the card is off or was never set up", 0, 0);
		return (ENODEV);
	}
	if (hw->scratch_size < XR_ENGINE_SCRATCH || (hw->scratch & 0xffff) != 0 ||
	    hw->scratch + hw->scratch_size > hw->vram_size ||
	    vram_first + hw->scratch + hw->scratch_size - 1 > vram_last ||
	    hw->width == 0 || hw->height == 0 ||
	    picture > AT_TO - AT_FROM || AT_TO + picture > hw->scratch_size) {
		say(&e, "no room for the try in video memory", 0, 0);
		return (ENODEV);
	}
	if (((rd(&e, VM_CONTEXT0_CNTL) | rd(&e, VM_CONTEXT1_CNTL)) &
	    VM_ENABLE) != 0) {
		say(&e, "the card's page table is on (0x%llx, 0x%llx): something"
		    " else drives it", rd(&e, VM_CONTEXT0_CNTL),
		    rd(&e, VM_CONTEXT1_CNTL));
		return (ENODEV);
	}
	if ((rd(&e, DMA_RB_CNTL) & DMA_RB_ENABLE) != 0 ||
	    (rd(&e, DMA_STATUS) & DMA_IDLE) == 0) {
		say(&e, "the engine is in use: control 0x%llx, status 0x%llx",
		    rd(&e, DMA_RB_CNTL), rd(&e, DMA_STATUS));
		return (ENODEV);
	}
	for (i = 0; i < sizeof(kept) / sizeof(kept[0]); i++)
		e.was[i] = rd(&e, kept[i]);
	say(&e, "checks passed; engine control 0x%llx, status 0x%llx",
	    e.was[2], rd(&e, DMA_STATUS));
	e.mem = (volatile uint32_t *)(void *)((uint8_t *)hw->vram + hw->scratch);
	e.base = vram_first + hw->scratch;

	/* Start: Linux's order. */
	rep->reached = XR_ENGINE_START;
	for (i = 0; i < RING_WORDS; i++)
		e.mem[AT_RING / 4 + i] = CMD(CMD_NOP, 0);
	for (i = 0; i < 32; i++)
		e.mem[AT_NOTES / 4 + i] = 0;
	flush(&e);
	if (e.mem[AT_RING / 4 + 5] != CMD(CMD_NOP, 0)) {
		say(&e, "video memory does not keep what is written to it", 0, 0);
		return (ENODEV);
	}
	wr(&e, DMA_SEM_INCOMPLETE, 0);
	wr(&e, DMA_SEM_WAIT_FAIL, 0);
	wr(&e, DMA_RB_CNTL, RING_LOG2 << 1);
	wr(&e, DMA_RB_RPTR, 0);
	wr(&e, DMA_RB_WPTR, 0);
	wr(&e, DMA_RB_RPTR_ADDR_HI, (uint32_t)((e.base + AT_NOTES) >> 32) & 0xff);
	wr(&e, DMA_RB_RPTR_ADDR_LO, (uint32_t)(e.base + AT_NOTES) & 0xfffffffcu);
	wr(&e, DMA_RB_BASE, (uint32_t)((e.base + AT_RING) >> 8));
	wr(&e, DMA_IB_CNTL, DMA_IB_ENABLE);
	wr(&e, DMA_CNTL, rd(&e, DMA_CNTL) & ~CTXEMPTY_INT_ENABLE);
	wr(&e, DMA_MODE, 1);
	wr(&e, DMA_RB_WPTR, 0);
	wr(&e, DMA_RB_CNTL, (RING_LOG2 << 1) | DMA_RB_ENABLE);
	say(&e, "started: control 0x%llx, status 0x%llx", rd(&e, DMA_RB_CNTL),
	    rd(&e, DMA_STATUS));

	/* One word, as Linux tries a ring. */
	rep->reached = XR_ENGINE_WORD;
	e.mem[AT_WORD / 4] = 0xcafedead;
	put(&e, CMD(CMD_WRITE, 1));
	put(&e, (uint32_t)(e.base + AT_WORD) & 0xfffffffcu);
	put(&e, (uint32_t)((e.base + AT_WORD) >> 32) & 0xff);
	put(&e, 0xdeadbeef);
	if (!run(&e, 200))
		goto failed;
	if (e.mem[AT_WORD / 4] != 0xdeadbeef) {
		say(&e, "the word it was to write reads 0x%llx",
		    e.mem[AT_WORD / 4], 0);
		goto failed;
	}
	say(&e, "it wrote a word: the engine runs from video memory", 0, 0);

	/* Fill a rectangle of a picture, a row at a time. */
	rep->reached = XR_ENGINE_FILL;
	for (y = 0; y < RECT_PITCH; y++)
		for (x = 0; x < RECT_PITCH; x++)
			e.mem[AT_RECTS / 4 + y * RECT_PITCH + x] = ground(x, y);
	for (y = 0; y < RECT; y++)
		fill(&e, AT_RECTS + ((uint64_t)(fy + y) * RECT_PITCH + fx) * 4,
		    value, RECT);
	if (!run(&e, 200))
		goto failed;
	if (!rect_is(&e, fx, fy, fx + RECT, fy + RECT, value, true, "fill"))
		goto failed;
	say(&e, "it filled a rectangle, and nothing around it", 0, 0);

	/* Copy one elsewhere: its own pixels, each different. */
	rep->reached = XR_ENGINE_COPY;
	for (y = 0; y < RECT; y++)
		for (x = 0; x < RECT; x++)
			e.mem[AT_RECTS / 4 + (fy + y) * RECT_PITCH + fx + x] =
			    ground(x, y) ^ 0x00ffffffu;
	for (y = 0; y < RECT; y++)
		copy(&e, AT_RECTS + ((uint64_t)(cy + y) * RECT_PITCH + cx) * 4,
		    AT_RECTS + ((uint64_t)(fy + y) * RECT_PITCH + fx) * 4, RECT);
	if (!run(&e, 200))
		goto failed;
	if (!rect_is(&e, cx, cy, cx + RECT, cy + RECT, 0, false, "copy") ||
	    !rect_is(&e, fx, fy, fx + RECT, fy + RECT, 0, false, "copy's source"))
		goto failed;
	/* Around both: the source put back as the ground, then the copy. */
	for (y = 0; y < RECT; y++)
		for (x = 0; x < RECT; x++)
			e.mem[AT_RECTS / 4 + (fy + y) * RECT_PITCH + fx + x] =
			    ground(fx + x, fy + y);
	flush(&e);
	if (!rect_is(&e, cx, cy, cx + RECT, cy + RECT, 0, true, "around the copy"))
		goto failed;
	say(&e, "it copied a rectangle, and nothing around it", 0, 0);

	/* A screen's picture: how long? */
	rep->reached = XR_ENGINE_TIMES;
	words = (uint32_t)(picture / 4);
	from = e.mem + AT_FROM / 4;
	to = e.mem + AT_TO / 4;
	for (i = 0; i < words; i++)
		from[i] = i * 2654435761u;
	flush(&e);
	t0 = now(&e);
	for (i = 0; i < words; i++)
		to[i] = from[i] ^ 1;	/* (the CPU's own, reading video memory) */
	flush(&e);
	rep->cpu_us = (uint32_t)((now(&e) - t0) / 1000);

	for (i = 0; i < words; i += part) {
		part = words - i < CMD_MOST ? words - i : CMD_MOST;
		copy(&e, AT_TO + (uint64_t)i * 4, AT_FROM + (uint64_t)i * 4, part);
	}
	t0 = now(&e);
	if (!run(&e, 2000))
		goto failed;
	rep->copy_us = (uint32_t)((now(&e) - t0) / 1000);
	for (i = 0; i < words; i += 4099)
		if (to[i] != i * 2654435761u) {
			say(&e, "the picture's copy differs at word %llu: 0x%llx",
			    i, to[i]);
			goto failed;
		}

	if (fits(&e, hw->height * 5)) {
		for (i = 0; i < words; i++)
			to[i] = 0;
		for (y = 0; y < hw->height; y++)
			copy(&e, AT_TO + (uint64_t)y * hw->width * 4,
			    AT_FROM + (uint64_t)y * hw->width * 4, hw->width);
		t0 = now(&e);
		if (!run(&e, 2000))
			goto failed;
		rep->rows_us = (uint32_t)((now(&e) - t0) / 1000);
		for (i = 0; i < words; i += 4099)
			if (to[i] != i * 2654435761u) {
				say(&e, "row by row, the copy differs at word "
				    "%llu: 0x%llx", i, to[i]);
				goto failed;
			}
	}

	for (i = 0; i < words; i += part) {
		part = words - i < CMD_MOST ? words - i : CMD_MOST;
		fill(&e, AT_TO + (uint64_t)i * 4, value, part);
	}
	t0 = now(&e);
	if (!run(&e, 2000))
		goto failed;
	rep->fill_us = (uint32_t)((now(&e) - t0) / 1000);
	for (i = 0; i < words; i += 4099)
		if (to[i] != value) {
			say(&e, "the picture's fill differs at word %llu: 0x%llx",
			    i, to[i]);
			goto failed;
		}
	say(&e, "a screen's picture: copied in %llu us as one, %llu us row by row",
	    rep->copy_us, rep->rows_us);
	say(&e, "filled in %llu us; the CPU copies it in %llu us", rep->fill_us,
	    rep->cpu_us);

	rep->reached = XR_ENGINE_DONE;
	stop(&e, rep);
	return (rep->restored ? 0 : EIO);
failed:
	stop(&e, rep);
	return (EIO);
}
