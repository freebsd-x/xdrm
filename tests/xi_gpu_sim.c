/*
 * A simulated Gen9 render engine.
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The FreeBSD-X Project
 *
 * Offsets and commands are spelled out, not taken from xi_gt_regs.h, so
 * that a wrong definition there fails the tests. A physical address is a
 * pointer here (see os/user).
 */
#include <stdarg.h>

#include "xdrm/xdrm.h"
#include "../drivers/intel/xi_gem.h"
#include "../os/user/xdrm_test.h"
#include "xi_gpu_sim.h"

#define PTE_AT	0x800000u
#define NPTES	0x80000u		/* 2 GB */
#define FUSES	0x9120u

static uint32_t regs[0x200000 / 4];
static uint64_t ptes[NPTES];
static int mode;
static unsigned bad, denied, batches, elsp_n;
static char why[128], last_log[128];
static uint32_t elsp[4];
static bool hung, reset_ready;
static struct xi_hw self;
static unsigned irqs, waits;
static bool in_irq, pending;
static uint64_t due, asleep_since, slept;

/* Translations it remembers until told not to. */
#define NTLB 256
static struct { uint64_t root, va, pte; } tlb[NTLB];
static unsigned ntlb;
static uint64_t last_pte, store_pte;

static void __attribute__((format(printf, 1, 2)))
oops(const char *fmt, ...)
{
	va_list ap;

	if (bad++ > 0)
		return;
	va_start(ap, fmt);
	vsnprintf(why, sizeof(why), fmt, ap);
	va_end(ap);
}

static uint32_t *
at_phys(uint64_t pte, uint64_t addr)
{

	return ((uint32_t *)(uintptr_t)((pte & 0xfffffffff000ull) |
	    (addr & 0xffc)));
}

static uint32_t *
at_ggtt(uint32_t addr)
{
	uint64_t pte = addr / 4096 < NPTES ? ptes[addr / 4096] : 0;

	if (!(pte & 1) || pte == 0xdead0001) {
		oops("GGTT %08x: nothing there", addr);
		return (NULL);
	}
	return (at_phys(pte, addr));
}

static uint32_t *
at_va(uint64_t root, uint64_t va, bool *ro)
{
	uint64_t pte = root;
	unsigned i;
	int l;

	for (i = 0; i < ntlb; i++)
		if (tlb[i].root == root && tlb[i].va == va >> 12)
			goto out;
	*ro = false;
	for (l = 3; l >= 0; l--) {
		pte = ((uint64_t *)(uintptr_t)(pte & 0xfffffffff000ull))
		    [(va >> (12 + 9 * l)) & 511];
		if ((pte & 3) != 3 && (l > 0 || (pte & 3) != 1)) {
			oops("%#llx: page table entry %#llx",
			    (unsigned long long)va, (unsigned long long)pte);
			return (NULL);
		}
	}
	if (ntlb < NTLB) {
		tlb[ntlb].root = root;
		tlb[ntlb].va = va >> 12;
		tlb[ntlb++].pte = pte;
		i = ntlb - 1;
	} else {
		ntlb = 0;
		return (at_va(root, va, ro));
	}
out:
	*ro = !(tlb[i].pte & 2);
	last_pte = tlb[i].pte;
	return (at_phys(tlb[i].pte, va));
}

static bool
may_write(uint32_t reg)
{
	unsigned i;

	if (reg >= 0x2600 && reg < 0x2680)
		return (true);		/* its general registers */
	for (i = 0; i < 12; i++)
		if (regs[0x24d0 / 4 + i] == reg)
			return (true);
	return (false);
}

/* What else a context holds: here, in its image's page 2. */
static bool
in_context(uint32_t reg)
{
	static const uint32_t some[] = { 0x2580, 0x7004, 0x7014, 0x7300,
	    0xe100, 0xe180, 0xe184, 0xe188, 0xe194, 0xe4f0 };
	unsigned i;

	for (i = 0; i < sizeof(some) / sizeof(some[0]); i++)
		if (some[i] == reg)
			return (true);
	return (reg >= 0x2600 && reg < 0x2680);
}

