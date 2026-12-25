/*
 * xdrm_radeon — a first try of the card's 3D engine: its command processor.
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The FreeBSD-X Project
 *
 * Everything the card draws in 3D goes through its command processor ("CP"):
 * two small processors that run AMD's programs (the "PFP" and "ME" microcode)
 * and take commands from a ring in memory. This loads the two programs,
 * starts the processor, has it write one register, and halts it again. It
 * draws nothing: no 3D state is set up, and the screen's part of the card is
 * not touched.
 *
 * The ring is in video memory, and the card's page table stays off (the try
 * refuses if it is on). Linux keeps the ring in main memory behind the page
 * table; whether the processor takes one in video memory, as the copy engine
 * does (xr_engine.c), is one of the things this is to find out.
 *
 * Registers, their order and the commands follow Linux 6.12 radeon (MIT):
 * evergreen.c (evergreen_cp_load_microcode, evergreen_cp_resume,
 * evergreen_cp_start, evergreen_gpu_init), r600.c (r600_ring_test), rv770.c
 * (r700_cp_stop), evergreend.h.
 */
#include "xr_cp.h"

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

#define GRBM_CNTL		0x8000u
#define GRBM_STATUS		0x8010u
#define  CP_BUSY		(1u << 29)
#define  CP_COHERENCY_BUSY	(1u << 28)
#define GRBM_SOFT_RESET		0x8020u
#define  RESET_CP		(1u << 0)
#define  RESET_PA		(1u << 5)
#define  RESET_SPI		(1u << 8)
#define  RESET_SH		(1u << 9)
#define  RESET_SX		(1u << 10)
#define  RESET_VGT		(1u << 14)
#define SCRATCH_REG0		0x8500u		/* seven of them, for anyone */
#define SCRATCH_UMSK		0x8540u
#define SCRATCH_ADDR		0x8544u
#define CP_SEM_WAIT_TIMER	0x85bcu
#define CP_SEM_INCOMPLETE	0x85c8u
#define CP_ME_CNTL		0x86d8u
#define  CP_ME_HALT		(1u << 28)
#define  CP_PFP_HALT		(1u << 26)
#define CP_RB_RPTR		0x8700u		/* words */
#define CP_RB_WPTR_DELAY	0x8704u
#define CP_QUEUE_THRESHOLDS	0x8760u
#define CP_MEQ_THRESHOLDS	0x8764u
#define CP_RB_BASE		0xc100u		/* address / 256 */
#define CP_RB_CNTL		0xc104u		/* log2(bytes / 8); a block's << 8 */
#define  RB_NO_UPDATE		(1u << 27)	/* no copy of the read pointer in memory */
#define  RB_RPTR_WR_ENA		(1u << 31)
#define CP_RB_RPTR_WR		0xc108u
#define CP_RB_RPTR_ADDR		0xc10cu
#define CP_RB_RPTR_ADDR_HI	0xc110u
#define CP_RB_WPTR		0xc114u		/* words */
#define CP_PFP_UCODE_ADDR	0xc150u
#define CP_PFP_UCODE_DATA	0xc154u
#define CP_ME_RAM_RADDR		0xc158u
#define CP_ME_RAM_WADDR		0xc15cu
#define CP_ME_RAM_DATA		0xc160u
#define CP_DEBUG		0xc1fcu

/* A command: its kind, and how many words follow its first. */
#define PACKET3(op, n)		((3u << 30) | (((op) & 0xffu) << 8) | \
				    (((n) & 0x3fffu) << 16))
#define P3_NOP			0x10u
#define P3_ME_INITIALIZE	0x44u
#define P3_SET_CONFIG_REG	0x68u		/* registers 0x8000-0xabff */
#define  CONFIG_REG_FIRST	0x8000u

#define RING_WORDS		(1u << 14)	/* 64 KB */
#define RING_CNTL		((9u << 8) | 13u)	/* blocks of 4 KB; 64 KB */
#define CONTEXTS		8u		/* Turks has that many */

/* Where things are in the scratch part. */
#define AT_RING			0u
#define AT_NOTES		(64u << 10)	/* what the card would copy out; unused */
#define NEEDED			(1u << 20)

