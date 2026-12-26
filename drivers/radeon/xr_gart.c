/*
 * xdrm_radeon — a first try of the card's page table ("GART"), with which it
 * reaches the machine's own memory.
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The FreeBSD-X Project
 *
 * The card reaches its video memory by itself. The machine's memory it
 * reaches only through a page table of its own ("VM context 0"): a range of
 * the addresses it counts with, and for each 4 KB of that range an entry of
 * 64 bits that says which page of the machine's memory is meant. This builds
 * such a table, tells the card to use it, and proves both directions with the
 * command processor (xr_cp.c): the processor is started with its ring in the
 * machine's memory and writes a register it was told to (the card reads
 * through the table), and then copies its read pointer, and the register it
 * wrote, out to another page (the card writes through the table). At the end
 * the processor is halted, the table is off, and every register is as it was.
 *
 * The table itself is in video memory, as Linux has it, in the scratch part.
 * The range is 16 MB and begins right after the end of video memory as the
 * card counts addresses (MC_VM_FB_LOCATION's end + 1). Linux places its range
 * beside video memory too, before or after it (radeon_gtt_location, which is
 * in radeon_device.c and not among the files this was written from); here
 * the place is fixed for the try.
 *
 * The pages: the first given is the "dummy" page. Every entry no page is
 * bound to names it, without the "valid" bit, and the card is told to send
 * what falls outside the range to it: both as Linux does. Page k of the others
 * is entry k of the table, so the card has it at the range's start + k * 4096:
 * 1 to 16 are the ring, 17 is where the card copies things out to, and the
 * rest are there to see that the card leaves them alone.
 *
 * What is NOT done, on purpose: Linux's evergreen_mc_program, but for one
 * part of it. The screen is read out of video memory through the same memory
 * controller, so where video memory is (MC_VM_FB_LOCATION) and the CPU's
 * window (HDP_NONSURFACE_*) stay as the firmware left them, and the display
 * is not stopped for it. But Linux's page table counts on the "system
 * aperture" (MC_VM_SYSTEM_APERTURE_*): the mode it sets in the seven "L1 TLB"
 * controls (SYSTEM_ACCESS_MODE_NOT_IN_SYS; the names are all the files say of
 * it) is understood as: an address inside the system aperture is taken as it
 * is, one outside goes through the table. Linux sets the aperture to video
 * memory just before (evergreen_mc_program, the branch for a card not on
 * AGP). So:
 *  - An aperture that is set as found (its first or last page not 0) is only
 *    read: the try refuses, with nothing written, unless it covers the video
 *    memory the card has and ends before the range of the table.
 *  - An aperture never set (first and last page both 0, as the firmware of
 *    the iMac leaves it) with all seven L1 TLB controls off as found: the try
 *    sets it itself, as Linux does: from where video memory begins to the
 *    last byte of the video memory the card has (CONFIG_MEMSIZE; never
 *    beyond MC_VM_FB_LOCATION's end, after which the table's range begins,
 *    which must stay outside. Linux has mc.vram_end there, which is the same
 *    unless it took less memory than the card has), and as the address for
 *    what is not mapped one in the scratch part, 32 KB after the table
 *    (Linux: its "vram_scratch" page). The three are written before any L1
 *    TLB control is on, read back (if one did not take its value they are
 *    put back and the try ends there), and put back last, once the seven
 *    controls are as found and read back as off. That writing them is safe
 *    while every L1 TLB is off rests on this: an aperture nothing consults
 *    changes nothing. It is an assumption from the registers' names, as the
 *    meaning of the mode is.
 *  - Never set, but with an L1 TLB on as found: refused.
 * With the aperture over video memory, Linux's value for the L1 TLB controls
 * leaves video memory reached as before, and is written unchanged; the values
 * found are logged.
 *
 * Not confirmed from the Linux files at hand, and so to be found out by a
 * run or looked up: the entry's layout beyond the flag bits (the function
 * that makes one for this family, rs600_gart_get_page_entry in rs600.c, is
 * not among them: the address with its low 12 bits clear, "system" always,
 * and "valid", "readable", "writeable", "snooped" as asked for, as
 * remembered); that a dummy entry is made with no flag asked for
 * (radeon_dummy_page_init in radeon_device.c, as remembered;
 * RADEON_GART_PAGE_DUMMY is 0 in radeon.h); that pages of ordinary memory
 * are bound valid, readable, writeable and snooped (radeon_ttm.c, as
 * remembered); the two registers that say which access the card refused for
 * context 0 (0x14d8 and 0x14f8: evergreend.h and nid.h name only context
 * 1's, 0x14dc and 0x14fc, four above each; all four are only read and
 * logged); and how often the processor copies its read pointer out (the try
 * sends more than 4 KB of commands, the "block" its ring control names, and
 * takes any copy up to where the ring was filled).
 *
 * From the kernel module (a later step) this is meant to be called at attach,
 * where xr_cp_try would be, with the display left alone: hw as for
 * xr_engine_try; the pages from bus_dma (a tag with 4 KB alignment, lowaddr
 * below 2^40, then bus_dmamem_alloc and bus_dmamap_load, the segments cut
 * into pages of 4 KB), ordinary cached memory; and the card allowed to
 * address memory itself (pci_enable_busmaster), which nothing here can check.
 *
 * Registers, their values and their order follow Linux 6.12 radeon (MIT):
 * evergreen.c (evergreen_pcie_gart_enable, evergreen_pcie_gart_disable,
 * evergreen_pcie_gart_tlb_flush; evergreen_cp_resume for what the processor
 * copies out), radeon_gart.c (radeon_gart_init, radeon_gart_bind), radeon.h
 * (R600_PTE_*, RADEON_GART_PAGE_*, RADEON_WB_*), evergreend.h, nid.h.
 */