static void
set_reg(uint32_t reg, uint32_t val)
{

	if (reg >= sizeof(regs))
		return;
	if (in_context(reg) && (reg < 0x2600 || reg >= 0x2680))
		/* the upper half says which bits */
		regs[reg / 4] = (regs[reg / 4] & ~(val >> 16)) |
		    (val & (val >> 16));
	else
		regs[reg / 4] = val;
}

/* Where commands come from. */
struct stream {
	uint64_t root;
	uint32_t hwsp;
	bool user;		/* batch: in the address space, unprivileged */
	uint64_t at;
	unsigned steps;
};

static uint32_t
fetch(struct stream *s)
{
	bool ro;
	uint32_t *p = s->user ? at_va(s->root, s->at, &ro) :
	    at_ggtt((uint32_t)s->at);

	s->at += 4;
	return (p != NULL ? *p : 0xffffffff);
}

static void
store(struct stream *s, bool ggtt, uint64_t addr, uint32_t val)
{
	bool ro = false;
	uint32_t *p;

	if (ggtt && s->user) {
		denied++;
		return;
	}
	p = ggtt ? at_ggtt((uint32_t)addr) : at_va(s->root, addr, &ro);
	if (!ggtt)
		store_pte = last_pte;
	if (p != NULL && !ro)
		*p = val;
}

/* Run from s->at: until end (a ring) or the batch's end. False: hangs. */
static bool
run(struct stream *s, uint64_t end)
{

	while (s->user || s->at != end) {
		uint32_t op, a, b, v;
		unsigned n;

		/* A ring goes round. */
		if (!s->user && s->at == (uint64_t)regs[0x2038 / 4] +
		    (regs[0x203c / 4] & 0x1ff000) + 4096) {
			s->at = regs[0x2038 / 4];
			if (s->at == end)
				break;
		}
		op = fetch(s);
		if (++s->steps > 20000)
			return (false);
		if (op == 0 || op == 0x04000000 || op == 0x04000001 ||
		    op == 0x02800000)
			continue;
		if (op == 0x05000000) {
			if (!s->user)
				oops("a batch end in the ring");
			return (true);
		}
		if ((op & ~0x1000u & 0xffffff00) == 0x11000000) {
			for (n = ((op & 0xff) + 1) / 2; n > 0; n--) {
				a = fetch(s);
				v = fetch(s);
				if (s->user && !may_write(a))
					denied++;
				else
					set_reg(a, v);
			}
		} else if ((op & ~0x400000u) == 0x10000002) {
			a = fetch(s);
			b = fetch(s);
			v = fetch(s);
			store(s, (op & 0x400000) != 0,
			    (uint64_t)b << 32 | a, v);
		} else if (op == 0x12400002) {	/* register to memory */
			v = fetch(s);
			a = fetch(s);
			b = fetch(s);
			store(s, true, (uint64_t)b << 32 | a, gpu_reg(v));
		} else if (op == 0x14c00002) {	/* and back */
			uint32_t *p;

			v = fetch(s);
			a = fetch(s);
			(void)fetch(s);
			p = s->user ? NULL : at_ggtt(a);
			if (p != NULL)
				set_reg(v, *p);
		} else if (op == 0x7a000004) {
			uint32_t f = fetch(s);

			a = fetch(s);
			b = fetch(s);
			v = fetch(s);
			(void)fetch(s);
			if (f & 1u << 18)
				ntlb = 0;
			if ((f & 3u << 14) == 1u << 14) {
				if (a % 8 != 0)
					oops("unaligned post-sync write");
				if (f & 1u << 21)
					store(s, true, s->hwsp + a, v);
				else
					store(s, (f & 1u << 24) != 0,
					    (uint64_t)b << 32 | a, v);
			}
		} else if (op == 0x18800101) {
			struct stream sub = *s;

			a = fetch(s);
			b = fetch(s);
			if (s->user) {		/* a jump */
				s->at = (uint64_t)b << 32 | a;
				continue;
			}
			sub.user = true;
			sub.at = (uint64_t)b << 32 | a;
			batches++;
			if (!run(&sub, 0))
				return (false);
			s->steps = sub.steps;
		} else if (op >> 29 == 3) {	/* 3D: not for us */
			/* (PIPELINE_SELECT and VF_STATISTICS have no more) */
			n = op >> 16 == 0x6904 || op >> 16 == 0x680b ? 0 :
			    (op & 0xff) + 1;
			while (n-- > 0)
				(void)fetch(s);
		} else {
			oops("command %08x at %#llx", op,
			    (unsigned long long)s->at - 4);
			return (false);
		}
	}
	return (true);
}

