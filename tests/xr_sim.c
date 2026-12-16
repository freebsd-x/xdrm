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

/* Sleep */
struct xsim_panel xsim_panel;
static uint32_t before[0x20000 / 4];	/* as the firmware left them */
static uint8_t bios[8192], dpcd[0x700], edid[128];
static bool has_bios, memory_bad, slept;
static struct {
	bool card, display, init, clock, timing, source, encoder, power, link;
	bool trains, read, video, crtc, memory, shown;
	unsigned pattern, levels, edid_at;
} on;
static uint32_t asked_clock;
static uint64_t panel_since;
static char last_log[160];
static uint32_t lut[256], lut_n;

static uint64_t vblanks(void);
static void latch(void);
static void catch_up(void);

/* ── The video BIOS ──────────────────────────────────────────────────── */

#define TOLD	0x1f000u	/* where its programs put what they're given */
#define TOLD_GO	0x1f07cu

static void
w16(size_t at, unsigned v)
{

	bios[at] = (uint8_t)v;
	bios[at + 1] = (uint8_t)(v >> 8);
}

static void
make_bios(void)
{
	static const struct { uint8_t i, major, minor; } t[] = {
		{ 0, 1, 1 }, { 4, 1, 4 }, { 6, 2, 1 }, { 12, 1, 6 },
		{ 33, 1, 1 }, { 34, 1, 1 }, { 35, 1, 1 }, { 40, 1, 1 },
		{ 42, 1, 2 }, { 49, 2, 3 }, { 76, 1, 4 }, { 78, 1, 2 },
	};
	static const uint8_t objects[] = {
		64, 0, 1, 3, 2, 0, 40, 0, 0, 0, 0, 0, 0, 0, 16, 0,
		/* 16: two paths; the second is the panel's */
		2, 1, 0, 0, 8, 0, 10, 0, 0x13, 0x31, 0, 0x11, 0x20, 0x21,
		2, 0, 10, 0, 0x14, 0x31, 0, 0x11, 0x21, 0x21,
		/* 40: connectors; 52: the panel's records */
		1, 0, 0, 0, 0x14, 0x31, 0, 0, 52, 0, 0, 0,
		2, 4, 3, 0, 1, 4, 0x92, 0, 0xff, 0, 0, 0,
	};
	uint8_t *p;
	size_t at = 0x800;
	unsigned i, k;

	memset(bios, 0, sizeof(bios));
	w16(0, 0xaa55);
	w16(0x18, 0x100);
	memcpy(bios + 0x30, " 761295520", 10);
	w16(0x48, 0x200);
	memcpy(bios + 0x100, "PCIR", 4);
	w16(0x104, 0x1002);
	w16(0x106, 0x6740);
	memcpy(bios + 0x204, "ATOM", 4);
	w16(0x21e, 0x300);
	w16(0x220, 0x400);
	w16(0x300, 4 + 2 * 81);
	w16(0x400, 4 + 2 * 34);
	w16(0x404 + 2 * 4, 0x500);		/* firmware information 2.2 */
	w16(0x500, 108);
	bios[0x502] = bios[0x503] = 2;
	w16(0x508, 10000);
	w16(0x50c, 14900);
	w16(0x528, 54000);
	w16(0x404 + 2 * 22, 0x600);
	memcpy(bios + 0x600, objects, sizeof(objects));
	for (i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
		w16(0x304 + 2u * t[i].i, (unsigned)at);
		p = bios + at + 6;
		bios[at + 2] = t[i].major;
		bios[at + 3] = t[i].minor;
		for (k = 0; k < 6; k++) {	/* register = parameter */
			*p++ = 1; *p++ = 1;
			*p++ = (uint8_t)k; *p++ = 0x7c; *p++ = (uint8_t)k;
		}
		for (k = 0; t[i].i == 78 && k < 5; k++) { /* = scratch */
			*p++ = 1; *p++ = 3;
			*p++ = (uint8_t)(8 + k); *p++ = 0x7c;
			*p++ = (uint8_t)(1 + k);
		}
		*p++ = 1; *p++ = 5; *p++ = 0x1f; *p++ = 0x7c;
		*p++ = t[i].i; *p++ = 0; *p++ = 0; *p++ = 0;
		for (k = 0; t[i].i == 78 && k < 5; k++) { /* and back */
			*p++ = 4; *p++ = 0; *p++ = (uint8_t)(5 + k);
			*p++ = (uint8_t)(16 + k); *p++ = 0x7c;
		}
		if (t[i].i == 78) {
			*p++ = 2; *p++ = 0; *p++ = 1; *p++ = 1; *p++ = 0x7c;
		}
		*p++ = 91;
		w16(at, (unsigned)(p - bios - at));
		at = (size_t)(p - bios);
	}
}

