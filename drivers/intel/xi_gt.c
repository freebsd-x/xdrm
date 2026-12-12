/*
 * xdrm_intel — the render engine: running commands on the GPU.
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The FreeBSD-X Project
 *
 * The engine runs contexts. A context is an image in memory of all the
 * engine's state: its first page is for the hardware to note things in, the
 * second holds the registers, as commands that load them; among those are
 * where its ring of commands is and where its page tables are. Writing a
 * context's descriptor to ELSP has the engine load it, run its ring from
 * head to tail, and save it again. What a user wants run, a batch, is called
 * from the ring; it runs in the user's address space and unprivileged.
 *
 * One batch at a time, and whoever asked waits for it. The last thing in the
 * ring for each writes a number to memory: that is how we know. The engine
 * interrupts when it starts and when it has saved a context, to look then.
 *
 * Register use and workarounds follow Linux's i915 (MIT).
 */
#include "xi_gt_priv.h"

#define RING_PAGES	4
#define RING_SIZE	(RING_PAGES * 4096u)
#define CTX_PAGES	24	/* Gen9's render context is 22 */
#define LRC_PAGE	1	/* its registers */

struct xi_ctx {
	struct xi_gt *gt;
	struct xi_vm *vm;
	struct xi_buf image;
	struct xi_buf ring;	/* and after it, a page for the number */
	uint32_t id, tail, seq;
	bool fresh;		/* its image holds no state yet */
	bool ran, dead;
};

struct wa {
	uint32_t reg, val;
};

static inline uint32_t
rd(struct xi_gt *gt, uint32_t reg)
{

	return (gt->hw.rd(gt->hw.arg, reg));
}

static inline void
wr(struct xi_gt *gt, uint32_t reg, uint32_t val)
{

	gt->hw.wr(gt->hw.arg, reg, val);
}

static void
say(struct xi_gt *gt, const char *what)
{

	if (gt->hw.log != NULL)
		gt->hw.log(gt->hw.arg, what);
}

static bool
wait_reg(struct xi_gt *gt, uint32_t reg, uint32_t mask, uint32_t val,
    unsigned ms)
{
	unsigned i;

	for (i = 0; i < ms * 20; i++) {
		if ((rd(gt, reg) & mask) == val)
			return (true);
		gt->hw.delay_us(gt->hw.arg, 50);
	}
	return ((rd(gt, reg) & mask) == val);
}

/* ── Awake ───────────────────────────────────────────────────────────── */

static const struct {
	uint32_t reg, ack;
} fw[] = {
	{ XI_FW_RENDER, XI_FW_RENDER_ACK },
	{ XI_FW_GT, XI_FW_GT_ACK },
	{ XI_FW_MEDIA, XI_FW_MEDIA_ACK },
};

/* An answer can get lost, if it was waking up by itself right then: another
 * request brings both. (WaRsForcewakeAddDelayForAck) */
static bool
wake_ack(struct xi_gt *gt, unsigned i, uint32_t val)
{
	unsigned pass;
	bool ok;

	ok = wait_reg(gt, fw[i].ack, XI_FW_KERNEL, val, 5);
	for (pass = 0; pass < 10 && !ok; pass++) {
		gt->n_nudges++;
		(void)wait_reg(gt, fw[i].ack, XI_FW_NUDGE, 0, 5);
		wr(gt, fw[i].reg, XI_SET(XI_FW_NUDGE));
		(void)wait_reg(gt, fw[i].ack, XI_FW_NUDGE, XI_FW_NUDGE, 5);
		ok = (rd(gt, fw[i].ack) & XI_FW_KERNEL) == val;
		wr(gt, fw[i].reg, XI_CLEAR(XI_FW_NUDGE));
	}
	return (ok);
}

static bool
wake(struct xi_gt *gt)
{
	unsigned i;

	for (i = 0; i < XDRM_ARRAY_SIZE(fw); i++) {
		wr(gt, fw[i].reg, XI_CLEAR(XI_FW_KERNEL));
		if (!wake_ack(gt, i, 0))
			return (false);
		wr(gt, fw[i].reg, XI_SET(XI_FW_KERNEL));
	}
	for (i = 0; i < XDRM_ARRAY_SIZE(fw); i++)
		if (!wake_ack(gt, i, XI_FW_KERNEL))
			return (false);
	return (true);
}

static void
let_sleep(struct xi_gt *gt)
{
	unsigned i;

	for (i = 0; i < XDRM_ARRAY_SIZE(fw); i++)
		wr(gt, fw[i].reg, XI_CLEAR(XI_FW_KERNEL));
}

/* ── Memory in the GGTT ──────────────────────────────────────────────── */

static void
ggtt_flush(struct xi_gt *gt)
{

	wr(gt, XI_GFX_FLSH, 1);
	(void)rd(gt, XI_GFX_FLSH);
}

static void
buf_free(struct xi_gt *gt, struct xi_buf *b)
{
	unsigned i, p;

	struct xi_buf **at;

	if (b->mem == NULL || gt->lost)
		return;		/* lost: the GPU may be using it */
	for (at = &gt->bufs; *at != NULL; at = &(*at)->next)
		if (*at == b) {
			*at = b->next;
			break;
		}
	p = (b->ggtt - gt->ggtt_start) / 4096;
	for (i = 0; i < b->pages; i++) {
		gt->ggtt_used[(p + i) / 32] &= ~XI_BIT((p + i) % 32);
		gt->hw.wr64(gt->hw.arg, XI_GGTT_PTE(b->ggtt + i * 4096),
		    b->old[i]);
	}
	ggtt_flush(gt);
	xdrm_mem_free(b->mem);
	xdrm_free(b->old);
	memset(b, 0, sizeof(*b));
}

static int
buf_alloc(struct xi_gt *gt, struct xi_buf *b, unsigned pages)
{
	unsigned p, n = 0, i;

	for (p = 0; p < gt->ggtt_pages && n < pages; p++)
		n = gt->ggtt_used[p / 32] & XI_BIT(p % 32) ? 0 : n + 1;
	if (n < pages)
		return (ENOSPC);
	p -= pages;
	b->old = xdrm_zalloc(pages * sizeof(*b->old));
	if (b->old == NULL)
		return (ENOMEM);
	b->mem = xdrm_mem_alloc((size_t)pages * 4096, false, &b->kva);
	if (b->mem == NULL) {
		xdrm_free(b->old);
		b->old = NULL;
		return (ENOMEM);
	}
	memset(b->kva, 0, (size_t)pages * 4096);
	b->pages = pages;
	b->ggtt = gt->ggtt_start + p * 4096;
	for (i = 0; i < pages; i++) {
		uint32_t pte = XI_GGTT_PTE(b->ggtt + i * 4096);

		gt->ggtt_used[(p + i) / 32] |= XI_BIT((p + i) % 32);
		b->old[i] = rd(gt, pte) | (uint64_t)rd(gt, pte + 4) << 32;
		gt->hw.wr64(gt->hw.arg, pte,
		    xdrm_mem_paddr(b->mem, i) | XI_PTE_PRESENT);
	}
	ggtt_flush(gt);
	b->next = gt->bufs;
	gt->bufs = b;
	return (0);
}