/* Its interrupt, if nothing is in the way of it. */
static void
interrupt(void)
{

	if (in_irq || mode == GPU_SLOW_NO_IRQ || self.irqs == NULL)
		return;
	while ((regs[0x44308 / 4] & regs[0x4430c / 4]) != 0 &&
	    regs[0x44200 / 4] == 0x80000000) {
		in_irq = true;
		if (xi_gt_irq(&self))
			irqs++;
		else
			oops("an interrupt that was not");
		in_irq = false;
	}
}

static void
csb(uint32_t status, uint32_t id)
{
	unsigned to = regs[0x23a0 / 4] & 7;

	to = to >= 5 ? 0 : to + 1;
	regs[0x2370 / 4 + 2 * to] = status;
	regs[0x2374 / 4 + 2 * to] = id;
	regs[0x23a0 / 4] = (regs[0x23a0 / 4] & ~7u) | to;
	if (!(regs[0x20a8 / 4] & 0x100) && !(regs[0x44304 / 4] & 0x100))
		regs[0x44308 / 4] |= 0x100;
	interrupt();
}

static void
context_regs(uint32_t base, bool save)
{
	uint32_t reg, *p = at_ggtt(base + 2 * 4096);

	for (reg = 0x2000; reg < 0x10000 && p != NULL; reg += 4)
		if (in_context(reg)) {
			if (save)
				*p = regs[reg / 4];
			else
				regs[reg / 4] = *p;
			p++;
		}
}

static const uint16_t image_regs[] = {
	0x244, 0x34, 0x30, 0x38, 0x3c, 0x168, 0x140, 0x110, 0x11c, 0x114,
	0x118, 0x1c0, 0x1c4, 0x1c8, 0x3a8, 0x28c, 0x288, 0x284, 0x280, 0x27c,
	0x278, 0x274, 0x270, 0xc8,
};

static void
execute(uint32_t id, uint32_t desc)
{
	uint32_t base = desc & 0xfffff000, *r, i, n = 0, ring, size;
	uint32_t seen[sizeof(image_regs) / sizeof(image_regs[0])];
	struct stream s;

	if ((desc & 0xfff & ~4u) != 0x119 || id == 0)
		oops("descriptor %08x %08x", id, desc);
	for (i = 0; i < 22; i++)
		if (at_ggtt(base + i * 4096) == NULL)
			return;
	r = at_ggtt(base + 4096);
	if (r == NULL)
		return;
	/* The load commands, up to the power register's. */
	for (i = 0; i < 0x44; ) {
		uint32_t op = r[i++], k;

		if (op == 0)
			continue;
		if ((op & ~0x1000u & 0xffffff00) != 0x11000000) {
			oops("context image: %08x at %x", op, i - 1);
			return;
		}
		for (k = ((op & 0xff) + 1) / 2; k > 0; k--, i += 2) {
			if (n >= sizeof(seen) / sizeof(seen[0]) ||
			    r[i] != 0x2000u + image_regs[n]) {
				oops("context image: register %08x at %x",
				    r[i], i);
				return;
			}
			seen[n++] = i;
			set_reg(r[i], r[i + 1]);
		}
	}
	if (n != sizeof(seen) / sizeof(seen[0])) {
		oops("context image: %u registers", n);
		return;
	}
	/* Nothing was ever saved to it: it must not be loaded whole. */
	if (r[0x400 - 1] == 0 && (regs[0x2244 / 4] & 0x10001) != 0x10001)
		oops("loads a context that was never saved");
	if ((regs[0x2244 / 4] & 1) == 0)
		context_regs(base, false);
	if ((regs[0x229c / 4] & 0x8000) == 0)
		oops("no run list mode");
	ring = regs[0x2038 / 4];
	size = (regs[0x203c / 4] & 0x1ff000) + 4096;
	if (!(regs[0x203c / 4] & 1) || regs[0x2030 / 4] >= size ||
	    regs[0x2034 / 4] >= size || regs[0x2030 / 4] % 8 != 0) {
		oops("ring %08x, %08x to %08x", regs[0x203c / 4],
		    regs[0x2034 / 4], regs[0x2030 / 4]);
		return;
	}
	csb(1, id);
	memset(&s, 0, sizeof(s));
	s.root = (uint64_t)regs[0x2274 / 4] << 32 | regs[0x2270 / 4];
	s.hwsp = base;
	/* What to run at a context switch. */
	i = regs[0x21c4 / 4];
	if (regs[0x21c8 / 4] != 0x26 << 6 || (i & 0x3f) == 0)
		oops("context switch batch %08x at %08x", i,
		    regs[0x21c8 / 4]);
	s.at = i & ~0x3fu;
	if (!run(&s, s.at + (i & 0x3f) * 64)) {
		hung = true;
		return;
	}
	s.at = ring + regs[0x2034 / 4];
	if (mode == GPU_DEAF || !run(&s, ring + regs[0x2030 / 4])) {
		regs[0x2074 / 4] = (uint32_t)s.at;
		hung = true;
		return;
	}
	/* Saved: what it holds now is all good. */
	for (i = 0; i < n; i++)
		if (image_regs[i] == 0x34)
			r[seen[i] + 1] = regs[0x2030 / 4];
		else if (image_regs[i] == 0x244)
			r[seen[i] + 1] = 0x00090008;
	context_regs(base, true);
	r[0x400 - 1] = 1;
	if (mode != GPU_NEVER_IDLE)
		csb(0x18, id);
}