#include "xr_gart.h"
#include "xr_gart_table.h"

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
#define MC_VM_SYSTEM_APERTURE_LOW_ADDR 0x2034u	/* pages; only read */
#define MC_VM_SYSTEM_APERTURE_HIGH_ADDR 0x2038u	/* its last page; only read */
#define MC_VM_SYSTEM_APERTURE_DEFAULT_ADDR 0x203cu	/* only read */
#define HDP_FLUSH		0x5480u		/* CPU and card agree on memory */

#define VM_L2_CNTL		0x1400u
#define  ENABLE_L2_CACHE	(1u << 0)
#define  ENABLE_L2_FRAGMENT_PROCESSING (1u << 1)
#define  ENABLE_L2_PTE_CACHE_LRU_UPDATE_BY_WRITE (1u << 9)
#define  EFFECTIVE_L2_QUEUE_SIZE(x) ((uint32_t)(x) << 14)
#define VM_L2_CNTL2		0x1404u
#define VM_L2_CNTL3		0x1408u
#define  CACHE_UPDATE_MODE(x)	((uint32_t)(x) << 6)
#define VM_L2_STATUS		0x140cu		/* only read */
#define VM_CONTEXT0_CNTL	0x1410u
#define  ENABLE_CONTEXT		(1u << 0)
#define  RANGE_PROTECTION_FAULT_ENABLE_DEFAULT (1u << 4)
#define VM_CONTEXT1_CNTL	0x1414u
#define VM_CONTEXT0_REQUEST_RESPONSE 0x1470u
#define  RESPONSE_TYPE(x)	(((x) >> 4) & 0xfu)
/* Which access was refused, and where. Context 1's are in Linux's headers;
 * context 0's are taken to be the four bytes before each: not confirmed. */
/* (Bit 0 has it forget what it refused: Linux does that for context 1, at
 * 0x1434: evergreen_irq_process. For context 0 it is taken to be the same.) */
#define VM_CONTEXT0_CNTL2	0x1430u
#define VM_CONTEXT0_PROTECTION_FAULT_STATUS 0x14d8u
#define VM_CONTEXT1_PROTECTION_FAULT_STATUS 0x14dcu
#define VM_CONTEXT0_PROTECTION_FAULT_ADDR 0x14f8u
#define VM_CONTEXT1_PROTECTION_FAULT_ADDR 0x14fcu
#define VM_CONTEXT0_PROTECTION_FAULT_DEFAULT_ADDR 0x1518u	/* a page */
#define VM_CONTEXT0_PAGE_TABLE_BASE_ADDR 0x153cu	/* the table's page */
#define VM_CONTEXT0_PAGE_TABLE_START_ADDR 0x155cu	/* the range's first page */
#define VM_CONTEXT0_PAGE_TABLE_END_ADDR 0x157cu	/* and its last */
/* The seven "L1 TLB" controls a Turks has. */
#define MC_VM_MB_L1_TLB0_CNTL	0x2234u		/* four, to 0x2240 */
#define MC_VM_MD_L1_TLB0_CNTL	0x2654u		/* three, to 0x265c */
#define  ENABLE_L1_TLB		(1u << 0)
#define  ENABLE_L1_FRAGMENT_PROCESSING (1u << 1)
#define  SYSTEM_ACCESS_MODE_NOT_IN_SYS (3u << 3)
#define  SYSTEM_APERTURE_UNMAPPED_ACCESS_PASS_THRU (0u << 5)
#define  EFFECTIVE_L1_TLB_SIZE(x) ((uint32_t)(x) << 15)
#define  EFFECTIVE_L1_QUEUE_SIZE(x) ((uint32_t)(x) << 18)

/* Linux's values. */
#define L2_ON			(ENABLE_L2_CACHE | ENABLE_L2_FRAGMENT_PROCESSING | \
				    ENABLE_L2_PTE_CACHE_LRU_UPDATE_BY_WRITE | \
				    EFFECTIVE_L2_QUEUE_SIZE(7))
#define L2_OFF			(ENABLE_L2_FRAGMENT_PROCESSING | \
				    EFFECTIVE_L2_QUEUE_SIZE(7))