/* After a power loss the GGTT may be the firmware's again: ours back. */
static void
bufs_back(struct xi_gt *gt)
{
	const struct xi_buf *b;
	unsigned i;

	for (b = gt->bufs; b != NULL; b = b->next)
		for (i = 0; i < b->pages; i++)
			gt->hw.wr64(gt->hw.arg, XI_GGTT_PTE(b->ggtt + i * 4096),
			    xdrm_mem_paddr(b->mem, i) | XI_PTE_PRESENT);
	ggtt_flush(gt);
}

/* ── Commands ────────────────────────────────────────────────────────── */

static uint32_t *
pipe_control(uint32_t *cs, uint32_t flags, uint32_t addr, uint32_t val)
{

	*cs++ = XI_PIPE_CONTROL;
	*cs++ = flags;
	*cs++ = addr;
	*cs++ = 0;
	*cs++ = val;
	*cs++ = 0;
	return (cs);
}

static uint32_t *
load_regs(uint32_t *cs, const struct wa *w, unsigned n)
{

	*cs++ = XI_MI_LRI(n);
	for (; n > 0; n--, w++) {
		*cs++ = w->reg;
		*cs++ = w->val;
	}
	*cs++ = XI_MI_NOOP;
	return (cs);
}

/* ── Workarounds ─────────────────────────────────────────────────────── */

/* In each context, once. */
static const struct wa ctx_wa[] = {
	/* CompressedResourceSamplerPbeMediaNewHashMode (the display's too),
	 * ToEnableHwFixForPushConstHWBug */
	{ 0x7014, XI_SET(XI_BIT(13) | XI_BIT(8)) },
	/* ...NewHashMode, EnableYV12BugFix, EnableSamplerGPGPUPreemption */
	{ 0xe194, XI_SET(XI_BIT(8) | XI_BIT(4) | XI_BIT(2)) },
	/* ClearFlowControlGpgpuContextSave, DisablePartialInstShootdown */
	{ 0xe4f0, XI_SET(XI_BIT(15) | XI_BIT(8)) },
	/* 4x4STCOptimizationDisable, DisablePartialResolveInVc */
	{ 0x7004, XI_SET(XI_BIT(6) | XI_BIT(1)) },
	/* CcsTlbPrefetchDisable */
	{ 0xe188, XI_CLEAR(XI_BIT(3)) },
	/* ForceContextSaveRestoreNonCoherent, ForceEnableNonCoherent */
	{ 0x7300, XI_SET(XI_BIT(15) | XI_BIT(5) | XI_BIT(4)) },
	/* DisableSamplerPowerBypassForSOPingPong */
	{ 0xe184, XI_SET(XI_BIT(1)) },
	/* DisableSTUnitPowerOptimization */
	{ 0xe180, XI_SET(XI_BIT(13)) },
	/* Disable3DMidCmdPreemption, DisableGPGPUMidCmdPreemption */
	{ 0x2580, XI_CLEAR(XI_BIT(0)) | XI_SET(XI_BIT(2)) |
	    XI_CLEAR(XI_BIT(1)) },
	/* DisableSbeCacheDispatchPortSharing */
	{ 0xe100, XI_SET(XI_BIT(4)) },
};

/* Registers a batch may write all the same. */
static const uint32_t nonpriv[] = {
	0x2248,		/* VFEStateAfterPipeControlwithMediaStateClear */
	0x2580,		/* EnablePreemptionGranularityControlByUMD */
	0x7304,		/* AllowUMDToModifyHDCChicken1 */
	0x7014,		/* SendPushConstantsFromMMIO */
	0xb118,		/* DisableLSQCROPERFforOCL */
};

/* Set and cleared in the engine, after each reset. */
static const struct {
	uint32_t reg, clear, set;
} engine_wa[] = {
	{ 0xb004, 0, XI_BIT(7) },	/* EnableGapsTsvCreditFix */
	{ 0xb11c, XI_BIT(8), XI_BIT(2) }, /* EnableLbsSlaRetryTimerDecrement */
	/* OCLCoherentLineFlush; and no atomics in L3: those can hang it */
	{ 0xb118, XI_BIT(22), XI_BIT(21) },
	{ 0xb008, XI_BIT(0), 0 },
}, gt_wa[] = {
	{ 0x4090, 0, XI_BIT(8) | XI_BIT(25) },	/* DisableKillLogic,
						 * DisableHDCInvalidation */
	{ 0x4ddc, 0, XI_BIT(31) | XI_BIT(27) },	/* ...NewHashMode */
	{ 0x940c, 0, XI_BIT(14) },	/* DisableGafsUnitClkGating */
	{ 0x4ab0, 0, XI_BIT(18) },	/* InPlaceDecompressionHang */
};

/* Run by the engine each time it has loaded a context. */
static void
wa_batch(struct xi_gt *gt)
{
	static const struct wa regs[] = {
		/* DisableGatherAtSetShaderCommonSlice */
		{ 0x7014, XI_CLEAR(XI_BIT(12)) },
		{ 0x2088, XI_SET(XI_BIT(1)) },	/* provoking vertex fixes */
		{ 0x2090, XI_SET(XI_BIT(12)) },
	}, flush_lines = { 0xb118, 0x40400000 | XI_BIT(21) };
	uint32_t *start = gt->wa.kva, *cs = start;
	uint32_t keep = gt->wa.ggtt + 4096;

	*cs++ = XI_MI_ARB_OFF;
	/* FlushCoherentL3CacheLinesAtContextSwitch */
	*cs++ = XI_MI_STORE_REG | XI_MI_GGTT;
	*cs++ = 0xb118;
	*cs++ = keep;
	*cs++ = 0;
	cs = load_regs(cs, &flush_lines, 1);
	cs = pipe_control(cs, XI_PC_CS_STALL | XI_PC_DC_FLUSH, 0, 0);
	*cs++ = XI_MI_LOAD_REG | XI_MI_GGTT;
	*cs++ = 0xb118;
	*cs++ = keep;
	*cs++ = 0;
	/* ClearSlmSpaceAtContextSwitch */
	cs = pipe_control(cs, XI_PC_L3_FLUSH | XI_PC_IN_HWSP |
	    XI_PC_CS_STALL | XI_PC_WRITE, XI_HWSP_SCRATCH, 0);
	cs = load_regs(cs, regs, XDRM_ARRAY_SIZE(regs));
	*cs++ = XI_MI_ARB_ON;
	while ((cs - start) % 16 != 0)	/* whole cache lines */
		*cs++ = XI_MI_NOOP;
	gt->wa_len = (unsigned)(cs - start) * 4;
}

/* ── The engine ──────────────────────────────────────────────────────── */

static unsigned
count_bits(uint32_t v)
{
	unsigned n = 0;

	for (; v != 0; v &= v - 1)
		n++;
	return (n);
}