/* ── Registers ── */

static bool
needs_wake(uint32_t reg)
{

	return ((reg >= 0x2000 && reg < 0x2700) || (reg >= 0x4000 &&
	    reg < 0x5000) || (reg >= 0x7000 && reg < 0x8000) ||
	    (reg >= 0x9800 &&
	    reg < 0xb000 && reg != 0xa278 && reg != 0xa188 && reg != 0xa270) ||
	    (reg >= 0xb000 && reg < 0xb480) || (reg >= 0xc800 &&
	    reg < 0xd000) || (reg >= 0xe000 && reg < 0xe900));
}

static bool
held_awake(void)
{

	return ((regs[0xd84 / 4] & regs[0x130044 / 4] & regs[0xd88 / 4] & 1));
}

/* Nobody keeps it awake; and it was told that it may. */
static uint64_t
asleep_ns(void)
{

	return (slept + (asleep_since != 0 ? xdrm_now_ns() - asleep_since : 0));
}

static void
woken(bool is)
{
	unsigned i;

	if (is && asleep_since != 0) {
		slept = asleep_ns();
		asleep_since = 0;
		if (mode == GPU_FORGETS) {
			regs[0x8504 / 4] = 0;
			for (i = 0x2000; i < 0x2700; i += 4)
				if (i != 0x23a0)
					regs[i / 4] = 0;
			for (i = 0x4000; i < 0x5000; i += 4)
				regs[i / 4] = 0;
			for (i = 0xc800; i < 0xd000; i += 4)
				regs[i / 4] = 0;
		}
	} else if (!is && asleep_since == 0 &&
	    /* (Left to itself, it may, or not.) */
	    regs[0xa090 / 4] == 0x40000 && regs[0xa094 / 4] == 0x40000)
		asleep_since = xdrm_now_ns();
}

static uint32_t
rd(void *arg, uint32_t reg)
{

	(void)arg;
	if (reg == 0x138108)
		return ((uint32_t)(asleep_ns() / 1280));
	if (reg == 0x44200)
		return (regs[reg / 4] |
		    ((regs[0x44308 / 4] & regs[0x4430c / 4]) != 0));
	if (reg >= PTE_AT)
		return ((uint32_t)(ptes[(reg - PTE_AT) / 8] >>
		    (reg % 8 * 8)));
	if (needs_wake(reg) && (regs[0xd84 / 4] & regs[0x130044 / 4] &
	    regs[0xd88 / 4] & 1) == 0)
		oops("read of %x asleep", reg);
	return (regs[reg / 4]);
}

