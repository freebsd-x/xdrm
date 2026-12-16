/*
 * xdrm_radeon — the card and its panel off before sleep, and up again after.
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The FreeBSD-X Project
 */
#include "xr_wake.h"

/* Command tables, and the versions whose parameters these are. */
#define CARD_INIT	0	/* ASIC_Init 1.1 */
#define ENCODER		4	/* DIGxEncoderControl 1.4 */
#define CRTC_MEMORY	6	/* EnableCRTCMemReq 2.1 */
#define PIXEL_CLOCK	12	/* SetPixelClock 1.6 */
#define SCALER		33	/* EnableScaler 1.1 */
#define BLANK		34	/* BlankCRTC 1.1 */
#define CRTC		35	/* EnableCRTC 1.1 */
#define OVERSCAN	40	/* SetCRTC_OverScan 1.1 */
#define CRTC_SOURCE	42	/* SelectCRTC_Source 1.2 */
#define TIMING		49	/* SetCRTC_UsingDTDTiming 2.3 */
#define TRANSMITTER	76	/* DIG1TransmitterControl 1.4 */
#define AUX		78	/* ProcessAuxChannelTransaction 1.2 */

static const struct { uint8_t table, major, minor; } wanted[] = {
	{ CARD_INIT, 1, 1 }, { ENCODER, 1, 4 }, { CRTC_MEMORY, 2, 1 },
	{ PIXEL_CLOCK, 1, 6 }, { SCALER, 1, 1 }, { BLANK, 1, 1 },
	{ CRTC, 1, 1 }, { OVERSCAN, 1, 1 }, { CRTC_SOURCE, 1, 2 },
	{ TIMING, 2, 3 }, { TRANSMITTER, 1, 4 }, { AUX, 1, 2 },
};

/* What to do with the encoder */
#define E_TRAIN_START	0x08
#define E_PATTERN1	0x09
#define E_PATTERN2	0x0a
#define E_TRAINED	0x0b
#define E_VIDEO_OFF	0x0c
#define E_VIDEO_ON	0x0d
#define E_SETUP		0x0f
#define E_PANEL_MODE	0x10
#define E_PATTERN3	0x13
/* and the transmitter */
#define T_OFF		0
#define T_ON		1
#define T_LIGHT_OFF	2
#define T_LIGHT_ON	3
#define T_LIGHT_LEVEL	4
#define T_INIT		7
#define T_LEVELS	11
#define T_PANEL_ON	12
#define T_PANEL_OFF	13

#define PLL_DISPLAY	2	/* its clock feeds DisplayPort links, too */
#define MODE_DP		0
#define MODE_LVDS	1	/* Linux says so for any built-in panel's CRTC */
#define EDP_CONNECTOR	0x14

/* ── Registers kept ──────────────────────────────────────────────────── */

/* The video BIOS's notes to itself: wanted before its programs run. */
static const uint32_t notes[] = {
	0x1724, 0x1728, 0x172c, 0x1730, 0x1734, 0x1738, 0x173c, 0x1740,
};
/* Where the card finds its memory; set with the display not reading. */
static const uint32_t memory[] = {
	XR_MC_VM_FB_LOCATION, 0x2028, 0x202c, 0x2030,	/* AGP: none */
	0x2034, 0x2038, 0x203c,				/* system aperture */
	0x2c04, 0x2c08, 0x2c0c,				/* what the CPU sees */
	0x0300, 0x0328, 0x0330, 0x0338, 0x03e0, 0x03e4, 0x03e8, 0x03ec, /* VGA */
};
/* The picture's, for CRTC 0. The address last: it makes the rest count. */
static const uint32_t picture[] = {
	0x6b0c, 0x6b18, 0x6b1c,		/* line buffer, priorities */
	0x68d4, 0x68b4, 0x68c4, 0x6840, 0x6960, 0x6964, 0x6a80, 0x68f0,	/* colours */
	0x6940,
	0x6808, 0x6824, 0x6828, 0x682c, 0x6830, 0x6834, 0x6838, 0x6818,
	0x6804, 0x680c, 0x6b04, 0x6d70, 0x6d74, 0x6800, 0x6820, 0x6814,
	0x681c, 0x6810,
};

#define COUNT(a)	(sizeof(a) / sizeof((a)[0]))

static uint32_t
rd(const struct xr_wake *w, uint32_t reg)
{

	return (w->hw->rd(w->hw->arg, reg));
}

