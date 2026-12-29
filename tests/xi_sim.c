/*
 * A simulated Gen9 display engine.
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The FreeBSD-X Project
 *
 * Register offsets are spelled out, not taken from xi_regs.h, so that a
 * wrong definition there fails the tests.
 */
#include "xdrm/xdrm.h"
#include "../drivers/intel/xi_drv.h"
#include "../os/user/xdrm_test.h"
#include "xi_sim.h"
#include "../drivers/intel/xi_pll.h"

#define HTOTAL 800
#define VTOTAL 525
#define KHZ 25200
#define PHASE 5000000ull	/* when its frame 0 began */
#define NPTES 0x40000u		/* 1 GB */
#define FW_SURF 0x40000u

static uint32_t regs[0x180000 / 4];
/* The firmware's memory latencies (pcode), us, levels 0-7; and whether it answers. */
static uint8_t latency[8];
static bool pcode_answers;
static unsigned pokes;
static bool psr_asked;		/* CURSURFLIVE writes: PSR exits */
static uint64_t ptes[NPTES];
/* The firmware's picture: one page of its colour behind all its entries. */
#define FW_PAGES ((SIM_W * 4 * SIM_H + 4095) / 4096)
static uint32_t fw_page[1024] __attribute__((aligned(4096)));

static uint64_t
fw_pte(void)
{

	return ((uint64_t)(uintptr_t)fw_page | 1);
}

struct plane {
	uint32_t ctl, stride, pos, size, offset, surf;
};
static struct plane shown, armed;
static struct { uint32_t cntl, pos, base; } cshown, carmed;
static uint32_t buf_shown;
static struct { uint32_t ctl, pos, size; } ps_shown, ps_armed;
static uint32_t src_shown;
/* The second screen's, pipe B. */
static struct {
	struct plane shown, armed;
	uint32_t buf, cbuf;		/* the display buffer, as shown */
	struct { uint32_t cntl, pos, base; } cshown, carmed;
	uint64_t since, frames;		/* when it was lit; frames handled */
	uint64_t pll_at;		/* DPLL 1 locked */
	bool dead_pll, ran_dry;
	unsigned lit;			/* times */
} two;
static uint64_t last_frame;	/* vblanks handled */
static uint64_t ggtt_size;
static bool hw_cursor;
static int drift_ppm;
static uint64_t unlit;		/* when the light went out */
static uint8_t dpcd[0x700];	/* (the panel's, below) */
static uint64_t power_at;
static unsigned waits;
static unsigned restores, writes, bad;
static const void *dmc_img;	/* the DMC's program file given, or NULL */
static size_t dmc_len;
static unsigned dc_asked;
/* The display core: power well 1 kept on by the DMC (as the firmware left
 * it), pcode told a clock change is coming, the voltage it was told last. */
static bool pw1_dmc, cd_prepared;
static uint64_t pg0_at;		/* when power gate 0's fuses are in */
static int cd_level;

static void edid_reset(void);

/* ── Sockets for monitors ──────────────────────────────────────────── */

static const void *ports_vbt;
static struct { const uint8_t *edid; size_t len; int mode; bool refused; } mon[3];
static struct {
	int at;			/* whose pin, or -1 */
	unsigned from, left;	/* the message */
	bool active, nak, waiting;
} bus;
static unsigned i2c_reads;

void sim_set_ports(const void *vbt) { ports_vbt = vbt; }
unsigned sim_i2c_reads(void) { return (i2c_reads); }

void
sim_plug(char ddi, const uint8_t *e, size_t len, int mode)
{
	unsigned i = (unsigned)(ddi - 'B');

	mon[i].edid = e;
	mon[i].len = len;
	mon[i].mode = mode;
	mon[i].refused = false;
	if (regs[0xc4030 / 4] & (0x10u << (i * 8)))	/* it is watched */
		regs[0xc4030 / 4] |= 2u << (i * 8);
}

static void
mon_reset(void)
{

	ports_vbt = NULL;
	memset(mon, 0, sizeof(mon));
	memset(&bus, 0, sizeof(bus));
	bus.at = -1;
	i2c_reads = 0;
	regs[0xc2020 / 4] = 0x1000;	/* (a gate that is not GMBUS's) */
}

static bool
mon_reg(uint32_t reg)
{

	return (reg == 0xc4000 || reg == 0xc4030 || reg == 0xc2020 ||
	    (reg >= 0xc5100 && reg <= 0xc5120));
}

static uint32_t
mon_rd(uint32_t reg)
{
	uint32_t v = 0;
	unsigned i;

	if (regs[0x45504 / 4] & 3)
		bad++;			/* the display may be asleep */
	switch (reg) {
	case 0xc4000:			/* live, where watched */
		for (i = 0; i < 3; i++)
			if (mon[i].edid != NULL &&
			    (regs[0xc4030 / 4] & (0x10u << (i * 8))))
				v |= 1u << (21 + i);
		return (v);
	case 0xc5108:
		if (bus.nak)
			return (1u << 10);
		if (bus.active && bus.at >= 0 && mon[bus.at].mode == SIM_MON_HANGS)
			return (1u << 9);
		return ((bus.active ? 1u << 9 : 0) | (bus.left > 0 ? 1u << 11 : 0) |
		    (bus.waiting ? 1u << 14 : 0));
	case 0xc510c:
		if (bus.left == 0)
			bad++;
		for (i = 0; i < 4 && bus.left > 0; i++, bus.left--, bus.from++)
			v |= (uint32_t)(bus.from < mon[bus.at].len ?
			    mon[bus.at].edid[bus.from] : 0xff) << (i * 8);
		bus.waiting = bus.left == 0;
		return (v);
	}
	return (regs[reg / 4]);
}

static void
mon_wr(uint32_t reg, uint32_t val)
{
	static const int pin_of[8] = { -1, -1, -1, -1, 1, 0, 2, -1 };

	if (regs[0x45504 / 4] & 3)
		bad++;
	switch (reg) {
	case 0xc4030:			/* events: write 1 to clear */
		regs[reg / 4] = (val & ~0x03030303u) |
		    (regs[reg / 4] & 0x03030303u & ~val);
		return;
	case 0xc2020:
		if (((val ^ regs[reg / 4]) & ~0x80000000u) != 0)
			bad++;		/* another's gate */
		break;
	case 0xc5100:
		if (bus.active)
			bad++;		/* in the middle of a message */
		if ((val & ~7u) != 0)
			bad++;		/* 100 kHz */
		bus.at = pin_of[val & 7];
		break;
	case 0xc5104:
		if (val & 0x80000000) {
			memset(&bus, 0, sizeof(bus));
			bus.at = -1;
			break;
		}
		if (val == 0)
			break;
		if (!(regs[0xc2020 / 4] & 0x80000000) || !(val & 0x40000000))
			bad++;
		if ((val >> 25 & 7) == 4) {		/* stop */
			if (!bus.waiting)
				bad++;
			bus.active = bus.waiting = false;
			break;
		}
		if ((val >> 25 & 7) != 3 || (val & 0xff) != 0xa1 || bus.active)
			bad++;
		i2c_reads++;
		bus.from = val >> 8 & 0xff;
		bus.left = val >> 16 & 0x1ff;
		if (bus.left == 0 || bus.left > 256)
			bad++;
		if (bus.at < 0 || mon[bus.at].edid == NULL ||
		    mon[bus.at].mode == SIM_MON_DEAF ||
		    (mon[bus.at].mode == SIM_MON_REFUSES_ONCE && !mon[bus.at].refused)) {
			if (bus.at >= 0)
				mon[bus.at].refused = true;
			bus.nak = true;
			bus.left = 0;
			break;
		}
		bus.active = true;
		break;
	case 0xc5110: case 0xc5120:
		if (val != 0)
			bad++;
		break;
	default:
		bad++;
	}
	regs[reg / 4] = val;
}