/* What there is of slices, subslices and EUs, all on. */
static void
read_fuses(struct xi_gt *gt)
{
	uint32_t f = rd(gt, XI_FUSE2), slices = XI_FUSE2_SLICES(f);
	uint32_t sub = ~XI_FUSE2_SS_OFF(f) & 15;
	unsigned s, ss, eus = 0, nsub, per;
	uint32_t mcr = rd(gt, 0xfdc) & ~(0xfu << 24);

	nsub = count_bits(slices) * count_bits(sub);
	for (s = 0; s < 3; s++)
		for (ss = 0; ss < 4; ss++)
			if ((slices >> s & 1) && (sub >> ss & 1))
				eus += 8 - count_bits(rd(gt, XI_EU_OFF(s)) >>
				    (ss * 8) & 0xff);
	gt->slices = slices;
	gt->subslices = sub;
	gt->eus = eus;
	per = nsub > 0 ? (eus + nsub - 1) / nsub : 0;
	gt->power = 0;
	if (count_bits(slices) > 1)
		gt->power |= XI_BIT(31) | XI_BIT(18) | count_bits(slices) << 15;
	if (per > 2)
		gt->power |= XI_BIT(31) | per << 4 | per;
	/* ProgramMgsrForCorrectSliceSpecificMmioReads: one that is there. */
	for (s = 0; s < 2 && !(slices >> s & 1); s++)
		;
	for (ss = 0; ss < 3 && !(sub >> ss & 1); ss++)
		;
	wr(gt, 0xfdc, mcr | s << 26 | ss << 24);
}

/* Stop it, whatever it is doing, and forget all of its state. */
static bool
engine_reset(struct xi_gt *gt)
{
	bool ok;

	wr(gt, XI_MI_MODE, XI_SET(XI_STOP_RING));
	(void)wait_reg(gt, XI_MI_MODE, XI_MODE_IDLE, XI_MODE_IDLE, 1);
	if (rd(gt, XI_RESET_CTL) & XI_RESET_CAT_ERROR)
		wr(gt, XI_RESET_CTL, XI_SET(XI_RESET_CAT_ERROR));
	else if (!(rd(gt, XI_RESET_CTL) & XI_RESET_READY)) {
		wr(gt, XI_RESET_CTL, XI_SET(XI_RESET_REQUEST));
		(void)wait_reg(gt, XI_RESET_CTL, XI_RESET_READY,
		    XI_RESET_READY, 1);
	}
	wr(gt, XI_GDRST, XI_GDRST_RENDER);
	ok = wait_reg(gt, XI_GDRST, XI_GDRST_RENDER, 0, 2);
	if (!ok) {
		/* All engines, then: the others have nothing to do. */
		wr(gt, XI_GDRST, XI_GDRST_ALL);
		ok = wait_reg(gt, XI_GDRST, XI_GDRST_ALL, 0, 2);
	}
	if (!ok && !gt->lost) {
		gt->lost = true;
		say(gt, "the render engine does not reset");
	}
	gt->hw.delay_us(gt->hw.arg, 50);
	wr(gt, XI_RESET_CTL, XI_CLEAR(XI_RESET_REQUEST));
	return (ok);
}

static void
engine_init(struct xi_gt *gt)
{
	/* 0: not cached; 1: as the page table says; 2: cached; 63: L3's own.
	 * The rest are as 1. (What each is, userland knows.) */
	static const struct {
		uint32_t llc;
		uint16_t l3;
	} mocs[] = {
		{ 1 | 2 << 2, 1 << 4 },
		{ 0 | 0 << 2 | 3 << 4, 3 << 4 },
		{ 3 | 2 << 2 | 3 << 4, 3 << 4 },
		{ 3 | 1 << 2 | 3 << 4, 1 << 4 },
	};
	unsigned i;

	for (i = 0; i < XDRM_ARRAY_SIZE(engine_wa); i++)
		wr(gt, engine_wa[i].reg, (rd(gt, engine_wa[i].reg) &
		    ~engine_wa[i].clear) | engine_wa[i].set);
	wr(gt, 0x20e0, XI_SET(XI_BIT(14)));	/* preemption per context */
	wr(gt, 0x20d4, XI_SET(XI_BIT(2)));	/* ContextSwitchWithConcurrent-
						 * TLBInvalidate */
	for (i = 0; i < XI_NONPRIVS; i++)
		wr(gt, XI_NONPRIV(i), i < XDRM_ARRAY_SIZE(nonpriv) ?
		    nonpriv[i] : XI_NOPID);
#define MOCS_OF(i)	mocs[(i) == 63 ? 3 : (i) > 2 ? 1 : (i)]
	for (i = 0; i < 64; i++)
		wr(gt, XI_MOCS(i), MOCS_OF(i).llc);
	for (i = 0; i < 32; i++)
		wr(gt, XI_L3_MOCS(i), MOCS_OF(2 * i).l3 |
		    (uint32_t)MOCS_OF(2 * i + 1).l3 << 16);
#undef MOCS_OF

	wr(gt, XI_HWSTAM, 0xffffffff);
	wr(gt, XI_IMR, gt->hw.irq_wait != NULL ? ~XI_IRQ_CTX_SWITCH :
	    0xffffffff);
	wr(gt, XI_GFX_MODE, XI_SET(XI_RUN_LIST));
	wr(gt, XI_MI_MODE, XI_CLEAR(XI_STOP_RING));
	wr(gt, XI_HWS_PGA, gt->status.ggtt);
	(void)rd(gt, XI_HWS_PGA);
	wr(gt, XI_EMR, 0xffffffff);
	wr(gt, XI_EIR, 0xffffffff);
	wr(gt, XI_EMR, ~1u);		/* only: not a command it knows */
	/* The next context status is to be entry 0. */
	gt->csb = XI_CSB_ENTRIES - 1;
	wr(gt, XI_CSB_PTR, 0xffffu << 16 | gt->csb << 8 | gt->csb);
	(void)rd(gt, XI_CSB_PTR);
}

static void
submit(struct xi_gt *gt, uint32_t id, uint32_t desc)
{

	/* Two contexts, the second first; we have none. */
	wr(gt, XI_ELSP, 0);
	wr(gt, XI_ELSP, 0);
	wr(gt, XI_ELSP, id);
	wr(gt, XI_ELSP, desc);
}

/* Has it saved the context since this was last asked? */
static bool
idle(struct xi_gt *gt, struct xi_ctx *c)
{
	unsigned to = rd(gt, XI_CSB_PTR) & 7;
	bool is = false;

	(void)c;
	if (to >= XI_CSB_ENTRIES)
		return (false);
	while (gt->csb != to) {
		gt->csb = (gt->csb + 1) % XI_CSB_ENTRIES;
		is = (rd(gt, XI_CSB(gt->csb)) & XI_CSB_IDLE) != 0;
	}
	return (is);
}

/* ── Interrupts ──────────────────────────────────────────────────────── */