static void
wr(const struct xr_wake *w, uint32_t reg, uint32_t val)
{

	w->hw->wr(w->hw->arg, reg, val);
}

static void
wait_us(void *arg, unsigned us)
{
	const struct xr_wake *w = arg;

	w->hw->delay_us(w->hw->arg, us);
}

static void
say(void *arg, const char *line)
{
	const struct xr_wake *w = arg;

	if (w->hw->log != NULL)
		w->hw->log(w->hw->arg, line);
}

/* ── The video BIOS's programs ───────────────────────────────────────── */

struct params {
	uint32_t word[8];
	unsigned n;		/* bytes */
};

static void
add(struct params *p, uint32_t v, unsigned bytes)
{

	for (; bytes > 0; bytes--, v >>= 8, p->n++)
		p->word[p->n / 4] |= (v & 0xff) << (p->n % 4 * 8);
}

static bool
run(struct xr_wake *w, unsigned table, struct params *p, const char *what)
{

	if (xr_exec(&w->x, table, p->word, COUNT(p->word)))
		return (true);
	snprintf(w->said, sizeof(w->said), "video BIOS, %s: %s at 0x%x", what,
	    w->x.why, w->x.where);
	say(w, w->said);
	return (false);
}

/* With a byte or two and no more. */
static bool
simple(struct xr_wake *w, unsigned table, unsigned a, unsigned b,
    const char *what)
{
	struct params p = { .n = 0 };

	add(&p, a, 1);
	add(&p, b, 1);
	return (run(w, table, &p, what));
}

/* 10 kHz */
static uint32_t
link_clock(const struct xr_wake *w)
{

	return (w->dp.bw * 2700u);
}

static bool
transmitter(struct xr_wake *w, unsigned action, uint32_t value,
    const char *what)
{
	struct params p = { .n = 0 };
	unsigned be = (unsigned)w->fw->be;

	add(&p, value, 2);
	/* Coherent; link A or B; which encoder of two; which of the three. */
	add(&p, 2 | (be & 1) << 2 | ((unsigned)w->fw->fe & 1) << 3 |
	    PLL_DISPLAY << 4 | (be / 2) << 6, 1);
	add(&p, action, 1);
	add(&p, w->fw->lanes, 1);
	return (run(w, TRANSMITTER, &p, what));
}

static bool
encoder(struct xr_wake *w, unsigned action, unsigned mode, const char *what)
{
	struct params p = { .n = 0 };
	unsigned rate = w->dp.bw == 20 ? 2 : w->dp.bw == 10 ? 1 : 0;

	add(&p, link_clock(w), 2);
	add(&p, rate | (unsigned)w->fw->fe << 4, 1);
	add(&p, action, 1);
	add(&p, mode, 1);
	add(&p, w->fw->lanes, 1);
	add(&p, w->fw->bpc / 2 - 2, 1);		/* 6: 1, 8: 2, 10: 3, 12: 4 */
	add(&p, w->hpd + 1u, 1);
	return (run(w, ENCODER, &p, what));
}

/* ── Talking to the panel ────────────────────────────────────────────── */

/* One message, through the video BIOS: its order of the header's bytes. */
static unsigned
exchange(void *arg, const uint8_t *msg, unsigned len, uint8_t *answer)
{
	struct xr_wake *w = arg;
	struct params p = { .n = 0 };
	struct params m = { .n = 0 };
	unsigned i, n, reply;
	bool reads = (msg[0] >> 4 & 1) != 0;

	if (len > 4 + 11)
		return (0);	/* its length has four bits */
	add(&m, msg[2], 1);
	add(&m, msg[1], 1);
	add(&m, msg[0], 1);
	add(&m, (len > 3 ? msg[3] : 0) | (len > 3 ? len : 3) << 4, 1);
	for (i = 4; i < len; i++)
		add(&m, msg[i], 1);
	memset(w->scratch, 0, 12 * sizeof(w->scratch[0]));
	memcpy(w->scratch + 1, m.word, 5 * sizeof(m.word[0]));
	add(&p, 4, 2);			/* the message, the answer: bytes in */
	add(&p, 20, 2);
	add(&p, w->aux, 1);
	add(&p, 0, 2);
	add(&p, w->hpd, 1);
	if (!xr_exec(&w->x, AUX, p.word, COUNT(p.word)))
		return (0);
	reply = p.word[1] >> 8 & 0xff;
	n = p.word[1] >> 16 & 0xff;
	if (reply >= 1 && reply <= 3)
		return (0);		/* none, garbled, an error */
	answer[0] = (uint8_t)reply;
	if (!reads)
		return (1);
	if (n > XDRM_DP_MSG_MAX - 4)
		n = XDRM_DP_MSG_MAX - 4;
	for (i = 0; i < n; i++)
		answer[1 + i] = (uint8_t)(w->scratch[5 + i / 4] >> (i % 4 * 8));
	return (1 + n);
}