static uint64_t
line_ns(uint64_t lines)
{
	/* ps per line, times lines, with the panel's own idea of time */
	uint64_t ps = (uint64_t)HTOTAL * 1000000000ull / KHZ;

	ps = (uint64_t)((int64_t)ps + (int64_t)ps * drift_ppm / 1000000);
	return (lines * ps / 1000);
}

/* Vblanks begun so far; *start: when the last one did. */
static uint64_t
vblanks(uint64_t *start)
{
	uint64_t first = PHASE + line_ns(SIM_H), now = xdrm_test_now();
	uint64_t ps = (uint64_t)HTOTAL * 1000000000ull / KHZ, n;

	ps = (uint64_t)((int64_t)ps + (int64_t)ps * drift_ppm / 1000000);
	if (now < first) {
		*start = 0;
		return (0);
	}
	n = (now - first) * 1000 / (ps * VTOTAL);
	*start = first + n * ps * VTOTAL / 1000;
	return (n + 1);
}

static void
catch_up(void)
{
	uint64_t start, n = vblanks(&start);

	if (n != last_frame) {
		last_frame = n;
		shown = armed;
		cshown = carmed;
		buf_shown = regs[0x7027c / 4];
		ps_shown = ps_armed;
		src_shown = regs[0x6001c / 4];
	}
}

static void
latch_plane(struct plane *p)
{

	p->ctl = regs[0x70180 / 4];
	p->stride = regs[0x70188 / 4];
	p->pos = regs[0x7018c / 4];
	p->size = regs[0x70190 / 4];
	p->offset = regs[0x701a4 / 4];
	p->surf = regs[0x7019c / 4];
}

void
sim_reset(void)
{
	unsigned i;

	memset(regs, 0, sizeof(regs));
	memset(ptes, 0, sizeof(ptes));
	/* The firmware asks for misc IO and DDI A; power well 1 is the DMC's. */
	regs[0x45400 / 4] = 0xa;
	pw1_dmc = true;
	pg0_at = 0;
	cd_prepared = false;
	cd_level = -1;
	regs[0x46408 / 4] = 0x10;		/* PCH reset handshake */
	regs[0x46000 / 4] = 898;		/* 450 MHz */
	regs[0x46010 / 4] = 0x80000000;		/* DPLL0 on (8100) */
	regs[0x45008 / 4] = 0x80000000;		/* display buffer on */
	dmc_img = NULL;
	dmc_len = 0;
	dc_asked = 0;
	regs[0x6f400 / 4] = 0x80000000 | (2 << 24) | (2 << 20) | (1 << 1);
	regs[0x7f008 / 4] = 0xc0000000;
	regs[0x6f000 / 4] = ((HTOTAL - 1u) << 16) | (SIM_W - 1);
	regs[0x6f008 / 4] = (751u << 16) | 655;
	regs[0x6f00c / 4] = ((VTOTAL - 1u) << 16) | (SIM_H - 1);
	regs[0x6f014 / 4] = (491u << 16) | 489;
	regs[0x6f040 / 4] = KHZ;
	regs[0x6f044 / 4] = 270000;
	regs[0x6c05c / 4] = 1;
	regs[0x6c058 / 4] = 1 | (1 << 1);
	regs[0x6001c / 4] = ((SIM_W - 1u) << 16) | (SIM_H - 1);
	regs[0x70180 / 4] = 0x80000000 | (4u << 24);
	regs[0x70188 / 4] = SIM_W * 4 / 64;
	regs[0x70190 / 4] = ((SIM_H - 1u) << 16) | (SIM_W - 1);
	regs[0x7019c / 4] = FW_SURF;
	for (i = 0; i < 1024; i++)
		fw_page[i] = SIM_FIRMWARE;
	for (i = 0; i < FW_PAGES; i++)
		ptes[FW_SURF / 4096 + i] = fw_pte();
	regs[0x44404 / 4] = 0xffffffff;	/* all masked */
	regs[0x64000 / 4] = 0x80000012;	/* 4 lanes to be had, 2 used */
	regs[0x64040 / 4] = 0x80040300;
	regs[0xc7200 / 4] = 0x80000008;
	regs[0xc7204 / 4] = 7;
	regs[0xc7208 / 4] = 0x40000000 | 2000;
	regs[0xc720c / 4] = 0x01f40014;	/* light off 2 ms */
	regs[0xc8250 / 4] = 0x80000000;
	regs[0xc8254 / 4] = (uint32_t)SIM_LIGHT_MAX << 16 | SIM_LIGHT_MAX;
	unlit = 0;
	/* All of the display buffer to the plane; watermarks 0..7. */
	regs[0x7027c / 4] = 891u << 16;
	for (unsigned l = 0; l < 8; l++)
		regs[0x70240 / 4 + l] = 0x80000000 | (100 + l * 100);
	latch_plane(&armed);
	shown = armed;
	memset(&cshown, 0, sizeof(cshown));
	carmed = cshown;
	memset(&ps_armed, 0, sizeof(ps_armed));
	ps_shown = ps_armed;
	src_shown = regs[0x6001c / 4];
	drift_ppm = 0;
	buf_shown = regs[0x7027c / 4];
	{ uint64_t s; last_frame = vblanks(&s); }
	ggtt_size = (uint64_t)NPTES * 4096;
	hw_cursor = true;
	restores = writes = bad = 0;
	{
		static const uint8_t kbl[8] = { 2, 4, 9, 15, 25, 35, 50, 70 };
		memcpy(latency, kbl, sizeof(latency));
	}
	pcode_answers = true;
	pokes = 0;
	psr_asked = false;
	edid_reset();
	mon_reset();
	memset(&two, 0, sizeof(two));
}

/*
 * Suspend to RAM: the display and GPU lose their registers (all back to
 * zero), and whatever the planes showed. The GGTT's entries (in memory
 * kept refreshing) and the panel's EDID stay; so do the files and settings
 * given (DMC program, latencies), which are the firmware's.
 */
void
sim_power_loss(void)
{

	memset(regs, 0, sizeof(regs));
	pw1_dmc = false;
	pg0_at = xdrm_test_now() + 50000;	/* fuses load after power-up */
	cd_prepared = false;
	cd_level = -1;
	memset(&armed, 0, sizeof(armed));
	shown = armed;
	memset(&carmed, 0, sizeof(carmed));
	cshown = carmed;
	memset(&ps_armed, 0, sizeof(ps_armed));
	ps_shown = ps_armed;
	src_shown = 0;
	buf_shown = 0;
	{
		bool dead = two.dead_pll;
		unsigned lit = two.lit;

		memset(&two, 0, sizeof(two));
		two.dead_pll = dead;
		two.lit = lit;
	}
	/* The panel had no power either: its link settings, PSR and power
	 * state are gone, and it has been off for long enough. */
	memset(dpcd + 0x100, 0, sizeof(dpcd) - 0x100);
	power_at = xdrm_test_now();
	unlit = xdrm_test_now();
}

/* ...and the GGTT is not ours any more either: the firmware's picture's
 * entries gone too. */