/* Put back at the end. (CP_ME_CNTL is left halted, whatever it was.) */
static const uint32_t kept[] = {
	GRBM_CNTL, CP_QUEUE_THRESHOLDS, CP_MEQ_THRESHOLDS, CP_SEM_WAIT_TIMER,
	CP_SEM_INCOMPLETE, CP_RB_WPTR_DELAY, CP_RB_RPTR_ADDR,
	CP_RB_RPTR_ADDR_HI, SCRATCH_ADDR, SCRATCH_UMSK, CP_RB_BASE, CP_DEBUG,
	CP_RB_CNTL, SCRATCH_REG0
};
#define KEPT	(sizeof(kept) / sizeof(kept[0]))

struct cp {
	const struct xr_engine_hw *hw;
	volatile uint32_t *mem;		/* the scratch part */
	uint64_t base;			/* its address, as the card counts */
	uint32_t wptr;			/* words */
	uint32_t was[KEPT];
};

static void
say(const struct cp *c, const char *fmt, uint64_t a, uint64_t b)
{
	char line[160];

	if (c->hw->log == NULL)
		return;
	snprintf(line, sizeof(line), fmt, (unsigned long long)a,
	    (unsigned long long)b);
	c->hw->log(c->hw->arg, line);
}

static uint32_t rd(const struct cp *c, uint32_t r) { return (c->hw->rd(c->hw->arg, r)); }
static void wr(const struct cp *c, uint32_t r, uint32_t v) { c->hw->wr(c->hw->arg, r, v); }
static void wait_us(const struct cp *c, unsigned us) { c->hw->delay_us(c->hw->arg, us); }

static void
put(struct cp *c, uint32_t word)
{

	c->mem[AT_RING / 4 + c->wptr] = word;
	c->wptr = (c->wptr + 1) & (RING_WORDS - 1);
}

/* Run what was put, and wait until the processor has read it all. */
static bool
run(struct cp *c, unsigned most_ms)
{
	unsigned waited;

	wr(c, HDP_FLUSH, 1);
	wr(c, CP_RB_WPTR, c->wptr);
	(void)rd(c, CP_RB_WPTR);
	for (waited = 0; waited < most_ms * 20; waited++) {
		if ((rd(c, CP_RB_RPTR) & (RING_WORDS - 1)) == c->wptr)
			return (true);
		wait_us(c, 50);
	}
	say(c, "it stopped reading: at word %llu of %llu",
	    rd(c, CP_RB_RPTR) & (RING_WORDS - 1), c->wptr);
	return (false);
}

static void
load(const struct cp *c, uint32_t at, uint32_t data, const uint8_t *file,
    size_t bytes)
{
	size_t i;

	wr(c, at, 0);
	for (i = 0; i + 3 < bytes; i += 4)
		wr(c, data, (uint32_t)file[i] << 24 | (uint32_t)file[i + 1] << 16 |
		    (uint32_t)file[i + 2] << 8 | file[i + 3]);
}

/* Halted, an empty ring, and the registers as they were. */
static void
stop(struct cp *c, struct xr_cp_report *rep)
{
	unsigned i;

	wr(c, CP_ME_CNTL, CP_ME_HALT | CP_PFP_HALT);
	wr(c, SCRATCH_UMSK, 0);
	wait_us(c, 50);
	wr(c, CP_RB_CNTL, RING_CNTL | RB_NO_UPDATE | RB_RPTR_WR_ENA);
	wr(c, CP_RB_RPTR_WR, 0);
	wr(c, CP_RB_WPTR, 0);
	for (i = 0; i < KEPT; i++)
		wr(c, kept[i], c->was[i]);
	rep->restored = true;
	for (i = 0; i < KEPT; i++)
		if (rd(c, kept[i]) != c->was[i]) {
			say(c, "register 0x%llx reads 0x%llx,", kept[i],
			    rd(c, kept[i]));
			say(c, "  not 0x%llx as before", c->was[i], 0);
			rep->restored = false;
		}
	if ((rd(c, CP_ME_CNTL) & (CP_ME_HALT | CP_PFP_HALT)) !=
	    (CP_ME_HALT | CP_PFP_HALT)) {
		say(c, "it would not halt: control 0x%llx, status 0x%llx",
		    rd(c, CP_ME_CNTL), rd(c, GRBM_STATUS));
		rep->restored = false;
	}
	say(c, rep->restored ? "halted; its other registers are as they were" :
	    "halted, but its registers are NOT as they were", 0, 0);
}