#define L2_CNTL3		CACHE_UPDATE_MODE(2)	/* (and bank 0) */
#define TLB_OFF			(EFFECTIVE_L1_TLB_SIZE(5) | \
				    EFFECTIVE_L1_QUEUE_SIZE(5))
#define TLB_ON			(ENABLE_L1_TLB | ENABLE_L1_FRAGMENT_PROCESSING | \
				    SYSTEM_ACCESS_MODE_NOT_IN_SYS | \
				    SYSTEM_APERTURE_UNMAPPED_ACCESS_PASS_THRU | \
				    TLB_OFF)

/* An entry of the table (radeon.h, R600_PTE_*). */
#define PTE_VALID		(1ull << 0)
#define PTE_SYSTEM		(1ull << 1)	/* a page of the machine's memory */
#define PTE_SNOOPED		(1ull << 2)
#define PTE_READABLE		(1ull << 5)
#define PTE_WRITEABLE		(1ull << 6)
#define PTE_PAGE		(PTE_VALID | PTE_SYSTEM | PTE_SNOOPED | \
				    PTE_READABLE | PTE_WRITEABLE)
#define PTE_DUMMY		PTE_SYSTEM

/* Of the processor, for the log only. */
#define GRBM_STATUS		0x8010u
#define  CP_BUSY		(1u << 29)
#define  GUI_ACTIVE		(1u << 31)
#define CP_ME_CNTL		0x86d8u
#define  CP_ME_HALT		(1u << 28)
#define  CP_PFP_HALT		(1u << 26)
#define CP_RB_RPTR		0x8700u
#define PACKET3_NOP_ALL		(0xc0001000u | (0x3fffu << 16))

#define TRY_RANGE		(16ull << 20)	/* what the try maps */
#define ADDRESS_BITS		40		/* the card's, and the bus's for it */

/* Which of the given pages is what. */
#define PAGE_DUMMY		0u
#define PAGE_RING		1u		/* XR_CP_RING_PAGES of them */
#define PAGE_NOTES		(PAGE_RING + XR_CP_RING_PAGES)
#define PAGE_OTHERS		(PAGE_NOTES + 1)
/* In the page the card copies out to (Linux's RADEON_WB_*_OFFSET): */
#define NOTES_SCRATCH		0u		/* the scratch registers, from here */
#define NOTES_RPTR		1024u		/* the ring's read pointer */

/* Put back at the end, in this order: the table's switch last. */
static const uint32_t kept[] = {
	MC_VM_MD_L1_TLB0_CNTL, MC_VM_MD_L1_TLB0_CNTL + 4,
	MC_VM_MD_L1_TLB0_CNTL + 8, MC_VM_MB_L1_TLB0_CNTL,
	MC_VM_MB_L1_TLB0_CNTL + 4, MC_VM_MB_L1_TLB0_CNTL + 8,
	MC_VM_MB_L1_TLB0_CNTL + 12, VM_L2_CNTL, VM_L2_CNTL2, VM_L2_CNTL3,
	VM_CONTEXT0_PAGE_TABLE_START_ADDR, VM_CONTEXT0_PAGE_TABLE_END_ADDR,
	VM_CONTEXT0_PAGE_TABLE_BASE_ADDR,
	VM_CONTEXT0_PROTECTION_FAULT_DEFAULT_ADDR, VM_CONTEXT1_CNTL,
	VM_CONTEXT0_CNTL
};
#define KEPT	(sizeof(kept) / sizeof(kept[0]))
_Static_assert(KEPT == XR_GART_KEPT, "xr_gart_table.h has another number");
#define TLBS	7u				/* the first of them */

static void
say(const struct xr_gart *g, const char *fmt, uint64_t a, uint64_t b)
{
	char line[160];

	if (g->hw->log == NULL)
		return;
	snprintf(line, sizeof(line), fmt, (unsigned long long)a,
	    (unsigned long long)b);
	g->hw->log(g->hw->arg, line);
}

static uint32_t rd(const struct xr_gart *g, uint32_t r) { return (g->hw->rd(g->hw->arg, r)); }
static void wr(const struct xr_gart *g, uint32_t r, uint32_t v) { g->hw->wr(g->hw->arg, r, v); }
static void wait_us(const struct xr_gart *g, unsigned us) { g->hw->delay_us(g->hw->arg, us); }

/* Write a register, and log what it was, and what it is now. */
static void
set(const struct xr_gart *g, uint32_t reg, uint32_t val)
{
	char line[160];
	uint32_t was = rd(g, reg);

	wr(g, reg, val);
	if (g->hw->log == NULL)
		return;
	snprintf(line, sizeof(line), "  register 0x%x was 0x%08x, written"
	    " 0x%08x, reads 0x%08x", reg, was, val, rd(g, reg));
	g->hw->log(g->hw->arg, line);
}

static volatile uint32_t *
page(const struct xr_gart *g, unsigned k)
{

	return ((volatile uint32_t *)g->pages->cpu[k]);
}

/* What a page nothing is to write holds. */
static uint32_t still(unsigned k, uint32_t i) { return (0x77000000u | k << 12 | i); }