void
sim_lose_ggtt(void)
{

	memset(ptes, 0, sizeof(ptes));
}

void
sim_reset_scaled(void)
{

	sim_reset();
	regs[0x6001c / 4] = ((SIM_W / 2 - 1u) << 16) | (SIM_H / 2 - 1);
	regs[0x70190 / 4] = ((SIM_H / 2 - 1u) << 16) | (SIM_W / 2 - 1);
	regs[0x70188 / 4] = SIM_W / 2 * 4 / 64;
	regs[0x68180 / 4] = ps_armed.ctl = 0x90800000;
	regs[0x68174 / 4] = ps_armed.size = (uint32_t)SIM_W << 16 | SIM_H;
	ps_shown = ps_armed;
	regs[0x7027c / 4] = buf_shown = 445u << 16;
	for (unsigned l = 0; l < 8; l++)
		regs[0x70240 / 4 + l] = l == 0 ? 0x80004004 : 0x4007;
	latch_plane(&armed);
	shown = armed;
	src_shown = regs[0x6001c / 4];
}

/* ── The panel, at the other end of the AUX channel ── */

static uint8_t edid[256], offset;
static bool panel_off;
static int aux_mode;
static unsigned aux_count, log_lines;
static uint64_t aux_done;
static char last_log[128];

/* power_at: when the panel's last power change is through */
static int link_mode;
static uint32_t power_status(void);
static uint8_t link_status(uint32_t reg);

static void
edid_sum(uint8_t *b)
{
	unsigned i;

	b[127] = 0;
	for (i = 0; i < 127; i++)
		b[127] -= b[i];
}

static void
edid_reset(void)
{
	static const uint8_t head[] = {
		0, 255, 255, 255, 255, 255, 255, 0, 0x06, 0xaf, 0x3d, 0x12,
		0, 0, 0, 0, 0, 1, 4, 0x95, 0x1f, 31, 17, /* 310x170 mm */
	};
	static const uint8_t dtd[] = { 1, 10, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
		0x35, 0xae, 0x10 };	/* 309x174 mm */
	static const uint8_t text[] = "\0\0\0\xfe\0B140HAN04.0\n ";

	memset(edid, 0, sizeof(edid));
	memcpy(edid, head, sizeof(head));
	memcpy(edid + 54, dtd, sizeof(dtd));
	memcpy(edid + 72, text, 18);
	edid[126] = 1;
	edid[128] = 2;
	edid_sum(edid);
	edid_sum(edid + 128);
	offset = 0;
	memset(dpcd, 0, sizeof(dpcd));
	memcpy(dpcd, "\x12\x0a\xc2", 3);
	memcpy(dpcd + 0x100, "\x0a\x82\0\x09\x09\0\0\x10\1\0\1", 11);
	dpcd[0x600] = 1;
	power_at = 0;
	panel_off = false;
	link_mode = SIM_LINK_OK;
	aux_mode = SIM_AUX_OK;
	aux_count = log_lines = 0;
	aux_done = 0;
	last_log[0] = 0;
}

/*
 * Its power, which takes time to change; and the link. The panel reads it at
 * swing 1, pre-emphasis 1 and no less, and only if both ends say the same.
 */

static uint32_t
power_status(void)
{
	uint64_t now = xdrm_test_now();

	if (regs[0xc7200 / 4] == 0 && now >= power_at &&
	    !(regs[0xc7204 / 4] & 1))
		return (0);
	if (regs[0xc7204 / 4] & 1)
		return (now < power_at ? 0x1000000a | 0x80000000 :
		    regs[0xc7200 / 4]);
	if (now < power_at)
		return (0xa0000002);
	return (now < power_at + 500000000 ? 0x08000000 : 0);
}

static void
panel_power(uint32_t val)
{
	uint32_t old = regs[0xc7204 / 4];

	if (val & 1 && !(old & 1)) {
		if (power_status() != 0)
			bad++;		/* too soon */
		power_at = xdrm_test_now() + 200000000;
		regs[0xc7200 / 4] = 0x80000008;
	} else if (!(val & 1) && old & 1) {
		/* The link off, the light too, the supply held. */
		if (regs[0x64000 / 4] & 0x80000000 || !(old & 8) || val & 15 ||
		    dpcd[0x600] != 2)
			bad++;
		power_at = xdrm_test_now() + 500000000;	/* (the ZenBook's) */
		memset(dpcd + 0x100, 0, sizeof(dpcd) - 0x100);
	}
}

static uint8_t
link_status(uint32_t reg)
{
	static const uint8_t pat[] = { 3, 0, 1, 4 };	/* the port's code */
	uint32_t buf = regs[0x64000 / 4], tp = regs[0x64040 / 4];
	unsigned p = dpcd[0x102] & 3, level = buf >> 24 & 15;
	bool good = buf & 0x80000000 && tp & 0x80000000 &&
	    dpcd[0x600] == 1 && dpcd[0x100] == 0x0a && dpcd[0x101] == 0x82 &&
	    dpcd[0x107] == 0x10 && dpcd[0x108] == 1 && dpcd[0x10a] == 1 &&
	    tp & 0x40000 && level == 5 && dpcd[0x103] == 0x09 &&
	    dpcd[0x104] == 0x09 &&
	    (tp >> 8 & 7) == pat[p] && link_mode != SIM_LINK_DEAD;

	if (link_mode == SIM_LINK_NO_SYMBOLS && reg != 0x206 && p > 1)
		return (good && reg == 0x202 ? 0x11 : 0);
	switch (reg) {
	case 0x202:
		return (!good ? 0 : p == 1 ? 0x11 : 0x77);
	case 0x204:
		return (good && p != 1);
	case 0x206:
		return (0x55);	/* swing 1, pre-emphasis 1, both */
	}
	return (0);
}

static bool
link_up(void)
{

	return (power_status() == 0x80000008 &&
	    regs[0x7f008 / 4] & 0x80000000 && regs[0x6f400 / 4] & 0x80000000 &&
	    regs[0x64000 / 4] & 0x80000000 &&
	    (regs[0x64040 / 4] & 0x80000700) == 0x80000300);
}

/* A message for the panel. Returns the length of its answer, 0 for none. */
static unsigned
aux_message(const uint8_t *m, unsigned len, uint8_t *r)
{
	uint32_t addr = (m[0] & 15u) << 16 | m[1] << 8 | m[2];
	unsigned n = len > 3 ? m[3] + 1u : 0, i;

	aux_count++;
	r[0] = 0;
	if (!(power_status() & 0x80000000))
		return (0);
	if (aux_mode == SIM_AUX_DEAD || (aux_mode == SIM_AUX_DEAF_EVERY_3RD &&
	    aux_count % 3 == 0))
		return (0);
	if (aux_mode == SIM_AUX_DEFERS) {
		r[0] = m[0] >> 4 & 8 ? 0x20 : 0x80;
		if (aux_count < 4 || aux_count % 4 == 0)
			return (1);
		r[0] = 0;
	}
	if (n > 16 || len < 3)
		bad++;
	switch (m[0] >> 4) {
	case 9:
		for (i = 0; i < n; i++)
			r[1 + i] = addr + i >= 0x202 && addr + i < 0x208 ?
			    link_status(addr + i) : addr + i < sizeof(dpcd) ?
			    dpcd[addr + i] : 0;
		return (n + 1);
	case 8:
		/* PSR's: whenever; with the source's PSR off to turn it off. */
		if ((addr == 0x170 || addr == 0x600) && n == 1 && len == 5) {
			if (addr == 0x170 && !(m[4] & 1) &&
			    regs[0x6f800 / 4] & 0x80000000)
				bad++;
			dpcd[addr] = m[4];
			return (1);
		}
		if (!panel_off || len != 4 + n ||
		    !((addr >= 0x100 && addr + n <= 0x116) ||
		    (addr == 0x600 && n == 1)))
			bad++;
		else
			memcpy(dpcd + addr, m + 4, n);
		return (1);
	case 4:
		if (addr != 0x50 || n != 1 || len != 5)
			bad++;
		if (aux_mode == SIM_AUX_NO_EDID) {
			r[0] = 0x40;
			return (1);
		}
		offset = m[4];
		return (1);
	case 1:
		if (n != 0)
			bad++;	/* only to end it */
		return (1);
	case 5:
		if (addr != 0x50)
			bad++;
		if (aux_mode == SIM_AUX_SHORT && n > 5)
			n = 5;
		for (i = 0; i < n; i++)
			r[1 + i] = edid[offset++];
		return (n + 1);
	}
	bad++;			/* nothing else is asked for, or written */
	return (0);
}