static void
aux_on(struct xr_wake *w, struct xdrm_dp_aux *a)
{

	xdrm_dp_aux_init(a, exchange, wait_us, w);
}

/* The panel's own word on its clock, for the mode it is in. */
static void
ask_clock(struct xr_wake *w, struct xdrm_dp_aux *a)
{
	const struct xr_crtc *f = w->fw;
	uint8_t edid[256];
	const uint8_t *d;
	uint32_t khz;
	unsigned i;

	if (xdrm_dp_edid_read(a, edid, sizeof(edid)) < 128)
		return;
	for (i = 0; i < 4; i++) {
		d = edid + 54 + 18 * i;
		khz = (d[0] | (uint32_t)d[1] << 8) * 10;
		if (khz != 0 && (d[2] | (d[4] & 0xf0u) << 4) == f->hdisplay &&
		    (d[3] | (d[4] & 0xfu) << 8) == f->htotal - f->hdisplay &&
		    (d[5] | (d[7] & 0xf0u) << 4) == f->vdisplay &&
		    (d[6] | (d[7] & 0xfu) << 8) == f->vtotal - f->vdisplay &&
		    khz > w->clock_khz - w->clock_khz / 100 &&
		    khz < w->clock_khz + w->clock_khz / 100) {
			w->clock_khz = khz;
			return;
		}
	}
}

/* ── Training ────────────────────────────────────────────────────────── */

static void
send_pattern(void *arg, unsigned pat)
{
	static const uint8_t action[] = {
		E_TRAINED, E_PATTERN1, E_PATTERN2, E_PATTERN3,
	};

	/* (It idles by itself between the patterns and the picture.) */
	if (pat != XDRM_DP_PAT_IDLE)
		(void)encoder(arg, action[pat], 0, "training pattern");
}

static void
send_levels(void *arg, unsigned v, unsigned p)
{

	/* Every lane (0), and the levels as the panel's register has them. */
	(void)transmitter(arg, T_LEVELS, (v | (v == 3 ? 4u : 0) | p << 3 |
	    (p == 3 ? 0x20u : 0)) << 8, "link levels");
}

static bool
train(struct xr_wake *w)
{
	struct xdrm_dp_aux a;
	uint8_t awake = 1;
	unsigned try;

	w->dp.vmax = 3;
	w->dp.pattern = send_pattern;
	w->dp.level = send_levels;
	w->dp.log = say;
	w->dp.arg = w;
	/* Just switched on, it does not answer at once. */
	for (try = 0; try < 30; try++) {
		aux_on(w, &a);
		a.budget = 1;
		if (xdrm_dpcd_write(&a, XDRM_DPCD_POWER, &awake, 1) == 0)
			break;
		wait_us(w, 10000);
	}
	if (try == 30) {
		say(w, "wake: the panel does not answer");
		return (false);
	}
	wait_us(w, 1000);
	for (try = 0; try < 3; try++) {
		aux_on(w, &a);
		if (encoder(w, E_TRAIN_START, 0, "training") &&
		    xdrm_dp_train(&a, &w->dp)) {
			snprintf(w->said, sizeof(w->said), "wake: link trained, "
			    "swing %u pre-emphasis %u", w->dp.swing,
			    w->dp.preemph);
			say(w, w->said);
			return (true);
		}
		wait_us(w, 10000);
	}
	say(w, "wake: link not trained");
	(void)encoder(w, E_TRAINED, 0, "training");
	return (false);
}

/* ── Finding out ─────────────────────────────────────────────────────── */

static uint32_t
rom(const struct xr_wake *w, size_t at, unsigned bytes)
{
	uint32_t v = 0;
	unsigned i;

	for (i = 0; i < bytes; i++)
		if (at + i < w->atom.len)
			v |= (uint32_t)w->atom.rom[at + i] << (8 * i);
	return (v);
}