int
xr_cp_try(const struct xr_engine_hw *hw, const struct xr_cp_fw *fw,
    struct xr_cp_report *rep)
{
	struct cp c;
	uint64_t vram_first, vram_last, t0;
	uint32_t i, loc, got;

	memset(rep, 0, sizeof(*rep));
	memset(&c, 0, sizeof(c));
	c.hw = hw;
	rep->reached = XR_CP_CHECKS;

	/* Checks: only reads. */
	loc = rd(&c, MC_VM_FB_LOCATION);
	vram_first = (uint64_t)(loc & 0xffff) << 24;
	vram_last = (((uint64_t)(loc >> 16) + 1) << 24) - 1;
	if (rd(&c, CONFIG_MEMSIZE) == 0 || rd(&c, CONFIG_MEMSIZE) == ~0u ||
	    vram_last <= vram_first) {
		say(&c, "the card is off or was never set up", 0, 0);
		return (ENODEV);
	}
	if (fw == NULL || fw->pfp == NULL || fw->me == NULL ||
	    fw->pfp_size != XR_CP_PFP_BYTES || fw->me_size != XR_CP_ME_BYTES) {
		say(&c, "its programs aren't the two files they should be"
		    " (%llu and %llu bytes)", fw != NULL ? fw->pfp_size : 0,
		    fw != NULL ? fw->me_size : 0);
		return (ENODEV);
	}
	if (hw->scratch_size < NEEDED || (hw->scratch & 0xffff) != 0 ||
	    hw->scratch + hw->scratch_size > hw->vram_size ||
	    vram_first + hw->scratch + hw->scratch_size - 1 > vram_last) {
		say(&c, "no room for the try in video memory", 0, 0);
		return (ENODEV);
	}
	if (((rd(&c, VM_CONTEXT0_CNTL) | rd(&c, VM_CONTEXT1_CNTL)) &
	    VM_ENABLE) != 0) {
		say(&c, "the card's page table is on (0x%llx, 0x%llx): something"
		    " else drives it", rd(&c, VM_CONTEXT0_CNTL),
		    rd(&c, VM_CONTEXT1_CNTL));
		return (ENODEV);
	}
	for (i = 0; i < KEPT; i++)
		c.was[i] = rd(&c, kept[i]);
	say(&c, "checks passed; processor control 0x%llx, card status 0x%llx",
	    rd(&c, CP_ME_CNTL), rd(&c, GRBM_STATUS));
	say(&c, "  its ring was: control 0x%llx, at 0x%llx00", c.was[12],
	    c.was[10]);
	c.mem = (volatile uint32_t *)(void *)((uint8_t *)hw->vram + hw->scratch);
	c.base = vram_first + hw->scratch;
	for (i = 0; i < RING_WORDS; i++)
		c.mem[AT_RING / 4 + i] = PACKET3(P3_NOP, 0x3fff);
	for (i = 0; i < 64; i++)
		c.mem[AT_NOTES / 4 + i] = 0;
	wr(&c, HDP_FLUSH, 1);
	if (c.mem[AT_RING / 4 + 5] != PACKET3(P3_NOP, 0x3fff)) {
		say(&c, "video memory does not keep what is written to it", 0, 0);
		return (ENODEV);
	}

	/* Its programs, with both processors halted. */
	rep->reached = XR_CP_LOAD;
	wr(&c, CP_ME_CNTL, CP_ME_HALT | CP_PFP_HALT);
	wr(&c, SCRATCH_UMSK, 0);
	wr(&c, CP_RB_CNTL, RB_NO_UPDATE | (15u << 8) | 3u);
	load(&c, CP_PFP_UCODE_ADDR, CP_PFP_UCODE_DATA, fw->pfp, fw->pfp_size);
	wr(&c, CP_PFP_UCODE_ADDR, 0);
	load(&c, CP_ME_RAM_WADDR, CP_ME_RAM_DATA, fw->me, fw->me_size);
	wr(&c, CP_PFP_UCODE_ADDR, 0);
	wr(&c, CP_ME_RAM_WADDR, 0);
	wr(&c, CP_ME_RAM_RADDR, 0);
	say(&c, "programs loaded: control 0x%llx, status 0x%llx",
	    rd(&c, CP_ME_CNTL), rd(&c, GRBM_STATUS));