static void
aux_control(uint32_t val)
{
	uint32_t *ctl = &regs[0x64010 / 4], *data = ctl + 1;
	uint8_t m[20], r[20];
	unsigned i, len = val >> 20 & 31, n;

	if (val & 0x80000000 && regs[0x45504 / 4] & 3)
		bad++;		/* AUX A is not there in DC5 and DC6 */

	if (!(val & 0x80000000)) {
		*ctl &= ~(val & 0x52000000);
		return;
	}
	if (xdrm_test_now() < aux_done || len > 20 ||
	    (val & 0x0c0fffff) != 0x0c00023f) {
		bad++;
		return;
	}
	for (i = 0; i < len; i++)
		m[i] = (uint8_t)(data[i / 4] >> (24 - i % 4 * 8));
	memset(r, 0, sizeof(r));
	n = aux_message(m, len, r);
	for (i = 0; i < 5; i++)
		data[i] = (uint32_t)r[i * 4] << 24 | r[i * 4 + 1] << 16 |
		    r[i * 4 + 2] << 8 | r[i * 4 + 3];
	*ctl = n == 0 ? 0x10000000 : 0x40000000 | n << 20;
	aux_done = xdrm_test_now() + 300000;
}

static void
sim_log(void *arg, const char *line)
{

	(void)arg;
	log_lines++;
	snprintf(last_log, sizeof(last_log), "%s", line);
}

/* A well is on while anyone asks for it; power well 1 always. */
static uint32_t
well_states(void)
{
	uint32_t req = regs[0x45400 / 4] | regs[0x45404 / 4] |
	    regs[0x45408 / 4] | regs[0x4540c / 4];

	return ((req & 0xaaaaaaaau) >> 1 | (pw1_dmc ? 1u << 28 : 0));
}

static bool
pw1_on(void)
{

	return ((well_states() & (1u << 28)) != 0);
}

/* ── A second screen: pipe B on DDI B, C or D ────────────────────────── */

static uint32_t well_states(void);

static bool two_pw2(void) { return ((well_states() & (1u << 30)) != 0); }

static bool
two_reg(uint32_t reg)
{

	return ((reg >= 0x61000 && reg < 0x62000) ||
	    (reg >= 0x71000 && reg < 0x72000) ||
	    (reg >= 0x49110 && reg < 0x49150) || reg == 0x46014 ||
	    reg == 0x6c040 || reg == 0x6c044 || reg == 0x6c060 ||
	    reg == 0x64100 || reg == 0x64200 || reg == 0x64300 ||
	    (reg >= 0x64e60 && reg < 0x64f80) || reg == 0x46144 ||
	    reg == 0x6c00c || (reg >= 0x420c0 && reg <= 0x420c8) ||
	    reg == 0x45274 || (reg >= 0x44410 && reg <= 0x4441c));
}

static bool two_pipe(void) { return ((regs[0x71008 / 4] & 0x80000000) != 0); }

/* The port it is tied to (1 to 3), or 0. */
static unsigned
two_port(void)
{

	return (regs[0x61400 / 4] & 0x80000000 ?
	    regs[0x61400 / 4] >> 28 & 7 : 0);
}

static bool
two_pll(void)
{

	return ((regs[0x46014 / 4] & 0x80000000) && !two.dead_pll &&
	    xdrm_test_now() >= two.pll_at);
}

/* DPLL 1's clock comes to the transcoder through this port. */
static bool
two_clocked(unsigned port)
{

	return (port >= 1 && port <= 3 && two_pll() &&
	    (regs[0x6c05c / 4] >> (port * 3) & 7) == 3 &&
	    !(regs[0x6c05c / 4] & 1u << (15 + port)) &&
	    regs[0x46144 / 4] == (port + 1) << 29);
}

static uint64_t
two_hz(void)
{
	const struct xi_pll p = { regs[0x6c040 / 4], regs[0x6c044 / 4] };

	return (xi_pll_hz(&p));
}

/* One frame, ns. */
static uint64_t
two_frame(void)
{
	uint64_t h = (regs[0x61000 / 4] >> 16) + 1;
	uint64_t v = (regs[0x6100c / 4] >> 16) + 1, hz = two_hz();

	return (hz == 0 ? 1000000000 : h * v * 1000000000 / hz);
}

static bool
overlap(uint32_t a, uint32_t b)
{

	return (a >> 16 > (a & 0x1fff) && b >> 16 > (b & 0x1fff) &&
	    (a & 0x1fff) <= b >> 16 && (b & 0x1fff) <= a >> 16);
}

/* Nobody reads into another's part of the display buffer. */
static void
two_buffers(void)
{
	bool a = (shown.ctl & 0x80000000) != 0;

	if (two.shown.ctl & 0x80000000 && (two.buf >> 16 > 891 ||
	    overlap(two.buf, two.cbuf) || (a && overlap(two.buf, buf_shown)) ||
	    (cshown.cntl != 0 && overlap(two.buf, regs[0x7017c / 4]))))
		bad++;
	if (two.cshown.cntl != 0 && ((a && overlap(two.cbuf, buf_shown)) ||
	    (cshown.cntl != 0 && overlap(two.cbuf, regs[0x7017c / 4]))))
		bad++;
}

/* What was armed is shown from the next vblank on. */
static void
two_catch_up(void)
{
	uint64_t n;

	if (!two_pipe())
		return;
	n = (xdrm_test_now() - two.since) / two_frame();
	if (n == two.frames)
		return;
	two.frames = n;
	two.shown = two.armed;
	two.buf = regs[0x7127c / 4];
	two.cbuf = regs[0x7117c / 4];
	two.cshown.cntl = two.carmed.cntl;
	two.cshown.pos = two.carmed.pos;
	two.cshown.base = two.carmed.base;
	two_buffers();
}