static void
make_edid(void)
{
	/* 640x480 in 800x525 at 25.2 MHz: not quite what is measured. */
	static const uint8_t d[18] = {
		0xd8, 0x09, 0x80, 0xa0, 0x20, 0xe0, 45, 0x10,
	};
	unsigned i, sum = 0;

	memset(edid, 0, sizeof(edid));
	memset(edid + 1, 0xff, 6);
	edid[18] = 1;
	edid[19] = 4;
	memcpy(edid + 72, d, sizeof(d));	/* the second one */
	for (i = 0; i < 127; i++)
		sum += edid[i];
	edid[127] = (uint8_t)-sum;
}

/* ── The panel ───────────────────────────────────────────────────────── */

static void
panel_status(void)
{
	unsigned pat = dpcd[0x102] & 3, v = on.levels & 3, p = on.levels >> 3 & 3;
	bool sent = on.link && on.pattern == pat && pat != 0 &&
	    dpcd[0x103] == on.levels && dpcd[0x104] == on.levels &&
	    dpcd[0x10a] == xsim_panel.other_mode && dpcd[0x100] == 10 && dpcd[0x101] == 0x82;
	bool clock = sent && v >= xsim_panel.swing;
	bool symbols = clock && pat >= 2 && p >= xsim_panel.preemph &&
	    !xsim_panel.no_symbols;

	if (pat != 0) {
		dpcd[0x202] = symbols ? 0x77 : clock ? 0x11 : 0;
		dpcd[0x204] = symbols;
		dpcd[0x206] = (uint8_t)((xsim_panel.swing |
		    (pat >= 2 ? xsim_panel.preemph << 2 : 0)) * 0x11);
	}
	on.read = on.link && (pat == 0 ? dpcd[0x202] == 0x77 : symbols);
}

static void
aux_message(void)
{
	uint8_t *m = (uint8_t *)&regs[(TOLD + 0x20) / 4], a[16] = { 0 };
	uint32_t p0 = regs[TOLD / 4], p1 = regs[TOLD / 4 + 1];
	unsigned cmd = m[2] >> 4, addr, len, size = m[3] >> 4, n = 0, i;
	unsigned reply = 0;

	if (p0 != (4 | 20u << 16) || (p1 & 0xff) != 0x92 || p1 >> 24 != 2)
		bad++;
	addr = (m[2] & 0xfu) << 16 | (unsigned)m[1] << 8 | m[0];
	len = size > 3 ? (m[3] & 0xfu) + 1 : 0;
	if (!slept)		/* as the firmware set it */
		dpcd[0x10a] = xsim_panel.other_mode;
	if (!on.power || !on.card || xsim_panel.dead ||
	    xdrm_test_now() < panel_since + xsim_panel.deaf_ms * 1000000ull) {
		reply = 1;
	} else if (cmd == 9) {
		if (addr >= 0x200 && addr < 0x208)
			panel_status();
		for (n = len, i = 0; i < n && addr + i < sizeof(dpcd); i++)
			a[i] = dpcd[addr + i];
	} else if (cmd == 8) {
		if (size != 4 + len || addr + len > sizeof(dpcd))
			bad++;
		else
			memcpy(dpcd + addr, m + 4, len);
		if (addr == 0x102)
			panel_status();
	} else if (addr != 0x50 || xsim_panel.no_edid)
		reply = 0x40;				/* nobody there */
	else if ((cmd & 3) == 0) {
		if (len > 0)
			on.edid_at = m[4];
	} else
		for (n = len, i = 0; i < n; i++)
			a[i] = edid[on.edid_at++ & 127];
	memcpy(&regs[(TOLD + 0x40) / 4], a, sizeof(a));
	regs[TOLD / 4 + 1] = (p1 & 0xff0000ff) | reply << 8 | n << 16;
}

