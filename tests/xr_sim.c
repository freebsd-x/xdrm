/*
 * A simulated DCE 5 display, for xdrm_radeon's tests.
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The FreeBSD-X Project
 *
 * Register numbers are literal on purpose: they check xr_regs.h.
 */
#include "xr_sim.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

#include "../drivers/radeon/xr_drv.h"
#include "../os/user/xdrm_test.h"

#define HT	800		/* 640x480 at 25.175 MHz: 59.94 Hz */
#define VT	525
#define V_END	35		/* sync 2, back porch 33 */
#define V_START	515
#define CLOCK	25175000ull
#define VRAM	(256ull << 20)
#define PITCH	704		/* pixels: not the width */
#define FW_AT	0x10000u
/* Memory compared at a flush: this much at each 32 MB. */
#define WINDOW	(PITCH * XSIM_H * 4 + FW_AT)
#define WINDOWS	4

static uint32_t regs[0x20000 / 4];
static uint32_t off;			/* the CRTC's registers */
static uint8_t *cpu, *gpu;		/* as written; as the display sees it */
static uint64_t aperture, shown, armed, frame0;
static bool pending, stopped;
static int drift;
static unsigned flips, restores, writes, bad, tears, lines;
static uint64_t copied;
static struct { uint32_t ctl, hi, lo, size, pos, hot; } cur, cur_armed;
static uint32_t mm_index;
static uint32_t level;			/* what the light is dimmed to */
static uint64_t level_due;		/* when a new one is taken; 0: none */
static bool light_known;

static uint64_t
pixels(void)
{
	uint64_t hz = CLOCK + (uint64_t)((int64_t)CLOCK * drift / 1000000);
	uint64_t t = xdrm_test_now();

	return (t / 1000000000 * hz + t % 1000000000 * hz / 1000000000);
}

static uint32_t line(void) { return ((uint32_t)(pixels() / HT % VT)); }

/* Vblanks so far. */
static uint64_t
vblanks(void)
{

	return ((pixels() + (uint64_t)(VT - V_START) * HT) / (HT * VT));
}

static bool
in_vblank(void)
{

	return (line() >= V_START || line() < V_END);
}

static void
latch(void)
{

	if (pending) {
		flips += shown != armed;
		shown = armed;
		pending = false;
	}
	if ((regs[(0x69b8 + off) / 4] & 0x10000) == 0)
		cur = cur_armed;
}

/* Let the time that has passed have its effect. */
static void
catch_up(void)
{

	if (level_due != 0 && xdrm_test_now() >= level_due &&
	    (regs[0x65a8 / 4] & 1) == 0) {
		level = regs[0x659c / 4] & 0xffff;
		level_due = 0;
	}
	if (stopped)
		return;
	if (vblanks() != frame0) {
		frame0 = vblanks();
		latch();
	}
}

void
xsim_reset(unsigned c)
{
	uint32_t i;

	off = c < 2 ? c * 0xc00 : 0x9800 + (c - 2) * 0xc00;
	if (cpu == NULL) {
		cpu = mmap(NULL, VRAM, PROT_READ | PROT_WRITE,
		    MAP_ANON | MAP_PRIVATE, -1, 0);
		gpu = mmap(NULL, VRAM, PROT_READ | PROT_WRITE,
		    MAP_ANON | MAP_PRIVATE, -1, 0);
		if (cpu == MAP_FAILED || gpu == MAP_FAILED)
			abort();
	}
	memset(regs, 0, sizeof(regs));
	regs[0x5428 / 4] = 512;
	/* VRAM at 0x3_0000_0000: addresses that need their upper half. */
	regs[0x2024 / 4] = 0x031f0300;
	regs[(0x6e70 + off) / 4] = 0x00010001;
	regs[(0x6e00 + off) / 4] = HT - 1;
	regs[(0x6e04 + off) / 4] = 144u << 16 | 784;
	regs[(0x6e08 + off) / 4] = 96u << 16;
	regs[(0x6e0c + off) / 4] = 1;
	regs[(0x6e1c + off) / 4] = VT - 1;
	regs[(0x6e34 + off) / 4] = (uint32_t)V_END << 16 | V_START;
	regs[(0x6e38 + off) / 4] = 2u << 16;
	regs[(0x6e3c + off) / 4] = 1;
	regs[(0x6d74 + off) / 4] = (uint32_t)XSIM_W << 16 | XSIM_H;
	regs[(0x6800 + off) / 4] = 1;
	regs[(0x6804 + off) / 4] = 0x0010800a;
	regs[(0x681c + off) / 4] = 3;
	regs[(0x6810 + off) / 4] = FW_AT;
	regs[(0x6818 + off) / 4] = PITCH;
	regs[(0x6834 + off) / 4] = XSIM_W;
	regs[(0x6838 + off) / 4] = XSIM_H;
	regs[(0x6848 + off) / 4] = 1;		/* for the driver to put back */
	regs[(0x6ef8 + off) / 4] = 3;
	/* As read on the iMac12,1: 78 of 255, lit by the sequencer. */
	regs[0x63c / 4] = 0x00007604;
	regs[0x6588 / 4] = 0x00000011;
	regs[0x6590 / 4] = 0x00010f9f;
	regs[0x659c / 4] = 0x80001405;
	regs[0x65a4 / 4] = 0x000c040e;
	level = 0x1405;
	level_due = 0;
	light_known = true;
	regs[0x12000 / 4] = 1u << 24 | c;
	regs[0x12140 / 4] = 0x20001000;
	regs[0x12144 / 4] = 0x101;
	for (i = 0; i < PITCH * XSIM_H; i++)
		((uint32_t *)(void *)(cpu + FW_AT))[i] = XSIM_FIRMWARE;
	memcpy(gpu, cpu, WINDOW);
	/* Whatever was in the rest before. */
	for (i = 1; i < WINDOWS; i++) {
		memset(cpu + ((size_t)i << 25), 0x55, WINDOW);
		memset(gpu + ((size_t)i << 25), 0x55, WINDOW);
	}
	aperture = VRAM;
	shown = armed = 0x300000000ull + FW_AT;
	pending = stopped = false;
	drift = 0;
	flips = restores = writes = bad = tears = lines = 0;
	copied = 0;
	memset(&cur, 0, sizeof(cur));
	cur_armed = cur;
	frame0 = vblanks();
}