static void
irq_start(struct xi_gt *gt)
{
	unsigned i;

	if (gt->hw.irq_wait == NULL)
		return;
	wr(gt, XI_IRQ_MASTER, 0);
	/* Nothing else is to: we would not know what to do with it. */
	for (i = 0; i < 4; i++) {
		wr(gt, XI_GT_IMR(i), 0xffffffff);
		wr(gt, XI_GT_IER(i), 0);
		/* It can hold a second one back. */
		wr(gt, XI_GT_IIR(i), 0xffffffff);
		(void)rd(gt, XI_GT_IIR(i));
		wr(gt, XI_GT_IIR(i), 0xffffffff);
	}
	for (i = 0; i < 3; i++)
		wr(gt, XI_DE_PIPE_IER(i), 0);
	wr(gt, XI_DE_PORT_IER, 0);
	wr(gt, XI_DE_MISC_IER, 0);
	wr(gt, XI_PCU_IER, 0);
	wr(gt, XI_SDE_IER, 0);
	wr(gt, XI_GT_IER(0), XI_IRQ_CTX_SWITCH);
	wr(gt, XI_GT_IMR(0), ~XI_IRQ_CTX_SWITCH);
	wr(gt, XI_IRQ_MASTER, XI_IRQ_MASTER_ON);
	(void)rd(gt, XI_IRQ_MASTER);
	gt->irq_on = true;
}

static void
irq_stop(struct xi_gt *gt)
{

	if (!gt->irq_on)
		return;
	/* (Not only the master: xi_gt_irq() may be about to turn that on.) */
	wr(gt, XI_GT_IMR(0), 0xffffffff);
	wr(gt, XI_GT_IER(0), 0);
	wr(gt, XI_IRQ_MASTER, 0);
	(void)rd(gt, XI_IRQ_MASTER);
	gt->irq_on = false;
}

bool
xi_gt_irq(const struct xi_hw *hw)
{
	uint32_t master, iir = 0;

	/* Off meanwhile: what comes then makes a new one when it is on. */
	master = hw->rd(hw->arg, XI_IRQ_MASTER);
	hw->wr(hw->arg, XI_IRQ_MASTER, 0);
	if (master & XI_IRQ_RENDER) {
		iir = hw->rd(hw->arg, XI_GT_IIR(0));
		hw->wr(hw->arg, XI_GT_IIR(0), iir);
	}
	hw->wr(hw->arg, XI_IRQ_MASTER, XI_IRQ_MASTER_ON);
	return (iir != 0);
}

/* Look now and then, in case an interrupt is lost; every time, if they are. */
#define LOOK_NS		10000000u
#define MISSED_MAX	3

static bool
wait_until(struct xi_gt *gt, bool (*ready)(struct xi_gt *, struct xi_ctx *),
    struct xi_ctx *c, unsigned ms)
{
	uint64_t end, now, ns;
	unsigned i, seen;

	if (!gt->irq_on || gt->polling) {
		for (i = 0; i < ms * 20; i++) {
			if (ready(gt, c))
				return (true);
			gt->hw.delay_us(gt->hw.arg, 50);
		}
		return (ready(gt, c));
	}
	end = xdrm_now_ns() + (uint64_t)ms * 1000000;
	for (;;) {
		seen = gt->hw.irqs(gt->hw.arg);	/* first: what comes now counts */
		if (ready(gt, c))
			return (true);
		now = xdrm_now_ns();
		if (now >= end)
			return (false);
		ns = end - now < LOOK_NS ? end - now : LOOK_NS;
		gt->hw.irq_wait(gt->hw.arg, seen, (unsigned)(ns / 1000) + 1);
		if (gt->hw.irqs(gt->hw.arg) != seen) {
			gt->irq_missed = 0;
		} else if (ready(gt, c)) {
			if (++gt->irq_missed >= MISSED_MAX) {
				say(gt, "the GPU does not interrupt: polling");
				gt->polling = true;
			}
			return (true);
		}
	}
}

/* All that is set up once, the engine included. */
static void
all_init(struct xi_gt *gt)
{
	unsigned i;

	for (i = 0; i < XDRM_ARRAY_SIZE(gt_wa); i++)
		wr(gt, gt_wa[i].reg, (rd(gt, gt_wa[i].reg) &
		    ~gt_wa[i].clear) | gt_wa[i].set);
	/* Memory types 0-7: write-back, write-combining, (display), uncached,
	 * then write-back of ages 0-3. */
	wr(gt, XI_PAT_LO, 0x07u | 0x09u << 8 | 0x03u << 16 | 0x00u << 24);
	wr(gt, XI_PAT_HI, 0x0bu | 0x1bu << 8 | 0x2bu << 16 | 0x3bu << 24);
	engine_init(gt);
}

/* ── Power ───────────────────────────────────────────────────────────── */

/*
 * With nothing to do for a while, the GPU is let go to sleep (RC6: off but
 * for a little memory that keeps its state; the hardware does that), and
 * after some more its clock is turned down, so as not to wake up fast for
 * nothing. Asleep, most of its registers are not there.
 */
#define SLEEP_HOLD_NS	5000000u
#define CLOCK_HOLD_NS	50000000u

/* (Works asleep, too.) */
static void
clock_ask(struct xi_gt *gt, bool fast)
{

	gt->clock_fast = fast;
	wr(gt, XI_RP_REQUEST,
	    XI_RP_FREQ(fast ? gt->clock_max : gt->clock_min));
}

static void
idle_tick(void *arg)
{
	struct xi_gt *gt = arg;

	if (gt->may_sleep && gt->awake) {
		/* Now: by itself, it sometimes does not for long. */
		wr(gt, XI_RC_CONTROL, XI_RC_NOW);
		wr(gt, XI_RC_STATE, XI_RC_STATE_RC6);
		let_sleep(gt);
		gt->awake = false;
		gt->n_sleeps++;
		if (gt->hw.gpu_awake != NULL)
			gt->hw.gpu_awake(gt->hw.arg, false);
		if (gt->clock_fast)
			xdrm_timer_arm(gt->idle_timer,
			    gt->idle_since + CLOCK_HOLD_NS);
	} else if (gt->clock_fast)
		clock_ask(gt, false);
}

static void
sleep_setup(struct xi_gt *gt)
{
	static const uint32_t rings[] = { 0x2000, 0x12000, 0x1a000, 0x22000 };
	unsigned i;

	wr(gt, XI_RC_CONTROL, 0);
	wr(gt, XI_RC6_WAKE_LIMIT, 54u << 16);
	wr(gt, XI_RC_INTERVAL, 125000);
	wr(gt, XI_RC_HYSTERESIS, 25);
	for (i = 0; i < XDRM_ARRAY_SIZE(rings); i++)
		wr(gt, XI_MAX_IDLE(rings[i]), 10);
	wr(gt, XI_GUC_MAX_IDLE, 10);
	wr(gt, XI_RC_SLEEP, 0);
	wr(gt, XI_MEDIA_PG_HYSTERESIS, 250);
	wr(gt, XI_RENDER_PG_HYSTERESIS, 250);
	wr(gt, XI_RC6_THRESHOLD, 37500);
	wr(gt, XI_RC_CONTROL, XI_RC_ON);
	wr(gt, XI_PG_ENABLE, 3);	/* parts of it, separately */
}

static void
sleep_stop(struct xi_gt *gt)
{

	if (!gt->may_sleep)
		return;
	gt->may_sleep = false;
	wr(gt, XI_PG_ENABLE, 0);
	wr(gt, XI_RC_CONTROL, 0);
	wr(gt, XI_RC_STATE, 0);
}