/* ── What the real programs would do ─────────────────────────────────── */

static void
must(bool ok)
{

	bad += !ok;
}

static void
transmitter(uint32_t p0, uint32_t p1)
{
	unsigned action = p0 >> 24;

	/* Coherent, link A, an even encoder, the display's PLL, the third. */
	must((p0 >> 16 & 0xff) == 0xa2 && (p1 & 0xff) == 2);
	if (action != 7 && action != 11)
		must((p0 & 0xffff) == 27000);
	switch (action) {
	case 0:
		must(!on.video && dpcd[0x600] == 2);
		on.link = on.read = false;
		break;
	case 1:
		must(on.power && on.encoder && on.init);
		on.link = true;
		break;
	case 2:
		regs[0x6588 / 4] = (regs[0x6588 / 4] & ~0x03000000u) |
		    0x02000000;
		break;
	case 3:
		must(on.power);
		regs[0x6588 / 4] |= 0x03000000;
		break;
	case 4:
		regs[0x6590 / 4] |= 0x00010000;	/* how, too */
		regs[0x65a4 / 4] = 0x000c040e;
		regs[0x659c / 4] = 0x80000000 |
		    ((regs[0x172c / 4] >> 8 & 0xff) + 1) * 0x40e0 / 256;
		level = regs[0x659c / 4] & 0xffff;
		break;
	case 7:
		must((p0 & 0xffff) == 0x14 && on.display);
		on.init = true;
		break;
	case 11:
		must(on.link && on.trains && (p0 & 0xff) == 0);
		on.levels = p0 >> 8 & 0xff;
		break;
	case 12:
		must(on.card);
		on.power = true;
		panel_since = xdrm_test_now();
		regs[0x6588 / 4] = (regs[0x6588 / 4] & ~0x02000000u) | 0x11;
		break;
	case 13:
		must(!on.link && (regs[0x6588 / 4] & 0x03000000) == 0x02000000);
		on.power = on.read = false;
		memset(dpcd + 0x100, 0, 0x600);
		regs[0x6588 / 4] = (regs[0x6588 / 4] & ~0x10u) | 1;
		break;
	default:
		must(false);
	}
}

static void
encoder(uint32_t p0, uint32_t p1)
{
	unsigned action = p0 >> 24;

	must((p0 & 0xffffff) == (27000 | 0x41u << 16));
	must(p1 >> 8 == (2 | 3u << 8 | 3u << 16));	/* lanes, 10 bits, pin */
	switch (action) {
	case 8:
		must(on.link);
		on.trains = true;
		break;
	case 9: case 10: case 0x13:
		must(on.trains);
		on.pattern = action == 9 ? 1 : action == 10 ? 2 : 3;
		break;
	case 11:
		on.trains = false;
		on.pattern = 0;
		break;
	case 12:
		on.video = false;
		break;
	case 13:
		must(on.link && !on.trains);
		on.video = true;
		break;
	case 15:
		must((p1 & 0xff) == 0 && on.source);
		on.encoder = true;
		regs[0x12000 / 4] = 1u << 24 | (off < 0x1800 ? off / 0xc00 :
		    (off - 0x9800) / 0xc00 + 2);
		regs[0x12140 / 4] = 0x20001000;
		regs[0x12144 / 4] = 0x101;
		regs[0x12304 / 4] = 2u << 24;
		regs[0x12308 / 4] = 1;
		break;
	case 16:
		must((p1 & 0xff) == xsim_panel.other_mode);
		break;
	default:
		must(false);
	}
}