static void
reset(uint32_t val)
{
	static const uint32_t kept[] = { 0x23a0 };
	unsigned i;

	regs[0x941c / 4] = 0;
	if (mode == GPU_NO_RESET ||
	    (mode == GPU_ONLY_FULL_RESET && val != 1)) {
		regs[0x941c / 4] = val;
		return;
	}
	if (!reset_ready)
		oops("reset without asking");
	for (i = 0x2000; i < 0x2700; i += 4)
		if (i != kept[0])
			regs[i / 4] = 0;
	regs[0x23a0 / 4] = 7;		/* what it starts with */
	reset_ready = false;
	hung = false;
	ntlb = 0;
}

static void
wr(void *arg, uint32_t reg, uint32_t val)
{
	uint32_t set = val & (val >> 16), clear = ~val & (val >> 16);

	(void)arg;
	if (needs_wake(reg) && reg != 0xa008 && !held_awake())
		oops("write of %x asleep", reg);
	switch (reg) {
	case 0xa278: case 0xa188: case 0xa270: {
		uint32_t ack = reg == 0xa278 ? 0xd84 : reg == 0xa188 ?
		    0x130044 : 0xd88;

		if (mode != GPU_ASLEEP && (mode != GPU_WAKES_LATE ||
		    set != 1)) {
			regs[ack / 4] = (regs[ack / 4] & ~clear) | set;
			if (mode == GPU_WAKES_LATE && (set & 0x8000))
				regs[ack / 4] |= 1;
		}
		woken(held_awake());
		break;
	}
	case 0x941c:
		reset(val);
		break;
	case 0x20d0:
		regs[reg / 4] = (regs[reg / 4] & ~clear) | set;
		if (regs[reg / 4] & 1) {
			regs[reg / 4] |= 2;
			reset_ready = true;
		}
		break;
	case 0x209c:
		regs[reg / 4] = (regs[reg / 4] & ~clear) | set;
		if (!hung)
			regs[reg / 4] |= 0x200;
		break;
	case 0x229c: case 0x20e0: case 0x20d4: case 0x23a0:
		regs[reg / 4] = (regs[reg / 4] & ~clear) | set;
		break;
	case 0x2230:
		elsp[elsp_n++] = val;
		if (elsp_n < 4)
			break;
		elsp_n = 0;
		if (elsp[0] != 0 || elsp[1] != 0)
			oops("two contexts");
		if (hung)
			oops("submitted to a hung engine");
		else if (mode == GPU_SLOW || mode == GPU_SLOW_NO_IRQ ||
		    mode == GPU_LONG) {
			pending = true;
			due = xdrm_now_ns() + (mode == GPU_LONG ? 30000000 :
			    3000000);
		} else
			execute(elsp[2], elsp[3]);
		break;
	case 0x44308:
		regs[reg / 4] &= ~val;
		break;
	case 0x44200:
		regs[reg / 4] = val & 0x80000000;
		interrupt();
		break;
	default:
		if (reg < sizeof(regs))
			regs[reg / 4] = val;
	}
}

static void
wr64(void *arg, uint32_t reg, uint64_t val)
{

	(void)arg;
	if (reg < PTE_AT || (reg - PTE_AT) / 8 >= NPTES)
		oops("64-bit write of %x", reg);
	else if ((reg - PTE_AT) / 8 < 0x30000 || (reg - PTE_AT) / 8 >= 0x31000)
		oops("GGTT entry %x is not ours", (reg - PTE_AT) / 8);
	else
		ptes[(reg - PTE_AT) / 8] = val;
}

static void (*on_wait)(void);

void
gpu_on_wait(void (*fn)(void))
{

	on_wait = fn;
}

static void
delay(void *arg, unsigned us)
{

	(void)arg;
	waits++;
	if (pending && on_wait != NULL) {
		void (*fn)(void) = on_wait;

		on_wait = NULL;
		fn();
	}
	xdrm_test_advance((uint64_t)us * 1000);
	if (pending && xdrm_now_ns() >= due) {
		pending = false;
		execute(elsp[2], elsp[3]);
	}
}

static unsigned
irqs_so_far(void *arg)
{

	(void)arg;
	return (irqs);
}

/* (Nothing happens but when we are told that time passes.) */
static void
irq_wait(void *arg, unsigned seen, unsigned us)
{
	unsigned step;

	for (; irqs == seen && us > 0; us -= step) {
		step = us < 100 ? us : 100;
		delay(arg, step);
		waits--;
	}
	waits++;
}