/* What the card says of accesses it refused. */
static void
faults(const struct xr_gart *g, struct xr_gart_report *rep, const char *when)
{
	uint32_t status = rd(g, VM_CONTEXT0_PROTECTION_FAULT_STATUS);
	uint32_t addr = rd(g, VM_CONTEXT0_PROTECTION_FAULT_ADDR);
	char line[160];

	if (rep != NULL) {
		rep->fault_status = status;
		rep->fault_addr = addr;
	}
	if (g->hw->log == NULL)
		return;
	snprintf(line, sizeof(line), "%s: refused accesses (0x14d8, 0x14f8; if"
	    " these are the registers): status 0x%08x, page 0x%08x", when,
	    status, addr);
	g->hw->log(g->hw->arg, line);
	snprintf(line, sizeof(line), "  context 1's (0x14dc, 0x14fc): 0x%08x,"
	    " 0x%08x; the table's cache (0x140c): 0x%08x",
	    rd(g, VM_CONTEXT1_PROTECTION_FAULT_STATUS),
	    rd(g, VM_CONTEXT1_PROTECTION_FAULT_ADDR), rd(g, VM_L2_STATUS));
	g->hw->log(g->hw->arg, line);
}

/* The card is to forget what it remembers of the table
 * (evergreen_pcie_gart_tlb_flush). False if it says it could not. */
static bool
flush(const struct xr_gart *g)
{
	uint32_t i, answer = 0;

	wr(g, HDP_FLUSH, 1);
	wr(g, VM_CONTEXT0_REQUEST_RESPONSE, 1);
	for (i = 0; i < 2000; i++) {
		answer = RESPONSE_TYPE(rd(g, VM_CONTEXT0_REQUEST_RESPONSE));
		if (answer != 0)
			break;
		wait_us(g, 50);
	}
	if (answer == 2) {
		say(g, "the card says it could not forget the table it"
		    " remembered", 0, 0);
		return (false);
	}
	if (answer == 0)	/* (Linux goes on without a word) */
		say(g, "no answer to being told to forget the table it"
		    " remembered; going on", 0, 0);
	return (true);
}

/* What the try's pages hold before it. */
static void
mark_pages(struct xr_gart *g)
{
	uint32_t i, k;

	for (k = 0; k < g->pages->count; k++)
		for (i = 0; i < XR_GART_PAGE / 4; i++)
			page(g, k)[i] = k >= PAGE_RING && k < PAGE_NOTES ?
			    PACKET3_NOP_ALL : still(k, i);
}

/* The table: every entry the dummy page's, then the pages given. */
bool
xr_gart_fill(struct xr_gart *g)
{
	const struct xr_gart_pages *p = g->pages;
	uint32_t i, k;

	for (i = 0; i < g->entries; i++)
		g->table[i] = p->bus[PAGE_DUMMY] | PTE_DUMMY;
	for (k = PAGE_RING; k < p->count; k++)
		g->table[k] = p->bus[k] | PTE_PAGE;
	wr(g, HDP_FLUSH, 1);
	if (g->table[0] != (p->bus[PAGE_DUMMY] | PTE_DUMMY) ||
	    g->table[PAGE_RING] != (p->bus[PAGE_RING] | PTE_PAGE) ||
	    g->table[p->count - 1] != (p->bus[p->count - 1] | PTE_PAGE) ||
	    g->table[g->entries - 1] != (p->bus[PAGE_DUMMY] | PTE_DUMMY)) {
		say(g, "video memory does not keep the table written to it", 0,
		    0);
		return (false);
	}
	say(g, "the table: %llu entries at 0x%llx;", g->entries, g->table_at);
	say(g, "  entry 0, the dummy page's: 0x%llx; entry 1: 0x%llx",
	    g->table[0], g->table[PAGE_RING]);
	return (true);
}

static const uint32_t sys_regs[3] = { MC_VM_SYSTEM_APERTURE_LOW_ADDR,
    MC_VM_SYSTEM_APERTURE_HIGH_ADDR, MC_VM_SYSTEM_APERTURE_DEFAULT_ADDR };

/* The system aperture as it was found. Only with every L1 TLB off. */
static bool
aperture_back(struct xr_gart *g)
{
	unsigned i;
	bool ok = true;

	for (i = 0; i < TLBS; i++)
		if ((rd(g, kept[i]) & ENABLE_L1_TLB) != 0) {
			say(g, "an L1 TLB is still on (0x%llx reads 0x%llx): the"
			    " system aperture is left as the try set it", kept[i],
			    rd(g, kept[i]));
			return (false);
		}
	for (i = 3; i-- != 0;)
		wr(g, sys_regs[i], g->sys_was[i]);
	for (i = 0; i < 3; i++)
		if (rd(g, sys_regs[i]) != g->sys_was[i]) {
			say(g, "register 0x%llx reads 0x%llx,", sys_regs[i],
			    rd(g, sys_regs[i]));
			say(g, "  not 0x%llx as before", g->sys_was[i], 0);
			ok = false;
		}
	if (ok)
		say(g, "the system aperture is as it was found again", 0, 0);
	return (ok);
}