static void
timing(const uint32_t *p)
{
	uint32_t ha = p[0] & 0xffff, hb = p[0] >> 16, va = p[1] & 0xffff,
	    vb = p[1] >> 16, hso = p[2] & 0xffff, hsw = p[2] >> 16,
	    vso = p[3] & 0xffff, vsw = p[3] >> 16;

	must(on.clock && p[4] == (2 | 4));
	regs[(0x6e00 + off) / 4] = ha + hb - 1;
	regs[(0x6e04 + off) / 4] = (hb - hso) << 16 | (hb - hso + ha);
	regs[(0x6e08 + off) / 4] = hsw << 16;
	regs[(0x6e0c + off) / 4] = (p[4] & 2) != 0;
	regs[(0x6e1c + off) / 4] = va + vb - 1;
	regs[(0x6e34 + off) / 4] = (vb - vso) << 16 | (vb - vso + va);
	regs[(0x6e38 + off) / 4] = vsw << 16;
	regs[(0x6e3c + off) / 4] = (p[4] & 4) != 0;
	on.timing = true;
}

static void
bios_program(uint32_t table)
{
	const uint32_t *p = &regs[TOLD / 4];
	unsigned c = off < 0x1800 ? off / 0xc00 : (off - 0x9800) / 0xc00 + 2;
	uint32_t bc = p[0] & 0xffff;

	if (table != 0 && table != 78)
		must(on.card);
	switch (table) {
	case 0:
		must(p[0] == 10000 && p[1] == 14900 &&
		    regs[0x172c / 4] == 0x4e00);
		on.card = true;
		on.display = on.init = on.clock = false;
		regs[0x5428 / 4] = 512;
		regs[0x2024 / 4] = 0x0f1f0f00;
		regs[0x6590 / 4] = 0x00000f9f;
		regs[0x63c / 4] = 0x00007604;
		break;
	case 4: encoder(p[0], p[1]); break;
	case 6: must(bc >> 8 == 0 || on.crtc); on.memory = bc >> 8; break;
	case 12:
		must((p[2] & 0xff) == 2 && p[1] == 0);
		if (p[2] >> 8 == 0) {
			must(p[0] == 54000);
			on.display = true;
			break;
		}
		must(on.display && p[2] == (2 | 0x2100) && p[0] >> 24 == c);
		asked_clock = p[0] & 0xffffff;
		on.clock = true;
		break;
	case 33: must(bc == c); break;
	case 34: must((bc & 0xff) == c); on.shown = bc >> 8 == 0; break;
	case 35:
		must((bc & 0xff) == c);
		if (bc >> 8 == 0) {
			slept = true;
			on.crtc = false;
			stopped = true;
			regs[(0x6e70 + off) / 4] = 0;
			break;
		}
		must(on.timing && on.source);
		on.crtc = true;
		stopped = false;
		regs[(0x6e70 + off) / 4] = 0x00010001;
		frame0 = vblanks();
		latch();
		break;
	case 40: must(p[0] == 0 && p[1] == 0 && p[2] == c); break;
	case 42: must(p[0] == (c | 12u << 8 | 1u << 16)); on.source = true; break;
	case 49: timing(p); break;
	case 76: transmitter(p[0], p[1]); break;
	case 78: aux_message(); break;
	default: must(false);
	}
}

void
xsim_power_loss(void)
{
	size_t w;

	memset(regs, 0, sizeof(regs));
	memset(&on, 0, sizeof(on));
	memset(dpcd + 0x100, 0, 0x600);
	memset(&cur, 0, sizeof(cur));
	cur_armed = cur;
	for (w = 0; w < WINDOWS; w++) {
		memset(cpu + (w << 25), 0xaa, WINDOW);
		memset(gpu + (w << 25), 0xaa, WINDOW);
	}
	stopped = slept = true;
	pending = false;
	shown = armed = 0x300000000ull;
	level = 0;
	level_due = 0;
}

bool
xsim_lit(void)
{

	catch_up();
	return (on.card && on.display && on.clock && on.timing && on.source &&
	    on.encoder && on.power && on.link && on.read && on.video &&
	    on.crtc && on.memory && on.shown && !on.trains);
}