static void
clock_setup(struct xi_gt *gt)
{

	wr(gt, XI_PM_INTR_MASK, 0xffffffff);
	wr(gt, XI_RP_LIMITS, XI_RP_FREQ(gt->clock_max));
	wr(gt, XI_RP_CONTROL, XI_RP_ON);
	xdrm_lock_lock(gt->idle_lock);
	clock_ask(gt, false);
	xdrm_lock_unlock(gt->idle_lock);
}

/* At the start, and after a reset. Awake. */
static void
power_setup(struct xi_gt *gt)
{

	if (gt->clock_min != 0)
		clock_setup(gt);
	if (gt->may_sleep)
		sleep_setup(gt);
}

static int
power_start(struct xi_gt *gt)
{
	uint32_t cap = rd(gt, XI_RP_CAP);
	uint32_t min = XI_RP_CAP_MIN(cap), max = XI_RP_CAP_MAX(cap);
	char line[64];

	gt->idle_lock = xdrm_lock_create("xigpuidle", false);
	if (gt->idle_lock == NULL)
		return (ENOMEM);
	gt->idle_timer = xdrm_timer_create(idle_tick, gt, gt->idle_lock);
	if (gt->idle_timer == NULL) {
		xdrm_lock_destroy(gt->idle_lock);
		gt->idle_lock = NULL;
		return (ENOMEM);
	}
	gt->wake_lock = xdrm_lock_create("xigpuwake", true);
	if (gt->wake_lock == NULL) {
		xdrm_timer_destroy(gt->idle_timer);
		xdrm_lock_destroy(gt->idle_lock);
		gt->idle_lock = NULL;
		return (ENOMEM);
	}
	/* 100 MHz to 2 GHz, or it is not what we think. */
	if (!gt->hw.keep_clock && (min < 2 || max <= min || max > 40)) {
		snprintf(line, sizeof(line), "GPU clock: %08x? Left alone",
		    cap);
		say(gt, line);
	} else if (!gt->hw.keep_clock) {
		gt->clock_old[0] = rd(gt, XI_RP_REQUEST);
		gt->clock_old[1] = rd(gt, XI_RP_CONTROL);
		gt->clock_max = max * 3;
		gt->clock_min = min * 3;
	}
	if (!gt->hw.stay_awake) {
		gt->may_sleep = rd(gt, XI_RC6_CTX_INFO) != 0;
		if (!gt->may_sleep)
			say(gt, "GPU sleep: nowhere to save its state");
	}
	power_setup(gt);
	return (0);
}

/* Awake from here on, until power_done() as often. Any thread. */
static bool
power_up(struct xi_gt *gt)
{
	bool was;

	xdrm_lock_lock(gt->wake_lock);	/* whoever comes next: awake, then */
	xdrm_lock_lock(gt->idle_lock);
	gt->users++;
	xdrm_timer_cancel(gt->idle_timer);
	was = gt->awake;
	gt->awake = true;
	xdrm_lock_unlock(gt->idle_lock);
	if (!was) {
		gt->n_wakes++;
		if (!wake(gt)) {
			say(gt, "the GPU does not wake up");
			let_sleep(gt);
			xdrm_lock_lock(gt->idle_lock);
			gt->awake = false;
			gt->users--;
			xdrm_lock_unlock(gt->idle_lock);
			xdrm_lock_unlock(gt->wake_lock);
			return (false);
		}
		if (gt->hw.gpu_awake != NULL)
			gt->hw.gpu_awake(gt->hw.arg, true);
		if (gt->may_sleep)
			wr(gt, XI_RC_CONTROL, XI_RC_ON);
		if (gt->may_sleep && rd(gt, XI_RC6_CTX_INFO) == 0) {
			say(gt, "GPU sleep: its state got lost; no more of that");
			sleep_stop(gt);
			(void)engine_reset(gt);
			all_init(gt);
			power_setup(gt);
		}
	}
	xdrm_lock_unlock(gt->wake_lock);
	return (true);
}

static void
power_busy(struct xi_gt *gt)
{

	xdrm_lock_lock(gt->idle_lock);
	if (gt->clock_min != 0 && !gt->clock_fast)
		clock_ask(gt, true);
	xdrm_lock_unlock(gt->idle_lock);
}

static void
power_done(struct xi_gt *gt)
{

	xdrm_lock_lock(gt->idle_lock);
	if (--gt->users == 0) {
		gt->idle_since = xdrm_now_ns();
		xdrm_timer_arm(gt->idle_timer, gt->idle_since +
		    (gt->may_sleep ? SLEEP_HOLD_NS : CLOCK_HOLD_NS));
	}
	xdrm_lock_unlock(gt->idle_lock);
}

/* Awake, when it is done; or not at all. */
static void
power_stop(struct xi_gt *gt)
{

	if (gt->idle_lock == NULL)
		return;
	(void)power_up(gt);
	xdrm_timer_destroy(gt->idle_timer);
	xdrm_lock_destroy(gt->idle_lock);
	xdrm_lock_destroy(gt->wake_lock);
	gt->idle_lock = NULL;
	sleep_stop(gt);
	if (gt->clock_min == 0)
		return;
	wr(gt, XI_RP_REQUEST, gt->clock_old[0]);
	wr(gt, XI_RP_CONTROL, gt->clock_old[1]);
}

static int make_image(struct xi_gt *gt);

int
xi_gt_create(const struct xi_hw *hw, uint32_t start, uint32_t end,
    struct xi_gt **out, const char **why)
{
	struct xi_gt *gt;
	unsigned i;
	int error;

	*why = NULL;
	gt = xdrm_zalloc(sizeof(*gt));
	if (gt == NULL)
		return (ENOMEM);
	gt->hw = *hw;
	gt->ggtt_start = start;
	gt->ggtt_pages = (end - start) / 4096;
	if (gt->ggtt_pages > XI_GT_PAGES)
		gt->ggtt_pages = XI_GT_PAGES;
	gt->next_id = 1;
	/* (Nobody else is to keep it awake: the firmware did, maybe.) */
	for (i = 0; i < XDRM_ARRAY_SIZE(fw); i++)
		wr(gt, fw[i].reg, XI_CLEAR(0xffff));
	gt->awake = true;
	if (!wake(gt)) {
		*why = "the GPU does not wake up";
		let_sleep(gt);
		xdrm_free(gt);
		return (EIO);
	}
	error = xi_vm_scratch_init(gt);
	if (error == 0)
		error = buf_alloc(gt, &gt->status, 1);
	if (error == 0)
		error = buf_alloc(gt, &gt->wa, 2);
	if (error != 0)
		goto fail;
	wa_batch(gt);
	if (!engine_reset(gt)) {
		*why = "the render engine does not reset";
		error = EIO;
		goto fail;
	}
	read_fuses(gt);
	all_init(gt);
	irq_start(gt);
	error = power_start(gt);
	if (error == 0)
		error = make_image(gt);
	if (error != 0) {
		if (error != ENOMEM && error != ENOSPC)
			*why = "the render engine does not run";
		goto fail;
	}
	*out = gt;
	return (0);
fail:
	xi_gt_destroy(gt);
	return (error);
}