/* evergreen_mc_program's three, for a card not on AGP, and no more of it:
 * before any L1 TLB is on. */
static bool
aperture(struct xr_gart *g)
{
	unsigned i;

	say(g, "the system aperture was never set: the try sets it to video"
	    " memory, as Linux does.", 0, 0);
	say(g, "  (Taken as safe: every L1 TLB is off, so nothing consults it"
	    " yet. An assumption.)", 0, 0);
	g->sys_begun = true;
	for (i = 0; i < 3; i++)
		set(g, sys_regs[i], g->sys_to[i]);
	for (i = 0; i < 3; i++)
		if (rd(g, sys_regs[i]) != g->sys_to[i]) {
			say(g, "register 0x%llx does not take 0x%llx: no L1 TLB"
			    " is turned on", sys_regs[i], g->sys_to[i]);
			return (false);
		}
	return (true);
}

/* evergreen_pcie_gart_enable, for a Turks. */
bool
xr_gart_on(struct xr_gart *g)
{
	unsigned i;

	if (g->sets_sys && !aperture(g))
		return (false);
	g->begun = true;
	say(g, "the table on, as Linux does:", 0, 0);
	set(g, VM_L2_CNTL, L2_ON);
	set(g, VM_L2_CNTL2, 0);
	set(g, VM_L2_CNTL3, L2_CNTL3);
	/* Linux's value whole: with the system aperture as the checks found
	 * it, video memory is reached as before (see the top of this file). */
	for (i = 0; i < TLBS; i++)
		set(g, kept[i], TLB_ON);
	set(g, VM_CONTEXT0_PAGE_TABLE_START_ADDR, (uint32_t)(g->first >> 12));
	set(g, VM_CONTEXT0_PAGE_TABLE_END_ADDR, (uint32_t)(g->last >> 12));
	set(g, VM_CONTEXT0_PAGE_TABLE_BASE_ADDR, (uint32_t)(g->table_at >> 12));
	set(g, VM_CONTEXT0_CNTL, ENABLE_CONTEXT |
	    RANGE_PROTECTION_FAULT_ENABLE_DEFAULT);	/* (depth 0: one level) */
	set(g, VM_CONTEXT0_PROTECTION_FAULT_DEFAULT_ADDR,
	    (uint32_t)(g->pages->bus[PAGE_DUMMY] >> 12));
	set(g, VM_CONTEXT1_CNTL, 0);
	if (!flush(g))
		return (false);
	if ((rd(g, VM_CONTEXT0_CNTL) & ENABLE_CONTEXT) == 0) {
		say(g, "the table's switch does not stay on: 0x%llx",
		    rd(g, VM_CONTEXT0_CNTL), 0);
		return (false);
	}
	return (true);
}

/* The pages the card had no reason to write. */
static bool
others_kept(const struct xr_gart *g)
{
	uint32_t i, k, wrong = 0, fk = 0, fi = 0;

	for (k = 0; k < g->pages->count; k++) {
		if (k >= PAGE_RING && k <= PAGE_NOTES)
			continue;
		for (i = 0; i < XR_GART_PAGE / 4; i++)
			if (page(g, k)[i] != still(k, i) && wrong++ == 0) {
				fk = k;
				fi = i;
			}
	}
	if (wrong != 0) {
		say(g, "pages it was not to write changed: %llu words, the first"
		    " in page %llu", wrong, fk);
		say(g, "  (the first given being 0, the dummy page): word %llu"
		    " reads 0x%llx", fi, page(g, fk)[fi]);
	}
	return (wrong == 0);
}

/*
 * The table off as evergreen_pcie_gart_disable has it, the card told to
 * forget it, and the registers of it as they were. Last, and only once every
 * L1 TLB reads as off, the system aperture, if it was set here.
 */
bool
xr_gart_off(struct xr_gart *g)
{
	unsigned i;
	bool ok = true;

	if (!g->begun) {
		say(g, "the table was never on", 0, 0);
		if (g->sys_begun)
			ok = aperture_back(g);
		g->sys_begun = false;
		return (ok);
	}
	wr(g, VM_CONTEXT0_CNTL, 0);
	wr(g, VM_CONTEXT1_CNTL, 0);
	wr(g, VM_L2_CNTL, L2_OFF);
	wr(g, VM_L2_CNTL2, 0);
	wr(g, VM_L2_CNTL3, L2_CNTL3);
	for (i = 0; i < TLBS; i++)
		wr(g, kept[i], TLB_OFF);
	(void)flush(g);
	for (i = 0; i < KEPT; i++)
		wr(g, kept[i], g->was[i]);
	for (i = 0; i < KEPT; i++)
		if (rd(g, kept[i]) != g->was[i]) {
			say(g, "register 0x%llx reads 0x%llx,", kept[i],
			    rd(g, kept[i]));
			say(g, "  not 0x%llx as before", g->was[i], 0);
			ok = false;
		}
	if (((rd(g, VM_CONTEXT0_CNTL) | rd(g, VM_CONTEXT1_CNTL)) &
	    ENABLE_CONTEXT) != 0) {
		say(g, "the table would not go off: 0x%llx, 0x%llx",
		    rd(g, VM_CONTEXT0_CNTL), rd(g, VM_CONTEXT1_CNTL));
		ok = false;
	}
	if (g->sys_begun && !aperture_back(g))
		ok = false;
	g->begun = g->sys_begun = false;
	return (ok);
}