static uint32_t
two_rd(uint32_t reg)
{
	unsigned port;

	if (reg == 0x6c060)
		return (1 | (two_pll() ? 1u << 8 : 0));
	if (reg == 0x64100 || reg == 0x64200 || reg == 0x64300)
		return (regs[reg / 4] | (regs[reg / 4] & 0x80000000 ? 0 : 0x80));
	if (((reg >= 0x61000 && reg < 0x62000) || reg >= 0x71000) && !two_pw2())
		return (0);		/* nobody there */
	port = two_port();
	if (reg == 0x71008)
		return (regs[reg / 4] | (two_pipe() ? 1u << 30 : 0));
	if (reg == 0x71000 || reg == 0x71040) {
		uint64_t t = xdrm_test_now() - two.since;
		uint32_t total = (regs[0x6100c / 4] >> 16) + 1;
		uint32_t seen = (regs[0x6100c / 4] & 0xffff) + 1;

		if (!two_pipe() || !two_clocked(port))
			return (0);
		if (reg == 0x71040)
			return ((uint32_t)(t / two_frame()));
		/* A frame begins with vblank; on HDMI it counts two behind. */
		return ((uint32_t)((t % two_frame() * total / two_frame() +
		    seen + total - 2) % total));
	}
	return (regs[reg / 4]);
}

static void
two_wr(uint32_t reg, uint32_t val)
{
	uint32_t was = regs[reg / 4];
	unsigned port = two_port();
	bool on = (val & ~was & 0x80000000) != 0;
	bool off = (was & ~val & 0x80000000) != 0;

	if (((reg >= 0x61000 && reg < 0x62000) || reg >= 0x71000 ||
	    (reg >= 0x49110 && reg < 0x49150)) && !two_pw2()) {
		bad++;
		return;
	}
	switch (reg) {
	case 0x46014:
		if (on)
			two.pll_at = xdrm_test_now() + 100000;
		if (off && two_pipe())
			bad++;
		break;
	case 0x6c040: case 0x6c044:
		if (regs[0x46014 / 4] & 0x80000000)
			bad++;
		break;
	case 0x46144:
		if (two_pipe() || (val != 0 && !two_pll()))
			bad++;
		break;
	case 0x61400:
		regs[reg / 4] = val;
		if ((on && !two_clocked(two_port())) || (off && two_pipe()))
			bad++;
		break;
	case 0x71008:
		val &= ~(1u << 30);
		if ((on && port == 0) || (off && (two.shown.ctl & 0x80000000 ||
		    two.cshown.cntl != 0)))
			bad++;		/* no transcoder; or planes still on */
		if (on) {
			two.since = xdrm_test_now();
			two.frames = 0;
			two.lit++;
		}
		break;
	case 0x64100: case 0x64200: case 0x64300: {
		unsigned p = (reg - 0x64000) / 0x100;

		val &= ~0x80u;
		if (on && (port != p || !two_pipe() ||
		    !(well_states() & 1u << (2 + 2 * p)) ||
		    regs[(0x64e48 + p * 0x60) / 4] == 0))
			bad++;
		if (off && (two_pipe() || port != 0))
			bad++;
		break;
	}
	case 0x7119c:
		regs[reg / 4] = val;
		if (val & 0x3ffff || (regs[0x71180 / 4] & 0x80000000 &&
		    !two_pipe()))
			bad++;
		two.armed.ctl = regs[0x71180 / 4];
		two.armed.stride = regs[0x71188 / 4];
		two.armed.pos = regs[0x7118c / 4];
		two.armed.size = regs[0x71190 / 4];
		two.armed.offset = regs[0x711a4 / 4];
		two.armed.surf = val;
		break;
	case 0x71084:
		two.carmed.cntl = regs[0x71080 / 4];
		two.carmed.pos = regs[0x71088 / 4];
		two.carmed.base = val;
		break;
	case 0x44418:			/* write 1 to clear */
		regs[reg / 4] &= ~val;
		return;
	case 0x44410: case 0x4441c: case 0x6c060:
		bad++;			/* no interrupts; read only */
		return;
	}
	if (reg >= 0x61000 && reg < 0x61030 && reg != 0x6101c && two_pipe())
		bad++;			/* timings of a lit pipe */
	regs[reg / 4] = val;
}

/* Power well 2 has changed: without it pipe B forgets everything. */
static void
two_power(void)
{

	if (two_pw2())
		return;
	if (two_pipe())
		bad++;
	memset(&regs[0x61000 / 4], 0, 0x1000);
	memset(&regs[0x71000 / 4], 0, 0x1000);
	memset(&regs[0x49110 / 4], 0, 0x40);
	memset(&two.shown, 0, sizeof(two.shown));
	two.armed = two.shown;
	memset(&two.cshown, 0, sizeof(two.cshown));
	memset(&two.carmed, 0, sizeof(two.carmed));
}

bool
sim_two_lit(void)
{
	unsigned p = two_port();

	return (two_pipe() && two_clocked(p) &&
	    regs[(0x64000 + p * 0x100) / 4] & 0x80000000);
}

unsigned sim_two_port(void) { return (sim_two_lit() ? two_port() : 0); }
unsigned sim_two_khz(void) { return ((unsigned)((two_hz() + 500) / 1000)); }
unsigned sim_two_times(void) { return (two.lit); }
void sim_two_dead_pll(bool dead) { two.dead_pll = dead; }

void
sim_two_underrun(void)
{

	if (!(regs[0x44414 / 4] & 0x80000000))
		regs[0x44418 / 4] |= 0x80000000;
}

static uint32_t
sim_rd(void *arg, uint32_t reg)
{
	uint64_t start, n;

	(void)arg;
	catch_up();
	two_catch_up();
	if (two_reg(reg))
		return (two_rd(reg));
	if (reg >= 0x800000 && reg < 0x800000 + NPTES * 8)	/* the GGTT */
		return ((uint32_t)(ptes[(reg - 0x800000) / 8] >>
		    (reg & 4 ? 32 : 0)));
	n = vblanks(&start);
	if (mon_reg(reg))
		return (mon_rd(reg));
	if (reg == 0x64010 && (aux_mode == SIM_AUX_STUCK ||
	    xdrm_test_now() < aux_done))
		return (0x80000000);
	if (reg == 0xc7200)
		return (power_status());
	if (reg >= 0x45400 && reg <= 0x4540c)
		return ((regs[reg / 4] & 0xaaaaaaaau) | well_states());
	if (reg == 0x42000)	/* fuses: downloaded, power gates 0, 1, 2 */
		return (0x80000000u |
		    (xdrm_test_now() >= pg0_at ? 1u << 27 : 0) | (pw1_on() ? 1u << 26 : 0) |
		    (well_states() & (1u << 30) ? 1u << 25 : 0));
	if (reg == 0x46010)	/* DPLL0 locks as soon as it is on */
		return ((regs[reg / 4] & ~0x40000000u) |
		    (regs[reg / 4] & 0x80000000) >> 1);
	if (reg == 0x45008)	/* the display buffer has power when asked */
		return ((regs[reg / 4] & ~0x40000000u) |
		    (regs[reg / 4] & 0x80000000) >> 1);
	if (reg == 0x7f008)
		return ((regs[reg / 4] & ~0x40000000u) |
		    (regs[reg / 4] & 0x80000000) >> 1);
	if (reg == 0x64000)
		return ((regs[reg / 4] & ~0x80u) |
		    (regs[reg / 4] & 0x80000000 ? 0 : 0x80));
	if (reg == 0x70040 || reg == 0x70000) {
		static uint32_t stopped;

		if (!(regs[0x7f008 / 4] & 0x80000000))
			return (reg == 0x70000 ? 0 : stopped);
		stopped = (uint32_t)n;
	}
	if (reg == 0x70040)
		return ((uint32_t)n);
	if (reg == 0x70000) {
		uint64_t line = n == 0 ? 0 :
		    ((xdrm_test_now() - start) * 1000000 /
		    line_ns(1000000) + SIM_H) % VTOTAL;

		return ((uint32_t)((line + VTOTAL - 1) % VTOTAL));
	}
	return (reg < sizeof(regs) ? regs[reg / 4] : 0xffffffffu);
}