	/* Start: what Linux sets of the card for it, a reset of the processor
	 * and what it feeds, the ring, and the command that starts it. */
	rep->reached = XR_CP_START;
	wr(&c, GRBM_CNTL, 0xff);
	wr(&c, CP_QUEUE_THRESHOLDS, 0x16u | (0x2bu << 8));
	wr(&c, CP_MEQ_THRESHOLDS, 0x30);
	wr(&c, GRBM_SOFT_RESET, RESET_CP | RESET_PA | RESET_SH | RESET_VGT |
	    RESET_SPI | RESET_SX);
	(void)rd(&c, GRBM_SOFT_RESET);
	wait_us(&c, 15000);
	wr(&c, GRBM_SOFT_RESET, 0);
	(void)rd(&c, GRBM_SOFT_RESET);
	wr(&c, CP_RB_CNTL, RING_CNTL);
	wr(&c, CP_SEM_WAIT_TIMER, 0);
	wr(&c, CP_SEM_INCOMPLETE, 0);
	wr(&c, CP_RB_WPTR_DELAY, 0);
	wr(&c, CP_RB_CNTL, RING_CNTL | RB_RPTR_WR_ENA);
	wr(&c, CP_RB_RPTR_WR, 0);
	wr(&c, CP_RB_WPTR, 0);
	wr(&c, CP_RB_RPTR_ADDR, (uint32_t)(c.base + AT_NOTES) & 0xfffffffcu);
	wr(&c, CP_RB_RPTR_ADDR_HI, (uint32_t)((c.base + AT_NOTES) >> 32) & 0xff);
	wr(&c, SCRATCH_ADDR, (uint32_t)((c.base + AT_NOTES + 1024) >> 8));
	wr(&c, SCRATCH_UMSK, 0);
	wait_us(&c, 1000);
	wr(&c, CP_RB_CNTL, RING_CNTL | RB_NO_UPDATE);
	wr(&c, CP_RB_BASE, (uint32_t)((c.base + AT_RING) >> 8));
	wr(&c, CP_DEBUG, (1u << 27) | (1u << 28));
	put(&c, PACKET3(P3_ME_INITIALIZE, 5));
	put(&c, 1);
	put(&c, 0);
	put(&c, CONTEXTS - 1);
	put(&c, 1u << 16);		/* (device id 1) */
	put(&c, 0);
	put(&c, 0);
	wr(&c, HDP_FLUSH, 1);
	wr(&c, CP_RB_WPTR, c.wptr);
	(void)rd(&c, CP_RB_WPTR);
	wr(&c, CP_ME_CNTL, 0xff);	/* (both run) */
	if (!run(&c, 200)) {
		say(&c, "not started: control 0x%llx, status 0x%llx",
		    rd(&c, CP_ME_CNTL), rd(&c, GRBM_STATUS));
		goto failed;
	}
	say(&c, "started: control 0x%llx, status 0x%llx", rd(&c, CP_ME_CNTL),
	    rd(&c, GRBM_STATUS));

	/* One register, as Linux tries a ring. */
	rep->reached = XR_CP_WORD;
	wr(&c, SCRATCH_REG0, 0xcafedead);
	put(&c, PACKET3(P3_SET_CONFIG_REG, 1));
	put(&c, (SCRATCH_REG0 - CONFIG_REG_FIRST) >> 2);
	put(&c, 0xdeadbeef);
	t0 = hw->now_ns(hw->arg);
	if (!run(&c, 200))
		goto failed;
	for (i = 0, got = 0; i < 4000; i++) {
		if ((got = rd(&c, SCRATCH_REG0)) == 0xdeadbeef)
			break;
		wait_us(&c, 50);
	}
	rep->word_us = (uint32_t)((hw->now_ns(hw->arg) - t0) / 1000);
	if (got != 0xdeadbeef) {
		say(&c, "the register it was to write reads 0x%llx; status"
		    " 0x%llx", got, rd(&c, GRBM_STATUS));
		goto failed;
	}
	say(&c, "it wrote the register, in %llu us; status 0x%llx",
	    rep->word_us, rd(&c, GRBM_STATUS));

	rep->reached = XR_CP_DONE;
	stop(&c, rep);
	return (rep->restored ? 0 : EIO);
failed:
	stop(&c, rep);
	return (EIO);
}