/* The processor halted and its registers back; then the table off. */
static void
stop(struct xr_gart *g, struct xr_cp_ring *c, bool cp_begun,
    struct xr_gart_report *rep)
{
	const bool begun = g->begun;

	rep->restored = !cp_begun || xr_cp_stop(c);
	if (begun)
		faults(g, rep, "at the end");
	if (!xr_gart_off(g))
		rep->restored = false;
	if (begun)
		say(g, rep->restored ?
		    "the table is off; all registers are as they were" :
		    "the table is off, but registers are NOT as they were", 0,
		    0);
}

/*
 * Whether the card can have the table: only reads, and says why not. Fills g,
 * and keeps the registers xr_gart_off() puts back.
 */
bool
xr_gart_check(struct xr_gart *g, const struct xr_engine_hw *hw,
    const struct xr_gart_pages *pages, uint64_t range)
{
	uint64_t vram_first, vram_last, used_last, sys_first, sys_last;
	uint32_t i, loc, tlbs_on = 0;

	memset(g, 0, sizeof(*g));
	g->hw = hw;
	g->pages = pages;
	g->entries = (uint32_t)(range / XR_GART_PAGE);
	/* Checks: only reads. */
	loc = rd(g, MC_VM_FB_LOCATION);
	vram_first = (uint64_t)(loc & 0xffff) << 24;
	vram_last = (((uint64_t)(loc >> 16) + 1) << 24) - 1;
	if (rd(g, CONFIG_MEMSIZE) == 0 || rd(g, CONFIG_MEMSIZE) == ~0u ||
	    vram_last <= vram_first) {
		say(g, "the card is off or was never set up", 0, 0);
		return (false);
	}
	if (((rd(g, VM_CONTEXT0_CNTL) | rd(g, VM_CONTEXT1_CNTL)) &
	    ENABLE_CONTEXT) != 0) {
		say(g, "the card's page table is on (0x%llx, 0x%llx): something"
		    " else drives it", rd(g, VM_CONTEXT0_CNTL),
		    rd(g, VM_CONTEXT1_CNTL));
		return (false);
	}
	if (pages == NULL || pages->cpu == NULL || pages->bus == NULL ||
	    pages->count < XR_GART_PAGES_MIN ||
	    pages->count > XR_GART_PAGES_MAX) {
		say(g, "%llu pages of memory given: %llu at least",
		    pages != NULL ? pages->count : 0, XR_GART_PAGES_MIN);
		return (false);
	}
	for (i = 0; i < pages->count; i++)
		if (pages->cpu[i] == NULL || (pages->bus[i] & 0xfff) != 0 ||
		    (pages->bus[i] >> ADDRESS_BITS) != 0) {
			say(g, "page %llu is at 0x%llx: not one the card can be"
			    " given", i, pages->bus[i]);
			return (false);
		}
	if (hw->scratch_size < XR_GART_ROOM(range) || (hw->scratch & 0xffff) != 0 ||
	    hw->scratch + hw->scratch_size > hw->vram_size ||
	    vram_first + hw->scratch + hw->scratch_size - 1 > vram_last) {
		say(g, "no room for the table in video memory", 0, 0);
		return (false);
	}
	g->first = vram_last + 1;
	g->last = g->first + range - 1;
	if ((g->last >> ADDRESS_BITS) != 0) {
		say(g, "no room for the table's range after video memory, which"
		    " ends at 0x%llx", vram_last, 0);
		return (false);
	}
	/* The system aperture, as found: addresses in it will be taken as they
	 * are, those outside go through the table. All of the video memory the
	 * card has must be in it, or the screen would lose its picture; and
	 * the table's range must not be. One never set, the try sets. */
	used_last = vram_first + ((uint64_t)rd(g, CONFIG_MEMSIZE) << 20) - 1;
	if (used_last > vram_last)
		used_last = vram_last;
	sys_first = (uint64_t)rd(g, MC_VM_SYSTEM_APERTURE_LOW_ADDR) << 12;
	sys_last = ((uint64_t)rd(g, MC_VM_SYSTEM_APERTURE_HIGH_ADDR) << 12) |
	    0xfff;
	say(g, "video memory is 0x%llx to 0x%llx as the card counts;",
	    vram_first, used_last);
	say(g, "  the system aperture as found: 0x%llx to 0x%llx", sys_first,
	    sys_last);
	for (i = 0; i < TLBS; i++)
		if ((rd(g, kept[i]) & ENABLE_L1_TLB) != 0)
			tlbs_on++;
	if (rd(g, MC_VM_SYSTEM_APERTURE_LOW_ADDR) == 0 &&
	    rd(g, MC_VM_SYSTEM_APERTURE_HIGH_ADDR) == 0) {
		if (tlbs_on != 0) {
			say(g, "the system aperture was never set, but %llu of"
			    " the L1 TLBs are on: not as any firmware known",
			    tlbs_on, 0);
			return (false);
		}
		g->sets_sys = true;
		g->sys_to[0] = (uint32_t)(vram_first >> 12);
		g->sys_to[1] = (uint32_t)(used_last >> 12);
		g->sys_to[2] = (uint32_t)((vram_first + hw->scratch +
		    range / XR_GART_PAGE * 8) >> 12);
		for (i = 0; i < 3; i++)
			g->sys_was[i] = rd(g, sys_regs[i]);
	} else if (sys_first > vram_first || sys_last < used_last ||
	    sys_last >= g->first) {
		say(g, "the system aperture is not video memory and no more:"
		    " with the table on,", 0, 0);
		say(g, "  the screen could lose its picture, or the table's"
		    " range at 0x%llx would not go through it", g->first, 0);
		say(g, "  (its registers 0x2034, 0x2038, 0x203c read 0x%llx,"
		    " 0x%llx", rd(g, MC_VM_SYSTEM_APERTURE_LOW_ADDR),
		    rd(g, MC_VM_SYSTEM_APERTURE_HIGH_ADDR));
		say(g, "  and 0x%llx; Linux writes them before it turns the"
		    " table on, this try does not)",
		    rd(g, MC_VM_SYSTEM_APERTURE_DEFAULT_ADDR), 0);
		return (false);
	}
	for (i = 0; i < KEPT; i++) {
		g->was[i] = rd(g, kept[i]);
		say(g, "  as found: register 0x%llx reads 0x%llx", kept[i],
		    g->was[i]);
	}
	g->table = (volatile uint64_t *)(void *)((uint8_t *)hw->vram +
	    hw->scratch);
	g->table_at = vram_first + hw->scratch;
	return (true);
}