unsigned
xsim_changed(void)
{
	unsigned i, n = 0;

	catch_up();
	for (i = 0; i < 0x1f000 / 4; i++) {
		if (i * 4 >= 0x69e0 + off && i * 4 <= 0x6a18 + off)
			continue;	/* the colour table, looked at apart */
		/* The cursor's, which are its driver's; the way to others. */
		if (i < 2 || (i * 4 >= 0x6998 + off && i * 4 <= 0x69b8 + off))
			continue;
		if (regs[i] != before[i]) {
			fprintf(stderr, "0x%05x: 0x%08x, was 0x%08x\n", i * 4,
			    regs[i], before[i]);
			n++;
		}
	}
	return (n);
}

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
	regs[0x12304 / 4] = 2u << 24;		/* 10 bits a colour */
	regs[0x12308 / 4] = 1;			/* two lanes */
	regs[0x172c / 4] = 0x4e00;
	regs[0x2034 / 4] = 0x00300000;		/* for the driver to keep */
	regs[0x2c04 / 4] = 0x03000000;
	regs[(0x68d4 + off) / 4] = 0x11;
	regs[(0x6840 + off) / 4] = 0x22;
	regs[(0x6b04 + off) / 4] = XSIM_H;
	regs[(0x6b0c + off) / 4] = 2;
	regs[(0x6814 + off) / 4] = FW_AT;
	regs[(0x6820 + off) / 4] = 3;
	memcpy(before, regs, sizeof(before));
	make_bios();
	make_edid();
	memset(&xsim_panel, 0, sizeof(xsim_panel));
	memset(dpcd, 0, sizeof(dpcd));
	dpcd[0] = 0x11;
	dpcd[1] = 10;
	dpcd[2] = 0x82;
	dpcd[0x100] = 10;
	dpcd[0x101] = 0x82;
	dpcd[0x108] = 1;
	dpcd[0x202] = 0x77;
	dpcd[0x204] = 1;
	memset(&on, 1, offsetof(__typeof__(on), pattern));
	on.trains = false;
	on.pattern = on.levels = 0;
	has_bios = true;
	panel_since = 0;
	memory_bad = slept = false;
	asked_clock = 0;
	last_log[0] = '\0';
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
		if (val != 1 || !on.card)
			bad++;
		if (memory_bad)
			cpu[0] ^= 1;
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
	case 0x659c:		/* on and a level, locked, none on its way */
		if ((val & ~0xffffu) != 0x80000000 || level_due != 0 ||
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
	if (reg >= TOLD) {
		regs[reg / 4] = val;
		if (reg == TOLD_GO)
			bios_program(val);
		return;
	}
	if (!on.card)		/* only what its programs want to know */
		must(reg >= 0x1724 && reg <= 0x1740);
	regs[reg / 4] = val;
	/* Waking, what the firmware had may be put back; and the colours. */
	if (slept && reg != 0x6810 + off && (val == before[reg / 4] ||
	    (reg >= 0x69e0 + off && reg <= 0x6a18 + off))) {
		if (reg == 0x69f0 + off)
			lut[lut_n++ & 255] = val;
		else if (reg == 0x69e4 + off)
			lut_n = val;
		if (reg < 0x6998 + off || reg > 0x69ac + off)
			return;
	}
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
static void sim_log(void *arg, const char *l) { (void)arg; snprintf(last_log, sizeof(last_log), "%s", l); lines++; }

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
	hw.bios = has_bios ? bios : NULL;
	hw.bios_size = sizeof(bios);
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
	return (!on.power || regs[0x65a4 / 4] == 0 ||
	    (regs[0x6588 / 4] & 0x03000000) == 0x02000000 ? 0 : level);
}

void xsim_set_bios(bool there) { has_bios = there; }
uint8_t *xsim_bios(size_t *size) { *size = sizeof(bios); return (bios); }
void xsim_bad_memory(bool yes) { memory_bad = yes; }
uint32_t xsim_clock(void) { return (asked_clock); }
const char *xsim_last_log(void) { return (last_log); }
uint32_t xsim_lut(unsigned i) { return (lut[i & 255]); }

void
xsim_break_program(unsigned table)
{

	bios[(bios[0x304 + 2 * table] | bios[0x305 + 2 * table] << 8) + 6] = 0;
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