/*
 * The built-in panel's way out of the card, from the object table: the link
 * it must be on, and its AUX channel. Layout as in Linux's
 * radeon_atombios.c (MIT).
 */
static const char *
find_panel(struct xr_wake *w)
{
	static const uint8_t uniphy[3] = { 0x1e, 0x20, 0x21 };
	struct xr_table t;
	size_t at, end, conn = 0, rec;
	uint32_t enc = 0, id = 0;
	unsigned i, n, be = (unsigned)w->fw->be;

	if (!xr_atom_data(&w->atom, 22, &t) || t.len < 16)
		return ("the video BIOS lists no connectors");
	end = (size_t)t.at + t.len;
	/* Paths: device, size, connector, GPU, encoder. */
	at = t.at + rom(w, t.at + 14u, 2);
	n = rom(w, at, 1);
	for (i = 0, at += 4; i < n && at + 10 <= end; i++) {
		if ((rom(w, at, 2) & 2) != 0) {		/* LCD1 */
			id = rom(w, at + 4, 2);
			enc = rom(w, at + 8, 2);
			break;
		}
		if (rom(w, at + 2, 2) == 0)
			break;
		at += rom(w, at + 2, 2);
	}
	if (id == 0)
		return ("the video BIOS knows no built-in panel");
	if ((id & 0xff) != EDP_CONNECTOR)
		return ("the panel is not on DisplayPort");
	if (be > 5 || (enc & 0xff) != uniphy[be / 2] ||
	    (enc >> 8 & 7) != (be & 1) + 1)
		return ("the panel is not on the link in use");
	/* Connectors: id, ..., its records. */
	at = t.at + rom(w, t.at + 6u, 2);
	n = rom(w, at, 1);
	for (i = 0, at += 4; i < n && at + 8 <= end; i++, at += 8)
		if (rom(w, at, 2) == id)
			conn = t.at + rom(w, at + 4, 2);
	if (conn == 0)
		return ("the panel's connector is not described");
	for (rec = conn; rec + 2 < w->atom.len && rom(w, rec, 1) != 0xff &&
	    rom(w, rec + 1, 1) != 0; rec += rom(w, rec + 1, 1))
		if (rom(w, rec, 1) == 1) {		/* I2C, and AUX */
			w->aux = (uint8_t)rom(w, rec + 2, 1);
			return (NULL);
		}
	return ("the panel's AUX channel is not described");
}

const char *
xr_wake_init(struct xr_wake *w, const struct xr_hw *hw,
    const struct xr_crtc *fw, unsigned c, uint32_t clock_khz)
{
	const char *why = NULL;
	struct xr_table t;
	unsigned i, n = 0;

	memset(w, 0, sizeof(*w));
	w->hw = hw;
	w->fw = fw;
	w->c = c;
	w->clock_khz = clock_khz;
	if (hw->bios == NULL)
		return ("the video BIOS was not found");
	if (!xr_atom_open(&w->atom, hw->bios, hw->bios_size, &why))
		return (why);
	for (i = 0; i < COUNT(wanted); i++)
		if (!xr_atom_command(&w->atom, wanted[i].table, &t) ||
		    t.major != wanted[i].major || t.minor != wanted[i].minor)
			return ("the video BIOS's programs are not those we know");
	if (fw->be < 0 || fw->fe < 0 || fw->mode != XR_MODE_DP)
		return ("the panel is not on DisplayPort");
	if ((fw->lanes != 1 && fw->lanes != 2 && fw->lanes != 4) ||
	    fw->bpc < 6 || fw->bpc > 12)
		return ("the panel's link is not one we know");
	if ((why = find_panel(w)) != NULL)
		return (why);
	w->hpd = rd(w, XR_DIG_BE_CNTL(fw->be)) >> 28 & 7;
	if (!xr_atom_data(&w->atom, XR_DATA_FIRMWARE, &t) || t.major != 2 ||
	    t.minor != 2 || t.len < 88)
		return ("the video BIOS's firmware information is unknown");
	if (rom(w, t.at + 86u, 2) != 0)
		return ("DisplayPort has a clock of its own here");
	w->disp_clock = rom(w, t.at + 40u, 4);
	if (w->disp_clock < 10000 || w->disp_clock > 100000)
		return ("the display clock makes no sense");

	for (i = 0; i < COUNT(notes); i++)
		w->kept[n++] = rd(w, notes[i]);
	for (i = 0; i < COUNT(memory); i++)
		w->kept[n++] = rd(w, memory[i]);
	for (i = 0; i < COUNT(picture); i++)
		w->kept[n++] = rd(w, picture[i] + XR_CRTC_OFF(c));

	w->x.atom = &w->atom;
	w->x.arg = hw->arg;
	w->x.rd = hw->rd;
	w->x.wr = hw->wr;
	w->x.delay_us = hw->delay_us;
	w->x.now_ns = xdrm_now_ns;
	w->x.scratch = w->scratch;
	return (NULL);
}