static void
sim_wr(void *arg, uint32_t reg, uint32_t val)
{

	(void)arg;
	catch_up();
	two_catch_up();
	if (reg == 0x64010) {
		aux_control(val);
		return;
	}
	if (reg > 0x64010 && reg < 0x64028) {
		regs[reg / 4] = val;
		return;
	}
	if (mon_reg(reg)) {
		mon_wr(reg, val);
		return;
	}
	/* The firmware's mailbox: not the display's state. */
	if (reg == 0x138128 || reg == 0x13812c) {
		regs[reg / 4] = val;
		return;
	}
	if (reg == 0x138124) {
		if (regs[reg / 4] & 0x80000000)
			bad++;		/* while it is busy */
		regs[reg / 4] = val;
		if (!pcode_answers)
			return;		/* busy for good */
		if (val == (0x80000000u | 0x7)) {	/* display clock */
			if (regs[0x138128 / 4] == 3) {
				cd_prepared = true;
				regs[0x138128 / 4] = 1;	/* ready */
			} else if (regs[0x138128 / 4] <= 3) {
				if (!cd_prepared)
					bad++;	/* told after, not before */
				cd_level = (int)regs[0x138128 / 4];
				cd_prepared = false;
			} else {
				bad++;
			}
			regs[reg / 4] = 0;
		} else if (val == (0x80000000u | 0x6) && regs[0x138128 / 4] < 2) {
			unsigned s = regs[0x138128 / 4] * 4;

			regs[0x138128 / 4] = (uint32_t)latency[s] |
			    (uint32_t)latency[s + 1] << 8 |
			    (uint32_t)latency[s + 2] << 16 |
			    (uint32_t)latency[s + 3] << 24;
			regs[reg / 4] = 0;
		} else {
			regs[reg / 4] = 0x1;	/* not a command it knows */
		}
		return;
	}
	writes++;
	if (two_reg(reg)) {
		two_wr(reg, val);
		return;
	}
	switch (reg) {
	case 0x101008:		/* GTT flush */
		return;
	case 0x70180: case 0x70188: case 0x7018c: case 0x70190: case 0x701a4:
	case 0x70080: case 0x70088: case 0x700a0: case 0x7027c:
	case 0x70268: case 0x70168:
		regs[reg / 4] = val;
		return;
	case 0x6f860:
		regs[reg / 4] = val;
		return;
	case 0x6f800:
		/* On only once the panel has it on. */
		if (val & 0x80000000 && !(dpcd[0x170] & 1))
			bad++;
		regs[reg / 4] = val;
		return;
	case 0x700ac:
		pokes++;
		return;
	case 0x45400: case 0x45404:
		if ((val & 1u << 29) && !(sim_rd(NULL, 0x42000) & 1u << 27))
			bad++;		/* power well 1 before power gate 0 */
		regs[reg / 4] = val & 0xaaaaaaaau;
		if (!(well_states() & (1u << 2)) &&
		    regs[0x7f008 / 4] & 0x80000000)
			bad++;		/* DDI A's lanes lost their power */
		two_power();
		return;
	case 0x46408:
		regs[reg / 4] = val;
		return;
	case 0x46000: {		/* CDCLK_CTL */
		const uint32_t f = 3u << 26 | 0x7ff;

		if (!pw1_on())
			bad++;
		/* Its frequency changes only with pcode told, and only
		 * under the override while DPLL0 runs (WA 1183). */
		if ((val & f) != (regs[reg / 4] & f) &&
		    (!cd_prepared || (regs[0x46010 / 4] & 0x80000000 &&
		    !(regs[reg / 4] & val & 1u << 19))))
			bad++;
		regs[reg / 4] = val;
		return;
	}
	case 0x46010:		/* LCPLL1_CTL: DPLL0 */
		if (!pw1_on() || ((val ^ regs[reg / 4]) & 0x80000000 &&
		    !cd_prepared))
			bad++;
		regs[reg / 4] = val & ~0x40000000u;
		return;
	case 0x6c058:		/* DPLL_CTRL1: DPLL0's part not while it runs */
		if (!pw1_on() || ((val ^ regs[reg / 4]) & 0x3f &&
		    regs[0x46010 / 4] & 0x80000000))
			bad++;
		regs[reg / 4] = val;
		return;
	case 0x45008:		/* DBUF_CTL */
		if (!pw1_on() || !(regs[0x46010 / 4] & 0x80000000))
			bad++;		/* no power, or no clock */
		regs[reg / 4] = val & ~0x40000000u;
		return;
	case 0x45504:
		/* Deep sleep only with power well 2 off, a program, and PSR. */
		if (val & 3 && (well_states() & (1u << 30) ||
		    regs[0x80000 / 4] == 0 || !(regs[0x6f800 / 4] & 0x80000000)))
			bad++;
		regs[reg / 4] = val;
		return;
	case 0x45520: case 0x46430:
		regs[reg / 4] = val;
		return;
	case 0x7019c:
		regs[reg / 4] = val;
		if (val & 0x3ffff || (regs[0x70180 / 4] & 0x80000000 &&
		    !(regs[0x7f008 / 4] & 0x80000000)))
			bad++;		/* surfaces are 256 KB aligned */
		latch_plane(&armed);
		return;
	case 0x6001c: case 0x68180: case 0x68170:
		regs[reg / 4] = val;
		return;
	case 0x68174:
		regs[reg / 4] = val;
		ps_armed.ctl = regs[0x68180 / 4];
		ps_armed.pos = regs[0x68170 / 4];
		ps_armed.size = val;
		return;
	case 0x70084:
		regs[reg / 4] = val;
		carmed.cntl = regs[0x70080 / 4];
		carmed.pos = regs[0x70088 / 4];
		carmed.base = val;
		return;
	case 0xc7204:
		/* Only the light; and only with its PWM running. */
		if (panel_off)
			panel_power(val);
		if (((val ^ regs[reg / 4]) & ~(panel_off ? 0xfu : 4u)) ||
		    ((val & 4) && !(regs[0xc8250 / 4] & 0x80000000)))
			bad++;
		if (!(val & 4) && regs[reg / 4] & 4)
			unlit = xdrm_test_now();
		regs[reg / 4] = val;
		return;
	case 0xc8250:
		if ((val ^ regs[reg / 4]) & 0x7fffffff)
			bad++;
		/* On only once the panel has power (eDP's order). */
		if (val & 0x80000000 && !(regs[0xc8250 / 4] & 0x80000000) &&
		    power_status() != 0x80000008)
			bad++;
		/* Off only when the light has been, for as long as it needs. */
		if (!(val & 0x80000000) && ((regs[0xc7204 / 4] & 4) ||
		    xdrm_test_now() - unlit < 2000000))
			bad++;
		regs[reg / 4] = val;
		return;
	case 0xc8254:
		if (val >> 16 != SIM_LIGHT_MAX || (val & 0xffff) > SIM_LIGHT_MAX)
			bad++;
		/* The duty does not take while the PWM is off. */
		regs[reg / 4] = regs[0xc8250 / 4] & 0x80000000 ? val :
		    val & 0xffff0000;
		return;
	case 0x7f008:
		/* Off without planes; on once there is a link. */
		if (!panel_off || (val ^ regs[reg / 4]) & 0x3fffffff ||
		    (!(val & 0x80000000) && shown.ctl & 0x80000000) ||
		    (val & 0x80000000 && (!(regs[0x6f400 / 4] & 0x80000000) ||
		    (regs[0x64040 / 4] & 0x80000700) != 0x80000300)))
			bad++;
		regs[reg / 4] = val;
		return;
	case 0x6f400:
		if (!panel_off || regs[0x7f008 / 4] & 0x80000000)
			bad++;
		regs[reg / 4] = val;
		return;
	case 0x64000:
		if (!panel_off || regs[0x7f008 / 4] & 0x80000000 ||
		    (val & 0x00ffff7f) != 0x00000012)
			bad++;
		if (val & 0x80000000 && !(well_states() & (1u << 2)))
			bad++;		/* DDI A's lanes have no power */
		regs[reg / 4] = val & ~0x80u;
		return;
	case 0x64040:
		if (!panel_off || regs[0x7f008 / 4] & 0x80000000)
			bad++;
		regs[reg / 4] = val;
		return;
	/* As the firmware set them, after a power loss: the panel's power
	 * timing only while it is off, the port's levels and clock only while
	 * the port is, the transcoder's timings only while it is. */
	case 0xc7208: case 0xc720c: case 0xc7210:
		if (regs[0xc7204 / 4] & 1)
			bad++;
		regs[reg / 4] = val;
		return;
	case 0x6c05c:
		/* DDI A's part not while it is lit; the others' likewise. */
		if (regs[0x64000 / 4] & 0x80000000 &&
		    (val ^ regs[reg / 4]) & (7u | 1u << 15))
			bad++;
		for (unsigned p = 1; p < 4; p++)
			if (regs[(0x64000 + p * 0x100) / 4] & 0x80000000 &&
			    (val ^ regs[reg / 4]) & (7u << (3 * p) | 1u << (15 + p)))
				bad++;
		regs[reg / 4] = val;
		return;
	case 0x6f000: case 0x6f004: case 0x6f008: case 0x6f00c: case 0x6f010:
	case 0x6f014: case 0x6f028: case 0x6f030: case 0x6f034: case 0x6f040:
	case 0x6f044: case 0x6f410:
		if (regs[0x7f008 / 4] & 0x80000000)
			bad++;
		regs[reg / 4] = val;
		return;
	case 0x7017c:
		regs[reg / 4] = val;
		/* Not while the plane still reads into those blocks. */
		if ((val & 0x1fff) <= ((buf_shown >> 16) & 0x1fff))
			bad++;
		return;
	}
	if (reg >= 0x64e00 && reg < 0x64e50) {	/* port A's levels */
		if (regs[0x64000 / 4] & 0x80000000)
			bad++;
		regs[reg / 4] = val;
		return;
	}
	if (reg >= 0x80000 && reg < 0x90000) {	/* the DMC's */
		if (regs[0x45504 / 4] & 3)
			bad++;		/* not while it may be asleep */
		regs[reg / 4] = val;
		return;
	}
	if ((reg >= 0x70240 && reg < 0x70260) ||
	    (reg >= 0x70140 && reg < 0x70160) || reg == 0x44404) {
		regs[reg / 4] = val;
		return;
	}
	if (reg == 0x44408) {		/* write 1 to clear */
		regs[reg / 4] &= ~val;
		return;
	}
	bad++;
}