void
xsim_destroy(void)
{

	if (cpu != NULL) {
		munmap(cpu, VRAM);
		munmap(gpu, VRAM);
	}
	cpu = gpu = NULL;
}

static void
flush(void)
{
	uint64_t at = shown - 0x300000000ull;
	size_t i, w, base;

	for (w = 0; w < WINDOWS; w++) {
		base = w << 25;
		if (memcmp(gpu + base, cpu + base, WINDOW) == 0)
			continue;
		if (w != 0 && (at >> 25) == w && !stopped)
			tears++;
		for (i = 0; w != 0 && w < 3 && i < WINDOW; i += 4)
			if (memcmp(gpu + base + i, cpu + base + i, 4) != 0)
				copied += 4;
		memcpy(gpu + base, cpu + base, WINDOW);
	}
}

static uint32_t
sim_rd(void *arg, uint32_t reg)
{

	(void)arg;
	catch_up();
	if (reg == 0x6e90 + off)
		return ((uint32_t)(stopped ? 0 : pixels() % HT) << 16 |
		    (stopped ? 0 : line()));
	if (reg == 0x6e98 + off)
		return ((uint32_t)frame0 & 0xffffff);
	if (reg == 0x65a8)
		return (regs[reg / 4] | (level_due != 0 ? 0x100 : 0));
	if (reg == 0x6844 + off)
		return (regs[reg / 4] | (pending ? 4 : 0));
	return (regs[reg / 4]);
}

static void
sim_wr(void *arg, uint32_t reg, uint32_t val)
{

	(void)arg;
	catch_up();
	writes++;
	if (reg == 0) {
		mm_index = val;
		return;
	}
	if (reg == 4) {
		reg = mm_index;
		if (reg != 0x6998 + off)
			bad++;
	} else if (reg == 0x6998 + off)
		bad++;		/* only through the index, as Linux does */
	if (reg == 0x5480) {
		if (val != 1)
			bad++;
		flush();
		return;
	}
	switch (reg) {
	case 0x6588:		/* the switch, and nothing else */
		if (((val ^ regs[reg / 4]) & ~0x03000000u) != 0)
			bad++;
		if (xsim_light() == 0 && pending)
			bad++;	/* lit on the picture before */
		regs[reg / 4] = val;
		return;
	case 0x659c:		/* only the level, locked, none on its way */
		if (((val ^ regs[reg / 4]) & ~0xffffu) != 0 || level_due != 0 ||
		    (val & 0xffff) > 0x40e0 || (val & 0xffff) == 0 ||
		    (regs[0x65a8 / 4] & 1) != !(regs[0x63c / 4] & 0x10000))
			bad++;
		regs[reg / 4] = val;
		level_due = xdrm_test_now() + 5000000;
		return;
	case 0x65a8:
		if ((regs[0x63c / 4] & 0x10000) != 0)
			bad++;
		regs[reg / 4] = val & 1;
		return;
	}
	regs[reg / 4] = val;
	switch (reg - off) {
	case 0x6810:
		if ((val & 0xff) != 0)
			bad++;
		armed = (uint64_t)regs[(0x681c + off) / 4] << 32 | val;
		pending = true;
		break;
	case 0x681c: case 0x6848: case 0x6ef8: case 0x69b8:
		break;
	case 0x6998: cur_armed.ctl = val; break;
	case 0x69a4: cur_armed.hi = val; break;
	case 0x699c: cur_armed.lo = val; break;
	case 0x69a0: cur_armed.size = val; break;
	case 0x69a8: cur_armed.pos = val; break;
	case 0x69ac: cur_armed.hot = val; break;
	default:
		bad++;
	}
	if (in_vblank() && !stopped)
		latch();
}