void
xr_gart_set(struct xr_gart *g, uint32_t entry, uint64_t bus)
{

	g->table[entry] = bus != 0 ? bus | PTE_PAGE :
	    g->pages->bus[PAGE_DUMMY] | PTE_DUMMY;
}

bool
xr_gart_flush(struct xr_gart *g)
{

	__sync_synchronize();
	(void)g->table[0];	/* (what was written before it is there) */
	return (flush(g));
}

/* What the card says of accesses it refused: 0 if none. */
uint32_t
xr_gart_refused(const struct xr_gart *g, uint32_t *page_no)
{

	*page_no = rd(g, VM_CONTEXT0_PROTECTION_FAULT_ADDR);
	return (rd(g, VM_CONTEXT0_PROTECTION_FAULT_STATUS));
}

uint32_t
xr_gart_refused_new(struct xr_gart *g, uint32_t *page_no)
{
	const uint32_t status = xr_gart_refused(g, page_no);
	uint32_t cntl2;

	if (status == 0 || (status == g->told_status &&
	    *page_no == g->told_page))
		return (0);
	cntl2 = rd(g, VM_CONTEXT0_CNTL2);
	wr(g, VM_CONTEXT0_CNTL2, cntl2 | 1);
	wr(g, VM_CONTEXT0_CNTL2, cntl2 & ~1u);
	/* (Forgotten: the same again is news. Not: it is not.) */
	g->told_status = rd(g, VM_CONTEXT0_PROTECTION_FAULT_STATUS);
	g->told_page = g->told_status != 0 ? *page_no : 0;
	return (status);
}