void
xi_gt_destroy(struct xi_gt *gt)
{

	if (gt == NULL)
		return;
	power_stop(gt);
	irq_stop(gt);
	/* It must not write to its status page any more. */
	(void)engine_reset(gt);
	wr(gt, XI_HWS_PGA, 0);
	buf_free(gt, &gt->wa);
	buf_free(gt, &gt->status);
	let_sleep(gt);
	if (!gt->lost)
		xi_vm_scratch_fini(gt);
	xdrm_free(gt->image);
	xdrm_free(gt);
}

/*
 * Its power is about to go (suspend). Nothing may be running: the caller
 * has seen to that. Awake, interrupts and sleep off, its page let go of;
 * then let go. (Resume resets the engine.) Contexts, VMs and buffers stay.
 */
void
xi_gt_suspend(struct xi_gt *gt)
{

	if (gt->suspended || gt->lost)
		return;
	(void)power_up(gt);		/* no idle timer meanwhile */
	irq_stop(gt);
	if (gt->may_sleep) {
		wr(gt, XI_PG_ENABLE, 0);
		wr(gt, XI_RC_CONTROL, 0);
		wr(gt, XI_RC_STATE, 0);
	}
	wr(gt, XI_HWS_PGA, 0);
	let_sleep(gt);
	gt->suspended = true;
}

/*
 * Its power came back with nothing in its registers, maybe the firmware's
 * GGTT: set it up again as at the start, with what it had. 0, or EIO and
 * then lost.
 */
int
xi_gt_resume(struct xi_gt *gt)
{
	unsigned i;

	if (!gt->suspended)
		return (gt->lost ? EIO : 0);
	gt->suspended = false;
	for (i = 0; i < XDRM_ARRAY_SIZE(fw); i++)
		wr(gt, fw[i].reg, XI_CLEAR(0xffff));
	if (!wake(gt)) {
		say(gt, "resume: the GPU does not wake up");
		gt->lost = true;	/* nothing runs on it, set up or not */
		let_sleep(gt);
		xdrm_lock_lock(gt->idle_lock);
		gt->awake = false;	/* (to wake first, to be let go of) */
		gt->users--;		/* xi_gt_suspend's */
		xdrm_lock_unlock(gt->idle_lock);
		return (EIO);
	}
	bufs_back(gt);
	if (!engine_reset(gt))
		return (EIO);		/* (lost, and said) */
	all_init(gt);
	irq_start(gt);
	power_setup(gt);
	power_done(gt);			/* xi_gt_suspend's */
	return (0);
}

bool
xi_gt_lost(const struct xi_gt *gt)
{

	return (gt->lost);
}

/* ── Contexts ────────────────────────────────────────────────────────── */

/*
 * The register page, for a first load; the hardware writes its own after
 * that. Places of load commands and what follows them are fixed.
 */
static void
ctx_init_regs(struct xi_ctx *c)
{
	struct xi_gt *gt = c->gt;
	uint32_t *r = (uint32_t *)((char *)c->image.kva + LRC_PAGE * 4096);
	static const uint16_t regs0[] = {
		0x244, 0x034, 0x030, 0x038, 0x03c, 0x168, 0x140, 0x110, 0x11c,
		0x114, 0x118, 0x1c0, 0x1c4, 0x1c8,
	}, regs1[] = {
		0x3a8, 0x28c, 0x288, 0x284, 0x280, 0x27c, 0x278, 0x274, 0x270,
	}, regs2[] = {
		0x028, 0x09c, 0x0c0, 0x178, 0x17c, 0x358, 0x170, 0x150, 0x154,
		0x158, 0x41c, /* and 0x600, 0x604.. 0x67c, 0x068 */
	};
	uint64_t root = xi_vm_root(c->vm);
	unsigned i;

	r[0x01] = XI_MI_LRI(XDRM_ARRAY_SIZE(regs0)) | XI_MI_LRI_POSTED;
	for (i = 0; i < XDRM_ARRAY_SIZE(regs0); i++)
		r[0x02 + 2 * i] = 0x2000u + regs0[i];
	r[0x21] = XI_MI_LRI(XDRM_ARRAY_SIZE(regs1)) | XI_MI_LRI_POSTED;
	for (i = 0; i < XDRM_ARRAY_SIZE(regs1); i++)
		r[0x22 + 2 * i] = 0x2000u + regs1[i];
	r[0x41] = XI_MI_LRI(1);
	r[0x42] = 0x20c8;
	i = XDRM_ARRAY_SIZE(regs2);
	r[0x51] = XI_MI_LRI(i + 33) | XI_MI_LRI_POSTED;
	for (i = 0; i < XDRM_ARRAY_SIZE(regs2) + 33; i++)
		r[0x52 + 2 * i] = 0x2000u + (i < XDRM_ARRAY_SIZE(regs2) ?
		    regs2[i] : i < XDRM_ARRAY_SIZE(regs2) + 32 ?
		    0x600 + 4 * (i - XDRM_ARRAY_SIZE(regs2)) : 0x68);
	r[0x55] = XI_CLEAR(XI_STOP_RING);

	/* If fresh, no 3D state is there to be loaded after this. */
	r[XI_LRC_CTL] = XI_SET(XI_CTX_NO_SYNC_SWITCH) |
	    XI_CLEAR(XI_CTX_NO_SAVE | XI_CTX_RS) |
	    (c->fresh ? XI_SET(XI_CTX_NO_RESTORE) :
	    XI_CLEAR(XI_CTX_NO_RESTORE));
	r[XI_LRC_HEAD] = r[XI_LRC_TAIL] = 0;
	r[XI_LRC_START] = c->ring.ggtt;
	r[XI_LRC_RING_CTL] = (RING_SIZE - 4096) | XI_RING_VALID;
	r[XI_LRC_WA_BB] = gt->wa.ggtt | gt->wa_len / 64;
	r[XI_LRC_WA_BB_AT] = XI_WA_BB_AT_GEN9;
	r[XI_LRC_PML4_HI] = (uint32_t)(root >> 32);
	r[XI_LRC_PML4_LO] = (uint32_t)root;
	r[XI_LRC_POWER] = gt->power;
}

struct xi_ctx *
xi_ctx_create(struct xi_gt *gt, struct xi_vm *vm)
{
	struct xi_ctx *c = xdrm_zalloc(sizeof(*c));

	if (c == NULL)
		return (NULL);
	c->gt = gt;
	c->vm = vm;
	if (buf_alloc(gt, &c->image, CTX_PAGES) != 0 ||
	    buf_alloc(gt, &c->ring, RING_PAGES + 1) != 0) {
		xi_ctx_destroy(c);
		return (NULL);
	}
	c->id = gt->next_id;
	gt->next_id = gt->next_id % 0xfffff + 1;
	/* All state there is, or it would have the last context's. */
	c->fresh = gt->image == NULL;
	if (!c->fresh)
		memcpy(c->image.kva, gt->image, CTX_PAGES * 4096);
	ctx_init_regs(c);
	return (c);
}