static void
sim_delay(void *arg, unsigned us)
{

	(void)arg;
	xdrm_test_advance((uint64_t)us * 1000);
}

static void sim_console(void *arg) { (void)arg; restores++; }
static void sim_log(void *arg, const char *l) { (void)arg; (void)l; lines++; }

int
xsim_create(const char **why)
{
	struct xr_hw hw;
	struct xdrm_device *dev;
	int error;

	memset(&hw, 0, sizeof(hw));
	hw.rd = sim_rd;
	hw.wr = sim_wr;
	hw.delay_us = sim_delay;
	hw.vram = cpu;
	hw.vram_size = aperture;
	hw.light = light_known;
	hw.console_restore = sim_console;
	hw.log = sim_log;
	error = xr_create(&hw, &dev, why);
	xdrm_test_set_device(error == 0 ? dev : NULL);
	return (error);
}

static uint32_t
vram32(uint64_t addr)
{
	uint32_t v;

	addr -= 0x300000000ull;
	if (addr >= VRAM)
		return (0xbadbad);
	memcpy(&v, gpu + addr, 4);
	return (v);
}

uint32_t
xsim_pixel(uint32_t x, uint32_t y)
{
	uint32_t a, c, cx, cy, i, out = 0, p, s;

	catch_up();
	p = vram32(shown + ((uint64_t)y * regs[(0x6818 + off) / 4] + x) * 4) &
	    0xffffff;
	if ((cur.ctl & 1) == 0 || ((cur.ctl >> 8) & 3) != 2)
		return (p);
	cx = x - (cur.pos >> 16) + (cur.hot >> 16);
	cy = y - (cur.pos & 0xffff) + (cur.hot & 0xffff);
	if (x < cur.pos >> 16 || y < (cur.pos & 0xffff) ||
	    cx > cur.size >> 16 || cy > (cur.size & 0xffff))
		return (p);
	c = vram32(((uint64_t)cur.hi << 32 | cur.lo) + (cy * 64 + cx) * 4);
	a = c >> 24;
	for (i = 0; i < 24; i += 8) {
		s = ((c >> i) & 0xff) + ((p >> i) & 0xff) * (255 - a) / 255;
		out |= (s > 255 ? 255 : s) << i;
	}
	return (out);
}

uint64_t
xsim_last_vblank(void)
{
	uint64_t now = xdrm_test_now(), since = (pixels() +
	    (uint64_t)(VT - V_START) * HT) % (HT * VT);
	uint64_t hz = CLOCK + (uint64_t)((int64_t)CLOCK * drift / 1000000);

	return (now - since * 1000000000 / hz);
}

void xsim_set_light(bool known) { light_known = known; }

uint32_t
xsim_light(void)
{

	catch_up();
	return ((regs[0x6588 / 4] & 0x03000000) == 0x02000000 ? 0 : level);
}

uint32_t xsim_reg(uint32_t reg) { return (regs[reg / 4]); }
void xsim_set_reg(uint32_t reg, uint32_t val) { regs[reg / 4] = val; }
void xsim_set_aperture(uint64_t bytes) { aperture = bytes; }
void xsim_set_drift_ppm(int ppm) { drift = ppm; frame0 = vblanks(); }
void xsim_stop(bool on) { stopped = on; }
uint64_t xsim_surface(void) { catch_up(); return (shown); }
unsigned xsim_flips(void) { catch_up(); return (flips); }
unsigned xsim_console_restores(void) { return (restores); }
unsigned xsim_log_lines(void) { return (lines); }
unsigned xsim_writes(void) { return (writes); }
unsigned xsim_bad_writes(void) { return (bad); }
unsigned xsim_tears(void) { return (tears); }
uint64_t xsim_copied(void) { return (copied); }