int
xr_gart_try(const struct xr_engine_hw *hw, const struct xr_cp_fw *fw,
    const struct xr_gart_pages *pages, struct xr_gart_report *rep)
{
	struct xr_gart g;
	struct xr_cp_ring cp, *c = &cp;
	bool cp_begun = false;
	volatile uint32_t *notes;
	uint32_t i, us, copy = 0, scratch = 0;
	bool looked = false;

	memset(rep, 0, sizeof(*rep));
	memset(&g, 0, sizeof(g));
	memset(&cp, 0, sizeof(cp));
	g.hw = hw;
	c->hw = hw;
	rep->reached = XR_GART_CHECKS;

	/* Checks: only reads. */
	if (!xr_cp_fw_ok(fw)) {
		say(&g, "the processor's programs aren't the two files they"
		    " should be (%llu and %llu bytes)",
		    fw != NULL ? fw->pfp_size : 0, fw != NULL ? fw->me_size : 0);
		return (ENODEV);
	}
	if (!xr_gart_check(&g, hw, pages, TRY_RANGE))
		return (ENODEV);
	rep->set_aperture = g.sets_sys;
	/*
	 * As the firmware leaves the 3D engine: halted, and nothing at work
	 * (as xr_cp_try has it).
	 */
	if ((rd(&g, CP_ME_CNTL) & (CP_ME_HALT | CP_PFP_HALT)) !=
	    (CP_ME_HALT | CP_PFP_HALT) ||
	    (rd(&g, GRBM_STATUS) & (GUI_ACTIVE | CP_BUSY)) != 0) {
		say(&g, "the 3D engine is not as the firmware leaves it (processor"
		    " control 0x%llx, status 0x%llx): switch the machine off and"
		    " on first", rd(&g, CP_ME_CNTL), rd(&g, GRBM_STATUS));
		return (ENODEV);
	}
	xr_cp_keep(c);
	faults(&g, NULL, "checks passed; as found");
	say(&g, "  processor control 0x%llx, card status 0x%llx",
	    rd(&g, CP_ME_CNTL), rd(&g, GRBM_STATUS));
	for (i = 0; i < XR_CP_RING_PAGES; i++)
		c->ring[i] = page(&g, PAGE_RING + i);
	c->ring_at = g.first + (uint64_t)PAGE_RING * XR_GART_PAGE;
	c->scratch_at = g.first + (uint64_t)PAGE_NOTES * XR_GART_PAGE +
	    NOTES_SCRATCH;
	c->rptr_at = g.first + (uint64_t)PAGE_NOTES * XR_GART_PAGE + NOTES_RPTR;
	notes = page(&g, PAGE_NOTES);

	/* The table, in video memory; and what the pages hold before. */
	rep->reached = XR_GART_TABLE;
	mark_pages(&g);
	if (!xr_gart_fill(&g))
		goto failed;

	rep->reached = XR_GART_ENABLE;
	if (!xr_gart_on(&g))
		goto failed;
	say(&g, "the table is on: 0x%llx to 0x%llx go through it", g.first,
	    g.last);

	/* The card reads through it: the processor's ring is behind it. */
	rep->reached = XR_GART_RING;
	cp_begun = true;
	xr_cp_load(c, fw);
	say(&g, "the ring is at 0x%llx for the card; its first page is the"
	    " machine's 0x%llx", c->ring_at, pages->bus[PAGE_RING]);
	if (!xr_cp_start(c) || !xr_cp_word(c, &rep->word_us))
		goto failed;
	say(&g, "the processor ran a ring in the machine's memory", 0, 0);

	/*
	 * The card writes through it: the processor is started again, now
	 * told to copy its read pointer out to memory, and the scratch
	 * registers it writes (evergreen_cp_resume, with rdev->wb.enabled).
	 * It writes the register again, and reads more than 4 KB of commands
	 * that do nothing, for it to have a reason to copy the pointer out.
	 */
	rep->reached = XR_GART_WRITEBACK;
	c->notes = true;
	if (!xr_cp_start(c) || !xr_cp_word(c, &us))
		goto failed;
	xr_cp_put_nothing(c, 600);
	if (!xr_cp_run(c, 200))
		goto failed;
	for (i = 0; i < 2000; i++) {
		copy = notes[NOTES_RPTR / 4];
		scratch = notes[NOTES_SCRATCH / 4];
		if (copy == c->wptr && scratch == 0xdeadbeef)
			break;
		wait_us(&g, 50);
	}
	rep->rptr_copy = copy;
	rep->wb_rptr = copy != still(PAGE_NOTES, NOTES_RPTR / 4) &&
	    copy <= c->wptr;
	rep->wb_scratch = scratch == 0xdeadbeef;
	say(&g, "where it copies its read pointer to reads 0x%llx (the ring was"
	    " filled to word 0x%llx;", copy, c->wptr);
	say(&g, "  before: 0x%llx); where it copies the register to: 0x%llx",
	    still(PAGE_NOTES, NOTES_RPTR / 4), scratch);
	rep->others_kept = others_kept(&g);
	looked = true;
	if (!rep->wb_rptr && !rep->wb_scratch) {
		say(&g, "the card wrote nothing to the machine's memory", 0, 0);
		goto failed;
	}
	say(&g, rep->wb_rptr && rep->wb_scratch ?
	    "the card wrote both to the machine's memory" : rep->wb_rptr ?
	    "the card wrote to the machine's memory: its read pointer, but NOT"
	    " the register" : "the card wrote to the machine's memory: the"
	    " register, but NOT its read pointer", 0, 0);

	rep->reached = XR_GART_DONE;
	stop(&g, c, cp_begun, rep);
	return (rep->restored ? 0 : EIO);
failed:
	say(&g, "failed: status 0x%llx, processor control 0x%llx",
	    rd(&g, GRBM_STATUS), rd(&g, CP_ME_CNTL));
	say(&g, "  ring read to word %llu of %llu", rd(&g, CP_RB_RPTR) &
	    (XR_CP_RING_WORDS - 1), c->wptr);
	if (!looked)
		rep->others_kept = g.begun ? others_kept(&g) : true;
	stop(&g, c, cp_begun, rep);
	return (EIO);
}