/* (It is not running: xi_ctx_run() waits until it has been saved.) */
void
xi_ctx_destroy(struct xi_ctx *c)
{

	if (c == NULL)
		return;
	buf_free(c->gt, &c->ring);
	buf_free(c->gt, &c->image);
	xdrm_free(c);
}

static volatile uint32_t *
ctx_number(struct xi_ctx *c)
{

	return ((volatile uint32_t *)((char *)c->ring.kva + RING_SIZE));
}

static void
emit(struct xi_ctx *c, uint64_t va)
{
	uint32_t *ring = c->ring.kva, *cs = ring + c->tail / 4;

	/* More than is ever needed; or start over. The engine is idle. */
	if (c->tail + 512 > RING_SIZE) {
		while (c->tail < RING_SIZE) {
			ring[c->tail / 4] = XI_MI_NOOP;
			c->tail += 4;
		}
		c->tail = 0;
		cs = ring;
	}
	/* Forget what was cached: page tables may have changed. On Gen9 the
	 * vertex cache's part of it takes an empty one before. */
	cs = pipe_control(cs, 0, 0, 0);
	cs = pipe_control(cs, XI_PC_CS_STALL | XI_PC_TLB_INV |
	    XI_PC_INSTR_INV | XI_PC_TEXTURE_INV | XI_PC_VF_INV |
	    XI_PC_CONST_INV | XI_PC_STATE_INV | XI_PC_WRITE | XI_PC_IN_HWSP,
	    XI_HWSP_SCRATCH, 0);
	if (c->fresh)
		cs = load_regs(cs, ctx_wa, XDRM_ARRAY_SIZE(ctx_wa));
	*cs++ = XI_MI_ARB_ON;
	*cs++ = XI_MI_BATCH_START | XI_MI_BATCH_PPGTT;
	*cs++ = (uint32_t)va;
	*cs++ = (uint32_t)(va >> 32);
	*cs++ = XI_MI_ARB_OFF;
	*cs++ = XI_MI_NOOP;
	/* Out of the caches with what it wrote; then say so. (Both in one
	 * is trouble on Kaby Lake.) */
	cs = pipe_control(cs, XI_PC_CS_STALL | XI_PC_TLB_INV |
	    XI_PC_RT_FLUSH | XI_PC_DEPTH_FLUSH | XI_PC_DC_FLUSH, 0, 0);
	cs = pipe_control(cs, XI_PC_FLUSH | XI_PC_CS_STALL | XI_PC_WRITE |
	    XI_PC_GGTT, c->ring.ggtt + RING_SIZE, ++c->seq);
	*cs++ = XI_MI_ARB_ON;
	*cs++ = XI_MI_NOOP;
	if ((cs - ring) % 2 != 0)
		*cs++ = XI_MI_NOOP;
	c->tail = (uint32_t)(cs - ring) * 4 % RING_SIZE;
}

static bool
finished(struct xi_gt *gt, struct xi_ctx *c)
{

	(void)gt;
	return (*ctx_number(c) == c->seq);
}

int
xi_ctx_run(struct xi_ctx *c, uint64_t va, unsigned timeout_ms)
{
	struct xi_gt *gt = c->gt;
	uint32_t *regs = (uint32_t *)((char *)c->image.kva + LRC_PAGE * 4096);
	char line[128];
	unsigned i;
	bool done = false;

	if (c->dead || gt->lost)
		return (EIO);
	if (!power_up(gt)) {
		c->dead = true;
		return (EIO);
	}
	power_busy(gt);
	gt->n_runs++;
	emit(c, va);
	regs[XI_LRC_TAIL] = c->tail;
	submit(gt, c->id, c->image.ggtt | XI_DESC_VALID | XI_DESC_48BIT |
	    XI_DESC_PRIVILEGE | (c->ran ? 0 : XI_DESC_FORCE_RESTORE));
	c->ran = true;
	c->fresh = false;
	for (i = 0; i < 200 && !done; i++)	/* often that is enough */
		done = finished(gt, c);
	if (!done)
		done = wait_until(gt, finished, c, timeout_ms);
	/* And its context saved. */
	if (done && wait_until(gt, idle, c, 100)) {
		power_done(gt);
		return (0);
	}

	snprintf(line, sizeof(line), "GPU hang: at %08x, command %08x, "
	    "fault %08x, error %08x, status %08x", rd(gt, XI_ACTHD),
	    rd(gt, XI_IPEHR), rd(gt, XI_FAULT), rd(gt, XI_EIR),
	    rd(gt, XI_CSB_PTR));
	say(gt, line);
	gt->resets++;
	c->dead = true;
	wr(gt, XI_FAULT, 0);
	if (engine_reset(gt))
		engine_init(gt);
	power_setup(gt);	/* it may have been reset too */
	power_done(gt);
	return (ETIMEDOUT);
}

#define GOLDEN_VA	0x100000u

/* What contexts start as: one that has been through the golden batch. */
static int
make_image(struct xi_gt *gt)
{
	struct xi_vm *vm = xi_vm_create(gt);
	struct xi_ctx *c = NULL;
	struct xdrm_mem *mem = NULL;
	size_t pages = (xi_golden_dwords * 4 + 4095) / 4096;
	uint32_t *p;
	unsigned i;
	int error = ENOMEM;

	if (vm == NULL)
		return (ENOMEM);
	mem = xdrm_mem_alloc(pages * 4096, false, (void **)&p);
	if (mem == NULL)
		goto out;
	memcpy(p, xi_golden, xi_golden_dwords * 4);
	for (i = 0; i < xi_golden_nrelocs; i++)
		p[xi_golden_relocs[i] / 4] += GOLDEN_VA;
	error = xi_vm_map(vm, GOLDEN_VA, mem, 0, pages, true);
	if (error != 0)
		goto out;
	c = xi_ctx_create(gt, vm);
	if (c == NULL) {
		error = ENOSPC;
		goto out;
	}
	error = xi_ctx_run(c, GOLDEN_VA, 500);
	if (error != 0)
		goto out;
	gt->image = xdrm_zalloc(CTX_PAGES * 4096);
	if (gt->image == NULL)
		error = ENOMEM;
	else
		memcpy(gt->image, c->image.kva, CTX_PAGES * 4096);
out:
	xi_ctx_destroy(c);
	xi_vm_destroy(vm);
	if (mem != NULL && !gt->lost)
		xdrm_mem_free(mem);
	return (error);
}

void
xi_gt_info(const struct xi_gt *gt, uint32_t *slices, uint32_t *subslices,
    unsigned *eus)
{

	*slices = gt->slices;
	*subslices = gt->subslices;
	*eus = gt->eus;
}