/* ── Off ─────────────────────────────────────────────────────────────── */

void
xr_wake_light(struct xr_wake *w, bool on)
{

	(void)transmitter(w, on ? T_LIGHT_ON : T_LIGHT_OFF, link_clock(w),
	    "light");
}

const char *
xr_wake_ask(struct xr_wake *w)
{
	struct xdrm_dp_aux a;

	aux_on(w, &a);
	if (xdrm_dp_link_read(&a, &w->dp) != 0)
		return ("the panel does not answer");
	if ((w->dp.bw != 6 && w->dp.bw != 10 && w->dp.bw != 20) ||
	    w->dp.lanes != w->fw->lanes)
		return ("the panel's link is not as the card has it");
	ask_clock(w, &a);
	return (NULL);
}

void
xr_wake_down(struct xr_wake *w)
{
	struct xdrm_dp_aux a;
	uint8_t sleep = 2;

	(void)encoder(w, E_VIDEO_OFF, 0, "video off");
	aux_on(w, &a);
	(void)xdrm_dpcd_write(&a, XDRM_DPCD_POWER, &sleep, 1);
	wait_us(w, 1000);
	(void)transmitter(w, T_OFF, link_clock(w), "link off");
	(void)transmitter(w, T_PANEL_OFF, link_clock(w), "panel off");
	(void)simple(w, BLANK, w->c, 1, "blank");
	(void)simple(w, CRTC_MEMORY, w->c, 0, "memory off");
	(void)simple(w, CRTC, w->c, 0, "CRTC off");
}

/* ── Up ──────────────────────────────────────────────────────────────── */

/* Straight through, as Linux sets it up. */
static void
gamma_back(struct xr_wake *w)
{
	uint32_t o = XR_CRTC_OFF(w->c), i;

	wr(w, XR_LUT_CONTROL + o, 0);
	for (i = 0; i < 3; i++) {
		wr(w, XR_LUT_BLACK + 4 * i + o, 0);
		wr(w, XR_LUT_WHITE + 4 * i + o, 0xffff);
	}
	wr(w, XR_LUT_RW_MODE + o, 0);
	wr(w, XR_LUT_WRITE_MASK + o, 7);
	wr(w, XR_LUT_INDEX + o, 0);
	for (i = 0; i < 256; i++)
		wr(w, XR_LUT_30 + o, (i << 2 | i >> 6) * 0x100401u);
}

/* Does the card's memory keep what it is given? */
static bool
memory_works(struct xr_wake *w)
{
	volatile uint32_t *m = (volatile uint32_t *)w->hw->vram;
	size_t step = (size_t)(w->hw->vram_size / 64 / 4), i;
	unsigned pass;

	for (pass = 0; pass < 2; pass++) {
		for (i = 0; i < 64; i++)
			m[i * step + i] = (uint32_t)(i * 0x01234567u) ^
			    (pass ? 0xffffffffu : 0);
		__sync_synchronize();
		wr(w, XR_HDP_FLUSH, 1);
		(void)rd(w, XR_CONFIG_MEMSIZE);
		for (i = 0; i < 64; i++)
			if (m[i * step + i] != ((uint32_t)(i * 0x01234567u) ^
			    (pass ? 0xffffffffu : 0)))
				return (false);
	}
	return (true);
}

static bool
card_up(struct xr_wake *w)
{
	struct params p = { .n = 0 };
	struct xr_table t;
	unsigned i, n = 0;

	for (i = 0; i < COUNT(notes); i++)
		wr(w, notes[i], w->kept[n++]);
	/* The clocks it is to start with. */
	(void)xr_atom_data(&w->atom, XR_DATA_FIRMWARE, &t);
	add(&p, rom(w, t.at + 8u, 4), 4);
	add(&p, rom(w, t.at + 12u, 4), 4);
	if (!run(w, CARD_INIT, &p, "card"))
		return (false);
	for (i = 0; i < COUNT(memory); i++)
		wr(w, memory[i], w->kept[n++]);
	memset(&p, 0, sizeof(p));
	add(&p, w->disp_clock, 4);
	add(&p, 0, 4);
	add(&p, PLL_DISPLAY, 1);
	return (run(w, PIXEL_CLOCK, &p, "display clock"));
}