static void
logs(void *arg, const char *line)
{

	(void)arg;
	snprintf(last_log, sizeof(last_log), "%s", line);
}

void
gpu_hw(struct xi_hw *hw)
{

	memset(hw, 0, sizeof(*hw));
	hw->rd = rd;
	hw->wr = wr;
	hw->wr64 = wr64;
	hw->delay_us = delay;
	hw->log = logs;
	hw->irqs = irqs_so_far;
	hw->irq_wait = irq_wait;
	self = *hw;
	hw->ggtt_size = (uint64_t)NPTES * 4096;
}

void
gpu_reset(int how)
{
	unsigned i;

	memset(regs, 0, sizeof(regs));
	for (i = 0; i < NPTES; i++)
		ptes[i] = 0xdead0001;	/* the firmware's */
	mode = how;
	asleep_since = slept = 0;
	regs[0x8504 / 4] = 1;
	bad = denied = batches = elsp_n = ntlb = irqs = waits = 0;
	hung = reset_ready = in_irq = pending = false;
	regs[0x145998 / 4] = 0x061217;	/* 300 to 1150 MHz */
	regs[0xa008 / 4] = 0x77;
	regs[0xa024 / 4] = 0x88;
	regs[0x4440c / 4] = regs[0xc400c / 4] = 1;	/* the firmware's */
	why[0] = last_log[0] = '\0';
	/* One slice; subslice 3 of 4 is not there; each 8 EUs. */
	regs[FUSES / 4] = 1u << 25 | 1u << 23;
	regs[0x23a0 / 4] = 7;
}

/*
 * Suspend to RAM: the registers are lost (but what the firmware sets at
 * boot, which it sets again on resume), the engine and its interrupts with
 * them. Memory stays. ggtt: the GGTT is the firmware's again, too.
 */
void
gpu_power_loss(bool ggtt)
{
	const uint32_t fuses = regs[FUSES / 4], rp = regs[0x145998 / 4];
	const uint32_t rc6a = regs[0xa008 / 4], rc6b = regs[0xa024 / 4];
	unsigned i;

	memset(regs, 0, sizeof(regs));
	if (ggtt)
		for (i = 0; i < NPTES; i++)
			ptes[i] = 0xdead0001;
	regs[0x8504 / 4] = 1;
	regs[0x145998 / 4] = rp;
	regs[0xa008 / 4] = rc6a;
	regs[0xa024 / 4] = rc6b;
	regs[0x4440c / 4] = regs[0xc400c / 4] = 1;
	regs[FUSES / 4] = fuses;
	regs[0x23a0 / 4] = 7;
	hung = reset_ready = in_irq = pending = false;
	elsp_n = ntlb = 0;
	asleep_since = 0;
}

int
gpu_attach(void)
{
	struct xi_hw hw;
	struct xi_gt *gt;
	const char *why;
	int error;

	gpu_hw(&hw);
	error = xi_gt_create(&hw, 0x30000000, 0x31000000, &gt, &why);
	return (error != 0 ? error : xi_gem_attach(xdrm_test_device(), gt,
	    0x5917, 7));
}

void
gpu_set_gem_limit(uint64_t bytes)
{

	xdrm_test_device()->gem_limit = bytes;
}

uint32_t
gpu_peek(uint32_t reg)
{

	return (rd(NULL, reg));
}

void
gpu_set_reg(uint32_t reg, uint32_t val)
{

	regs[reg / 4] = val;
}

void
gpu_set_mode(int how)
{

	mode = how;
}

uint32_t
gpu_reg(uint32_t reg)
{

	return (reg < sizeof(regs) ? regs[reg / 4] : 0);
}

uint64_t
gpu_ggtt(uint32_t addr)
{

	return (ptes[addr / 4096]);
}

unsigned
gpu_bad(void)
{

	return (bad);
}

const char *
gpu_bad_why(void)
{

	return (why);
}

unsigned
gpu_denied(void)
{

	return (denied);
}

uint64_t
gpu_store_pte(void)
{

	return (store_pte);
}

unsigned
gpu_irqs(void)
{

	return (irqs);
}

unsigned
gpu_waits(void)
{

	return (waits);
}

unsigned
gpu_batches(void)
{

	return (batches);
}

const char *
gpu_log(void)
{

	return (last_log);
}