/* The plane ran out of data: in IIR if IMR lets it. */
void
sim_underrun(void)
{

	if (!(regs[0x44404 / 4] & 0x80000000))
		regs[0x44408 / 4] |= 0x80000000;
}

static void
sim_wr64(void *arg, uint32_t reg, uint64_t val)
{
	uint32_t pfn = (reg - 0x800000) / 8;

	(void)arg;
	catch_up();
	writes++;
	if (reg < 0x800000 || reg >= 0x1000000 || pfn >= NPTES ||
	    /* (only the console's picture is ever taken out) */
	    (!(val & 1) && (val != 0 || pfn < 0x2c0c0000 / 4096 ||
	    pfn >= (0x2c0c0000 + 0x03000000) / 4096)) || (pfn < 0x10000000 / 4096 &&
	    /* (the firmware's own back: as it wrote them) */
	    !(pfn >= FW_SURF / 4096 && pfn < FW_SURF / 4096 + FW_PAGES &&
	    val == fw_pte()))) {
		bad++;
		return;
	}
	ptes[pfn] = val;
}

static void
sim_delay(void *arg, unsigned us)
{

	(void)arg;
	waits++;
	xdrm_test_advance((uint64_t)us * 1000);
}

static void
sim_console(void *arg)
{

	(void)arg;
	restores++;
}

int
sim_create(const char **why)
{
	struct xi_hw hw;
	struct xdrm_device *dev;
	int error;

	memset(&hw, 0, sizeof(hw));
	hw.rd = sim_rd;
	hw.wr = sim_wr;
	hw.wr64 = sim_wr64;
	hw.delay_us = sim_delay;
	hw.ggtt_size = ggtt_size;
	hw.console_restore = sim_console;
	hw.hw_cursor = hw_cursor;
	hw.log = sim_log;
	hw.pch_pwm = true;
	hw.panel_off = panel_off;
	hw.psr = psr_asked;
	hw.dc = dc_asked;
	hw.dmc = dmc_img;
	hw.dmc_len = dmc_len;
	hw.ports = ports_vbt;
	error = xi_create(&hw, &dev, why);
	xdrm_test_set_device(error == 0 ? dev : NULL);
	return (error);
}

static uint32_t
fetch(uint32_t addr)
{
	uint64_t pte;

	if (addr / 4096 >= NPTES)
		return (SIM_UNMAPPED);
	pte = ptes[addr / 4096];
	if (!(pte & 1))
		return (SIM_UNMAPPED);
	return (*(uint32_t *)(uintptr_t)((pte & ~0xfffull) + (addr & 0xfff)));
}

/*
 * Where in the surface a pixel is (4 bytes each). PLANE_CTL 12:10 says
 * how it is laid out; tiles are 4 KB, one after another along a row of
 * tiles, rows of tiles one after another (gen9, no bit-6 swizzling):
 * X: 512 bytes by 8 rows, row after row. Y: 128 bytes by 32 rows, in
 * columns 16 bytes wide, each 32 rows deep, column after column.
 */
static uint32_t
surface_offset(const struct plane *p, uint32_t x, uint32_t y)
{
	uint32_t bx = x * 4;

	switch (p->ctl >> 10 & 7) {
	case 1:
		return ((y / 8 * p->stride + bx / 512) * 4096 +
		    y % 8 * 512 + bx % 512);
	case 4:
		return ((y / 32 * p->stride + bx / 128) * 4096 +
		    bx % 128 / 16 * 512 + y % 32 * 16 + bx % 16);
	case 0:
		return (y * p->stride * 64 + bx);
	default:
		bad++;		/* not a layout this plane shows */
		return (0);
	}
}