static bool
set_mode(struct xr_wake *w)
{
	static const uint8_t encoder_id[XR_DIGS] = { 3, 9, 10, 11, 12, 13 };
	static const uint8_t uniphy[3] = { 0x1e, 0x20, 0x21 };
	const struct xr_crtc *f = w->fw;
	struct params p = { .n = 0 };
	unsigned i, n = COUNT(notes) + COUNT(memory);

	add(&p, w->clock_khz / 10 | w->c << 24, 4);
	add(&p, 0, 4);				/* dividers: the PLL's own */
	add(&p, PLL_DISPLAY, 1);
	add(&p, uniphy[f->be / 2], 1);
	add(&p, MODE_DP, 1);
	if (!run(w, PIXEL_CLOCK, &p, "pixel clock"))
		return (false);

	memset(&p, 0, sizeof(p));
	add(&p, f->hdisplay, 2);
	add(&p, f->htotal - f->hdisplay, 2);
	add(&p, f->vdisplay, 2);
	add(&p, f->vtotal - f->vdisplay, 2);
	add(&p, f->hsync_start - f->hdisplay, 2);
	add(&p, f->hsync_end - f->hsync_start, 2);
	add(&p, f->vsync_start - f->vdisplay, 2);
	add(&p, f->vsync_end - f->vsync_start, 2);
	add(&p, (f->hsync_neg ? 2u : 0) | (f->vsync_neg ? 4u : 0), 2);
	add(&p, 0, 2);				/* borders */
	add(&p, w->c, 1);
	if (!run(w, TIMING, &p, "timing"))
		return (false);

	for (i = 0; i < COUNT(picture); i++)
		wr(w, picture[i] + XR_CRTC_OFF(w->c), w->kept[n++]);
	gamma_back(w);

	memset(&p, 0, sizeof(p));
	add(&p, 0, 4);
	add(&p, 0, 4);
	add(&p, w->c, 1);
	if (!run(w, OVERSCAN, &p, "overscan") ||
	    !simple(w, SCALER, w->c, 0, "scaler"))
		return (false);
	memset(&p, 0, sizeof(p));
	add(&p, w->c, 1);
	add(&p, encoder_id[f->fe], 1);
	add(&p, MODE_LVDS, 1);
	return (run(w, CRTC_SOURCE, &p, "CRTC source"));
}

const char *
xr_wake_up(struct xr_wake *w)
{
	uint32_t mb;

	mb = rd(w, XR_CONFIG_MEMSIZE);
	if (mb == 0xffffffff)
		return ("the card does not answer");
	if (!card_up(w))
		return ("the card could not be set up");
	mb = rd(w, XR_CONFIG_MEMSIZE);
	if (mb == 0 || mb == 0xffffffff)
		return ("the card did not come up");
	if (!memory_works(w))
		return ("the card's memory does not hold");

	if (!transmitter(w, T_INIT, EDP_CONNECTOR, "link init") ||
	    !set_mode(w) ||
	    !encoder(w, E_SETUP, MODE_DP, "encoder") ||
	    !encoder(w, E_PANEL_MODE, w->dp.edp_conf & 1, "panel mode") ||
	    !transmitter(w, T_PANEL_ON, link_clock(w), "panel on"))
		return ("the screen could not be set up");
	/* Its light comes with its power: not before there is a picture. */
	(void)transmitter(w, T_LIGHT_OFF, link_clock(w), "light");
	/* How it is dimmed is set up with its level, and only then. */
	(void)transmitter(w, T_LIGHT_LEVEL, link_clock(w), "light");
	if (!transmitter(w, T_ON, link_clock(w), "link on"))
		return ("the screen could not be set up");
	(void)train(w);
	if (!encoder(w, E_VIDEO_ON, 0, "video on") ||
	    !simple(w, CRTC, w->c, 1, "CRTC on") ||
	    !simple(w, CRTC_MEMORY, w->c, 1, "memory on") ||
	    !simple(w, BLANK, w->c, 0, "unblank"))
		return ("the screen could not be set up");
	return (NULL);
}