/* The render engine's clock, 36 bits. */
void
xi_gt_status(struct xi_gt *gt, char *line, size_t size)
{
	uint32_t ack[XDRM_ARRAY_SIZE(fw)], rc = 0;
	unsigned i;
	bool awake;

	xdrm_lock_lock(gt->idle_lock);
	awake = gt->awake;
	for (i = 0; i < XDRM_ARRAY_SIZE(fw); i++)
		ack[i] = rd(gt, fw[i].ack);
	if (awake)
		rc = rd(gt, XI_RC_CONTROL);
	snprintf(line, size, "%s, idle for %u ms; clock %s; batches %u, "
	    "reads %u, wakes %u, sleeps %u, nudges %u, resets %u; "
	    "acks %x %x %x, core %08x, control %08x, slept %08x",
	    awake ? "held awake" : gt->may_sleep ? "may sleep" : "let go",
	    (unsigned)((xdrm_now_ns() - gt->idle_since) / 1000000),
	    gt->clock_min == 0 ? "as it was" : gt->clock_fast ? "fast" :
	    "slow", gt->n_runs, gt->n_reads, gt->n_wakes, gt->n_sleeps,
	    gt->n_nudges, gt->resets, ack[0], ack[1], ack[2],
	    rd(gt, XI_CORE_STATUS), rc, rd(gt, XI_RC6_TIME));
	xdrm_lock_unlock(gt->idle_lock);
}

uint64_t
xi_gt_timestamp(struct xi_gt *gt)
{
	uint32_t hi, lo;

	if (!power_up(gt))
		return (0);
	gt->n_reads++;
	do {
		hi = rd(gt, XI_TIMESTAMP + 4);
		lo = rd(gt, XI_TIMESTAMP);
	} while (hi != rd(gt, XI_TIMESTAMP + 4));
	power_done(gt);
	return ((uint64_t)hi << 32 | lo);
}

unsigned
xi_gt_resets(const struct xi_gt *gt)
{

	return (gt->resets);
}

/* ── Does it work? ───────────────────────────────────────────────────── */

#define TEST_RUNS	200
#define SLEEP_TEST_MS	500u
#define TEST_VA		0x123456789000ull

struct test {
	struct xi_vm *vm;
	struct xi_ctx *ctx;
	struct xdrm_mem *mem;
	uint32_t *kva;
};

static void
test_fini(struct xi_gt *gt, struct test *t)
{

	xi_ctx_destroy(t->ctx);
	xi_vm_destroy(t->vm);
	if (t->mem != NULL && !xi_gt_lost(gt))
		xdrm_mem_free(t->mem);
}

/* A batch in page 0 that writes val to page 1. */
static void
test_batch(struct test *t, uint32_t val)
{
	uint64_t to = TEST_VA + 4096 + 16;
	uint32_t *b = t->kva;

	*b++ = XI_MI_STORE_DWORD;
	*b++ = (uint32_t)to;
	*b++ = (uint32_t)(to >> 32);
	*b++ = val;
	*b++ = XI_MI_BATCH_END;
	*b++ = XI_MI_NOOP;
}

int
xi_gt_selftest(struct xi_gt *gt, bool hang)
{
	struct test t[2];
	char line[128];
	uint64_t start, ns;
	unsigned i, n, irqs, bad = 0;
	int error = 0;

	memset(t, 0, sizeof(t));
	for (n = 0; n < 2; n++) {
		t[n].vm = xi_vm_create(gt);
		if (t[n].vm == NULL) {
			error = ENOMEM;
			goto out;
		}
		t[n].ctx = xi_ctx_create(gt, t[n].vm);
		t[n].mem = xdrm_mem_alloc(2 * 4096, false,
		    (void **)&t[n].kva);
		if (t[n].ctx == NULL || t[n].mem == NULL) {
			error = ENOMEM;
			goto out;
		}
		error = xi_vm_map(t[n].vm, TEST_VA, t[n].mem, 0, 2, true);
		if (error != 0)
			goto out;
	}
	/* In turn, at the same address of two address spaces. */
	irqs = gt->irq_on ? gt->hw.irqs(gt->hw.arg) : 0;
	start = xdrm_now_ns();
	for (i = 0; i < TEST_RUNS && error == 0; i++) {
		n = i % 2;
		test_batch(&t[n], 0xc0de0000u + i);
		error = xi_ctx_run(t[n].ctx, TEST_VA, 500);
		if (error == 0 && (((volatile uint32_t *)t[n].kva)[1024 + 4] !=
		    0xc0de0000u + i || (i > 0 &&
		    ((volatile uint32_t *)t[!n].kva)[1024 + 4] !=
		    0xc0de0000u + i - 1)))
			bad++;
	}
	ns = xdrm_now_ns() - start;
	if (error == 0 && bad > 0)
		error = EIO;
	snprintf(line, sizeof(line), "GPU test: %u of %u batches, %u wrong, "
	    "%u us each, %u interrupts%s", i, TEST_RUNS, bad,
	    (unsigned)(ns / 1000 / (i ? i : 1)), gt->irq_on ?
	    gt->hw.irqs(gt->hw.arg) - irqs : 0, gt->polling ||
	    !gt->irq_on ? " (polled)" : "");
	say(gt, line);
	if (gt->clock_min != 0 && power_up(gt)) {
		snprintf(line, sizeof(line), "GPU clock: %u to %u MHz, "
		    "was %u at the end of that", gt->clock_min * 50 / 3,
		    gt->clock_max * 50 / 3,
		    XI_RP_ACTUAL(rd(gt, XI_RP_STATUS)) * 50 / 3);
		power_done(gt);
		say(gt, line);
	}
	if (error == 0 && gt->may_sleep) {
		/* Nothing for a while; then it must still know all it did. */
		uint32_t from = rd(gt, XI_RC6_TIME);

		gt->hw.delay_us(gt->hw.arg, SLEEP_TEST_MS * 1000);
		snprintf(line, sizeof(line), "GPU sleep: %u of %u ms",
		    (unsigned)((uint64_t)(rd(gt, XI_RC6_TIME) - from) * 1280 /
		    1000000), SLEEP_TEST_MS);
		for (n = 0; n < 2 && error == 0; n++) {
			test_batch(&t[n], 0xbed0 + n);
			error = xi_ctx_run(t[n].ctx, TEST_VA, 500);
			if (error == 0 && ((volatile uint32_t *)t[n].kva)
			    [1024 + 4] != 0xbed0 + n)
				error = EIO;
		}
		say(gt, line);
		if (error != 0)
			say(gt, "GPU sleep: does not work after it");
	}
	if (error == 0 && hang) {
		/* Jump to itself; then the other context must still run. */
		t[0].kva[0] = XI_MI_BATCH_START | XI_MI_BATCH_PPGTT;
		t[0].kva[1] = (uint32_t)TEST_VA;
		t[0].kva[2] = (uint32_t)(TEST_VA >> 32);
		if (xi_ctx_run(t[0].ctx, TEST_VA, 200) != ETIMEDOUT)
			error = EIO;
		test_batch(&t[1], 0xfeed);
		if (error == 0)
			error = xi_ctx_run(t[1].ctx, TEST_VA, 500);
		if (error == 0 &&
		    ((volatile uint32_t *)t[1].kva)[1024 + 4] != 0xfeed)
			error = EIO;
		say(gt, error == 0 ? "GPU test: recovered from a hang" :
		    "GPU test: did not recover from a hang");
	}
out:
	test_fini(gt, &t[0]);
	test_fini(gt, &t[1]);
	say(gt, error == 0 ? "GPU test: passed" : "GPU test: FAILED");
	return (error);
}