uint32_t
sim_pixel(uint32_t x, uint32_t y)
{
	static const int modes[] = { [0x27] = 64, [0x22] = 128, [0x23] = 256 };
	uint32_t c, cur, a, i;
	int cx, cy, n;

	catch_up();
	if (ps_shown.ctl & 0x80000000) {
		uint32_t px = ps_shown.pos >> 16, py = ps_shown.pos & 0xffff;
		uint32_t w = ps_shown.size >> 16, h = ps_shown.size & 0xffff;

		if (x < px || y < py || x >= px + w || y >= py + h)
			return (0);
		x = (x - px) * ((src_shown >> 16) + 1) / w;
		y = (y - py) * ((src_shown & 0xffff) + 1) / h;
	} else if (x > src_shown >> 16 || y > (src_shown & 0xffff))
		return (0);
	if (!(shown.ctl & 0x80000000))
		return (0);
	if (x < (shown.pos & 0xffff) || y < shown.pos >> 16 ||
	    x > (shown.size & 0xffff) || y > shown.size >> 16)
		return (0);
	if (shown.surf == FW_SURF)
		c = fetch(FW_SURF + y * SIM_W * 4 + x * 4) & 0xffffff;
	else
		c = fetch(shown.surf + surface_offset(&shown,
		    x + (shown.offset & 0xffff), y + (shown.offset >> 16))) &
		    0xffffff;
	if (shown.ctl & (1u << 20))
		c = (c & 0xff00) | (c >> 16 & 0xff) | (c & 0xff) << 16;
	n = cshown.cntl < 0x28 ? modes[cshown.cntl] : 0;
	if (n == 0)
		return (c);
	cx = cshown.pos & 0x7fff;
	cy = cshown.pos >> 16 & 0x7fff;
	if (cshown.pos & 0x8000)
		cx = -cx;
	if (cshown.pos & 0x80000000)
		cy = -cy;
	if ((int)x < cx || (int)y < cy || (int)x >= cx + n || (int)y >= cy + n)
		return (c);
	/* No display buffer, no picture. */
	if ((regs[0x7017c / 4] >> 16) <= (regs[0x7017c / 4] & 0x1fff) ||
	    !(regs[0x70140 / 4] & 0x80000000))
		return (SIM_UNMAPPED);
	cur = fetch(cshown.base + ((int)y - cy) * n * 4 + ((int)x - cx) * 4);
	a = cur >> 24;
	for (i = 0; i < 24; i += 8) {	/* premultiplied */
		uint32_t v = (cur >> i & 0xff) + (c >> i & 0xff) * (255 - a) / 255;

		c = (c & ~(0xffu << i)) | v << i;
	}
	return (c);
}

unsigned
sim_light(void)
{

	if (!link_up() || !(regs[0xc7204 / 4] & 4) || !(regs[0xc8250 / 4] & 0x80000000))
		return (0);
	return (regs[0xc8254 / 4] & 0xffff);
}

void sim_set_panel_off(bool on) { panel_off = on; }
bool sim_panel_has_power(void) { return (power_status() != 0 && power_status() != 0x08000000); }
void sim_set_link(int mode) { link_mode = mode; }
void sim_set_aux(int mode) { aux_mode = mode; }
uint8_t *sim_edid(void) { return (edid); }
const char *sim_log_line(void) { return (last_log); }

uint32_t sim_surface(void) { catch_up(); return (shown.surf); }
uint32_t sim_reg(uint32_t reg) { return (regs[reg / 4]); }
uint64_t sim_pte(uint32_t addr) { return (ptes[addr / 4096]); }
void sim_set_reg(uint32_t reg, uint32_t val) { regs[reg / 4] = val; }
void sim_set_ggtt_size(uint64_t bytes) { ggtt_size = bytes; }
void sim_set_hw_cursor(bool on) { hw_cursor = on; }
void sim_set_latency(const uint8_t us[8]) { memcpy(latency, us, sizeof(latency)); }
void
sim_set_pcode(bool answers)
{

	pcode_answers = answers;
	if (answers && regs[0x138124 / 4] & 0x80000000)
		regs[0x138124 / 4] = 0x1;	/* the one it sat on: failed */
}
void sim_set_psr(uint8_t version, uint8_t caps) { dpcd[0x070] = version; dpcd[0x071] = caps; }
uint8_t sim_dpcd(uint32_t addr) { return (addr < sizeof(dpcd) ? dpcd[addr] : 0); }

unsigned
sim_crash(void)
{
	struct xdrm_device *dev = xdrm_test_device();
	unsigned before = waits;

	xdrm_lock_lock(dev->lock);
	xi_console_crash(dev);
	xi_console_crash(dev);		/* (vt asks more than once) */
	xdrm_lock_unlock(dev->lock);	/* only for the test to end */
	return (waits - before);
}

unsigned sim_pokes(void) { return (pokes); }
void sim_ask_psr(bool on) { psr_asked = on; }
bool sim_pw2_on(void) { return ((well_states() & (1u << 30)) != 0); }
void sim_set_dmc(const void *img, size_t len, unsigned dc) { dmc_img = img; dmc_len = len; dc_asked = dc; }
void sim_set_drift_ppm(int ppm) { drift_ppm = ppm; uint64_t s; last_frame = vblanks(&s); }
unsigned sim_console_restores(void) { return (restores); }
unsigned sim_writes(void) { return (writes); }
unsigned sim_bad_writes(void) { return (bad); }

uint64_t
sim_last_vblank(void)
{
	uint64_t start;

	(void)vblanks(&start);
	return (start);
}

bool sim_core_on(void) { return (pw1_on() && (sim_rd(NULL, 0x46010) & 1u << 30) &&
    (sim_rd(NULL, 0x45008) & 1u << 30)); }
int sim_cdclk_level(void) { return (cd_level); }

/* A pixel of the monitor's; what is behind it if it is dark is 0. */
uint32_t
sim_two_pixel(uint32_t x, uint32_t y)
{
	static const int modes[] = { [0x27] = 64, [0x22] = 128, [0x23] = 256 };
	uint32_t c, size = regs[0x6101c / 4], cntl;
	int cx, cy, n;

	two_catch_up();
	if (!sim_two_lit() || !(two.shown.ctl & 0x80000000) ||
	    x > size >> 16 || y > (size & 0xffff) ||
	    x > (two.shown.size & 0xffff) || y > two.shown.size >> 16)
		return (0);
	if (!(regs[0x71240 / 4] & 0x80000000) || two.buf >> 16 == 0)
		return (SIM_UNMAPPED);	/* no watermark, no buffer */
	c = fetch(two.shown.surf + surface_offset(&two.shown,
	    x + (two.shown.offset & 0xffff), y + (two.shown.offset >> 16))) &
	    0xffffff;
	if (two.shown.ctl & (1u << 20))
		c = (c & 0xff00) | (c >> 16 & 0xff) | (c & 0xff) << 16;
	cntl = two.cshown.cntl & 0x3f;
	n = cntl < 0x28 ? modes[cntl] : 0;
	cx = two.cshown.pos & 0x7fff;
	cy = two.cshown.pos >> 16 & 0x7fff;
	if (two.cshown.pos & 0x8000)
		cx = -cx;
	if (two.cshown.pos & 0x80000000)
		cy = -cy;
	if (n > 0 && (int)x >= cx && (int)y >= cy && (int)x < cx + n &&
	    (int)y < cy + n)
		c = fetch(two.cshown.base + ((int)y - cy) * n * 4 +
		    ((int)x - cx) * 4) & 0xffffff;
	return (c);
}

/* Its colours are squeezed to a television's 16 to 235. */
bool
sim_two_squeezed(void)
{

	return ((two.shown.ctl & 1u << 23) && regs[0x49110 / 4] == 0xdb0u << 16 &&
	    regs[0x49118 / 4] == 0xdb0 && regs[0x49124 / 4] == 0xdb0u << 16 &&
	    regs[0x49140 / 4] == 0x100 && regs[0x49144 / 4] == 0x100 &&
	    regs[0x49148 / 4] == 0x100);
}
