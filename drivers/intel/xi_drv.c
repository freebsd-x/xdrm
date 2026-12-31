/*
 * xdrm_intel — the display driver.
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The FreeBSD-X Project
 *
 * Takes over the screen as the firmware set it up (xi_readout.c): the mode
 * stays, and only what the primary plane and the cursor show changes. Our
 * buffers are put in the GGTT (the display's address space) well above
 * anything the firmware uses, and a flip is a write to PLANE_SURF, which
 * the hardware takes over at its next vblank.
 *
 * The firmware's picture may be a small one, scaled up to the panel. Ours is
 * the panel's size: the scaler goes off, and on again for the console.
 *
 * No interrupts: the scanline counter says where in the frame the screen
 * is, which keeps the core's software vblank in step with it.
 *
 * Turning the display off gives the plane back to the firmware's
 * framebuffer, which is the console's; so does a client that gives up
 * being master, as on a VT switch. DPMS off turns the panel's light off.
 * With
 * xi_hw.panel_off the pipe, the link and the panel's power go off as well
 * (xi_link.c). Register use follows Linux's i915 (MIT).
 */
#include "xi_aux.h"
#include "xi_dmc.h"
#include "xi_drv.h"
#include "xi_link.h"
#include "xi_mon.h"
#include "xi_plane.h"
#include "xi_ports.h"
#include "xi_readout.h"
#include "xi_wm.h"

/* GGTT addresses of the panel's pictures. */
#define SLOTS_BASE	0x20000000u	/* 512 MB */
#define CUR_BASE	(SLOTS_BASE + XI_SURF_SLOTS * XI_SURF_SLOT_SIZE)
#define CON_BASE	(CUR_BASE + XI_CUR_SLOTS * XI_CUR_SLOT_SIZE)	/* the console */
#define CON_SIZE	0x03000000u	/* (the GPU's begin at 0x30000000) */
#define SLOTS_END	(CON_BASE + CON_SIZE)

/* The cursor's share of the display buffer, and its watermark. */
#define CUR_BLOCKS	32
#define CUR_WM0_BLOCKS	8
#define CUR_WM0_LINES	8
#define PLANE_MIN_BLOCKS 160
/*
 * The plane's watermark when the firmware's is for a small picture. Far more
 * than it needs: too high only costs power, too low flickers.
 */
#define PLANE_WM0_BLOCKS 128
/*
 * Tiled pictures: the memory latency the plane's watermark must cover, in
 * picoseconds. Linux reads level 0's from the firmware (2 us or so on Kaby
 * Lake) and adds 4 us (IPC) and, gen9, 15 us for X tiles: more than that.
 */
#define TILED_LATENCY_PS 30000000ull

struct xi {
	struct xi_hw hw;
	struct xi_pipe p;	/* as the firmware left it */
	struct xi_record rec;	/* its registers, for resume */
	unsigned pipe;
	struct {
		uint32_t ctl, stride, pos, size, offset, surf;
		uint32_t src, ps_ctl, ps_pos, ps_size;
	} fw;
	struct xdrm_crtc *crtc;
	struct xdrm_plane *primary, *cursor;	/* cursor may be NULL */
	struct xi_slot surf[XI_SURF_SLOTS], cur[XI_CUR_SLOTS];
	unsigned surf_now, cur_now;	/* slots last shown */
	bool showing;		/* the plane shows our buffers */
	/* What else the firmware lit (a monitor plugged in at the start):
	 * dark when ours first shows, lit again as a monitor is. */
	unsigned fw_others;
	struct { unsigned pipe, trans, port; } fw_other[XI_PIPES];
	bool out;		/* suspended: nobody to ask */
	/* Monitors coming and going while a program has the screen. */
	struct {
		struct xdrm_lock *lock;
		struct xdrm_timer *timer;
		struct xdrm_worker *worker;
		bool over;		/* no more of it */
		bool news;		/* not told yet */
	} plug;
	/*
	 * The console's picture back a little after the program with the screen
	 * lets it go, not at once: one following straight on (the desktop after
	 * the sign-in screen) takes over from the last frame, with no console
	 * and no monitor switched off in between.
	 */
	struct {
		struct xdrm_lock *lock;
		struct xdrm_timer *timer;
		struct xdrm_worker *worker;
		bool over;		/* no more of it */
		bool due;		/* to go back when the time comes */
	} back;
	bool wm_ready;		/* watermarks suit a whole panel */
	uint16_t lat[XI_WM_NLEVELS];	/* memory latencies, us */
	bool lat_ok;		/* known: watermarks are worked out */
	bool wm_set;		/* the plane's are, for wm_mod */
	uint64_t wm_mod;
	unsigned wm_levels;	/* the plane's levels on */
	unsigned cur_levels;	/* the cursor's */
	struct {
		bool can;	/* the panel does PSR1 */
		unsigned setup_us;	/* it needs before it takes over */
		unsigned sync;	/* frames it needs to catch up */
		bool on;	/* both ends have it on */
		const char *why;	/* why not, if not */
	} psr;
	struct {
		struct xi_dmc prog;
		bool tried;	/* to give it to the DMC */
		bool loaded;	/* the DMC runs it */
		const char *fault;	/* why not */
		bool on;	/* it may take the display to sleep */
		bool took;	/* power well requests are ours */
		uint32_t bios, drv;	/* those requests as found */
		const char *why;	/* why not, if not */
		/* Not while the GPU is awake, nor just after (as Linux:
		 * otherwise its interrupts come late). Its lock: spin, and
		 * after the GPU's own. */
		struct xdrm_lock *gpu_lock;
		struct xdrm_timer *gpu_timer;	/* the hold, ending */
		struct xdrm_worker *gpu_worker;	/* to look again */
		bool gpu_hold;	/* awake, or was just now */
	} dc;
	struct xdrm_device *dev;
	bool cursor_ready;	/* it has display buffer space */
	bool cursor_on;
	bool watching;		/* underruns stay in IIR */
	uint32_t fw_imr;	/* the pipe's IMR as the firmware left it */
	/* The GGTT's entries behind the firmware's picture, as it wrote
	 * them: after a power loss they may be gone with the rest. */
	uint64_t *fw_ptes;
	size_t fw_npte;
	struct {
		struct xdrm_mem *mem;	/* the console's own picture, or NULL */
		size_t pages;
		uint32_t stride;	/* bytes */
		bool on;		/* instead of the firmware's */
		bool crashed;		/* on the screen for the last time */
	} con;
	unsigned underruns;	/* times they were seen */
	struct {
		bool ours;	/* a light we know how to switch */
		bool off;
		uint32_t period, duty;
	} light;
	struct xi_link link;
	bool link_ours;		/* can be stopped and started */
	bool asleep;		/* it is stopped */
	uint64_t line_ps;	/* one scanline, picoseconds */
	struct xi_ports ports;	/* for monitors */
	struct xi_mon mon;	/* the second screen */
	bool shared;		/* the display buffer, with it */
	uint32_t whole;		/* PLANE_BUF_CFG before that; 0: unchanged */
};

static inline uint32_t
rd(struct xi *x, uint32_t reg)
{

	return (x->hw.rd(x->hw.arg, reg));
}

static inline void
wr(struct xi *x, uint32_t reg, uint32_t val)
{

	x->hw.wr(x->hw.arg, reg, val);
}

/* ── Buffers in the GGTT ─────────────────────────────────────────────── */

/* The console's own picture, there now and again after a power loss. */
static void
con_map(struct xi *x)
{
	size_t i;

	for (i = 0; i < x->con.pages; i++)
		x->hw.wr64(x->hw.arg, XI_GGTT_PTE(CON_BASE + (uint32_t)i * 4096),
		    xdrm_mem_paddr(x->con.mem, i) | XI_PTE_PRESENT);
	wr(x, XI_GFX_FLSH, 1);
	(void)rd(x, XI_GFX_FLSH);
}

/* Before its memory is given back: the display must not find it there. */
static void
con_unmap(struct xi *x)
{
	size_t i;

	for (i = 0; i < x->con.pages; i++)
		x->hw.wr64(x->hw.arg, XI_GGTT_PTE(CON_BASE + (uint32_t)i * 4096),
		    0);
	wr(x, XI_GFX_FLSH, 1);
	(void)rd(x, XI_GFX_FLSH);
}

/* ...and the firmware's, for the console without one. */
static void
fw_ptes_take(struct xi *x)
{
	const uint32_t at = x->fw.surf & ~0xfffu;
	size_t i, n = ((size_t)x->p.stride * x->p.plane_h + 4095) / 4096;
	uint32_t pte;

	if (n == 0 || at / 4096 + n > x->hw.ggtt_size / 4096 ||
	    (x->fw_ptes = xdrm_zalloc(n * sizeof(uint64_t))) == NULL)
		return;		/* (then the console's picture may not come back) */
	for (i = 0; i < n; i++) {
		pte = XI_GGTT_PTE(at + (uint32_t)i * 4096);
		x->fw_ptes[i] = rd(x, pte) | (uint64_t)rd(x, pte + 4) << 32;
	}
	x->fw_npte = n;
}

static void
fw_ptes_back(struct xi *x)
{
	const uint32_t at = x->fw.surf & ~0xfffu;
	size_t i;

	for (i = 0; i < x->fw_npte; i++)
		if (x->fw_ptes[i] & XI_PTE_PRESENT)
			x->hw.wr64(x->hw.arg, XI_GGTT_PTE(at +
			    (uint32_t)i * 4096), x->fw_ptes[i]);
	wr(x, XI_GFX_FLSH, 1);
	(void)rd(x, XI_GFX_FLSH);
}

/* ── Timing ──────────────────────────────────────────────────────────── */

static uint64_t
xi_vblank_elapsed(struct xdrm_device *dev, struct xdrm_crtc *c)
{
	struct xi *x = dev->priv;
	uint32_t dsl, line;
	int i;

	if (c == x->mon.crtc)
		return (xi_mon_vblank_elapsed(&x->mon));
	dsl = rd(x, XI_PIPEDSL(x->pipe)) & XI_DSL_MASK;
	/* It can read 0 right before vblank: look again. */
	for (i = 0; dsl == 0 && i < 20; i++)
		dsl = rd(x, XI_PIPEDSL(x->pipe)) & XI_DSL_MASK;
	if (dsl >= x->p.vtotal)
		return (UINT64_MAX);
	/* The counter is one line behind. Vblank starts after the last line. */
	line = (dsl + 1) % x->p.vtotal;
	line = (line + x->p.vtotal - x->p.vdisplay) % x->p.vtotal;
	return (line * x->line_ps / 1000);
}

/* Until what was written has been taken up at a vblank (dev->lock held). */
static void
wait_frame(struct xi *x)
{
	uint32_t start = rd(x, XI_FRMCOUNT(x->pipe));
	int i;

	for (i = 0; i < 60 && rd(x, XI_FRMCOUNT(x->pipe)) == start; i++)
		x->hw.delay_us(x->hw.arg, 1000);
}

/*
 * Wait for the first half of a frame, so that what is written next all takes
 * effect at the same vblank.
 */
static void
early_in_frame(struct xi *x)
{
	int i;

	for (i = 0; i < 100; i++) {
		if ((rd(x, XI_PIPEDSL(x->pipe)) & XI_DSL_MASK) <
		    x->p.vdisplay / 2)
			break;
		x->hw.delay_us(x->hw.arg, 500);
	}
}

/* ── The panel's light ───────────────────────────────────────────────── */

/* Take it over, if it is lit in the way we know. */
static void
light_init(struct xi *x)
{
	uint32_t pp = rd(x, XI_PP_CONTROL), pwm = rd(x, XI_PWM_CTL2);

	if (!x->hw.pch_pwm || x->p.trans != XI_TRANS_EDP ||
	    (rd(x, XI_PP_STATUS) & XI_PP_ON) == 0 ||
	    (pp & (XI_PP_POWER | XI_PP_LIGHT)) != (XI_PP_POWER | XI_PP_LIGHT) ||
	    (rd(x, XI_PWM_CTL1) & XI_PWM_ENABLE) == 0 ||
	    XI_PWM_PERIOD(pwm) < 200 || XI_PWM_DUTY(pwm) > XI_PWM_PERIOD(pwm))
		return;
	x->light.ours = true;
	x->light.period = XI_PWM_PERIOD(pwm);
	x->light.duty = XI_PWM_DUTY(pwm);
}

static void
light_duty(struct xi *x)
{

	wr(x, XI_PWM_CTL2, x->light.period << 16 | x->light.duty);
}

static void
light_off(struct xi *x)
{

	if (!x->light.ours || x->light.off)
		return;
	x->light.off = true;
	wr(x, XI_PP_CONTROL, rd(x, XI_PP_CONTROL) & ~XI_PP_LIGHT);
	x->hw.delay_us(x->hw.arg,
	    (XI_PP_LIGHT_OFF(rd(x, XI_PP_OFF_DELAYS)) + 10) * 100);
	wr(x, XI_PWM_CTL1, rd(x, XI_PWM_CTL1) & ~XI_PWM_ENABLE);
}

static void
light_on(struct xi *x)
{

	if (!x->light.off)
		return;
	x->light.off = false;
	wr(x, XI_PWM_CTL1, rd(x, XI_PWM_CTL1) | XI_PWM_ENABLE);
	light_duty(x);		/* does not take while the PWM is off */
	(void)rd(x, XI_PWM_CTL2);
	x->hw.delay_us(x->hw.arg, 1000);
	wr(x, XI_PP_CONTROL, rd(x, XI_PP_CONTROL) | XI_PP_LIGHT);
}

/* The least is still enough to see by. */
static uint32_t
light_min(const struct xi *x)
{

	return (x->light.period / 50);
}

int
xi_brightness(struct xdrm_device *dev)
{
	struct xi *x = dev->priv;
	uint32_t min = light_min(x), range = x->light.period - min;
	int percent = -1;

	xdrm_lock_lock(dev->lock);
	if (x->light.ours)
		percent = x->light.duty <= min ? 0 :
		    (int)(((x->light.duty - min) * 100 + range / 2) / range);
	xdrm_lock_unlock(dev->lock);
	return (percent);
}

int
xi_set_brightness(struct xdrm_device *dev, unsigned percent)
{
	struct xi *x = dev->priv;
	uint32_t min = light_min(x), range = x->light.period - min;

	if (!x->light.ours)
		return (ENXIO);
	if (percent > 100)
		percent = 100;
	xdrm_lock_lock(dev->lock);
	x->light.duty = min + (range * percent + 50) / 100;
	if (!x->light.off)
		light_duty(x);
	xdrm_lock_unlock(dev->lock);
	return (0);
}

/* ── Underruns ───────────────────────────────────────────────────────── */

/*
 * When the display buffer runs dry the screen shows garbage for a moment:
 * a watermark too low. Each look counts one, however many there were.
 */
static void
count_underruns(struct xi *x)
{

	if (x->watching &&
	    (rd(x, XI_DE_PIPE_IIR(x->pipe)) & XI_PIPE_UNDERRUN)) {
		wr(x, XI_DE_PIPE_IIR(x->pipe), XI_PIPE_UNDERRUN);
		x->underruns++;
	}
}

static void
watch_underruns(struct xi *x)
{

	/* Not if it would interrupt: nothing here would take it. */
	if (x->watching ||
	    (rd(x, XI_DE_PIPE_IER(x->pipe)) & XI_PIPE_UNDERRUN))
		return;
	x->fw_imr = rd(x, XI_DE_PIPE_IMR(x->pipe));
	wr(x, XI_DE_PIPE_IMR(x->pipe), x->fw_imr & ~XI_PIPE_UNDERRUN);
	wr(x, XI_DE_PIPE_IIR(x->pipe), XI_PIPE_UNDERRUN);
	x->watching = true;
}

unsigned
xi_underruns(struct xdrm_device *dev)
{
	struct xi *x = dev->priv;
	unsigned n;

	xdrm_lock_lock(dev->lock);
	count_underruns(x);
	n = x->underruns + xi_mon_underruns(&x->mon);
	xdrm_lock_unlock(dev->lock);
	return (n);
}

/* ── The firmware's scaling ──────────────────────────────────────────── */

static void
raise_watermark(struct xi *x)
{
	uint32_t buf = rd(x, XI_PLANE_BUF_CFG(x->pipe));
	uint32_t size = XI_BUF_END(buf) - XI_BUF_START(buf) + 1;
	uint32_t per_line = (x->p.hdisplay * 4 + 511) / 512;
	uint32_t blocks = PLANE_WM0_BLOCKS;

	x->wm_ready = true;
	if (blocks + per_line > size)
		blocks = size > per_line ? size - per_line : 1;
	if (XI_WM_BLOCKS(rd(x, XI_PLANE_WM(x->pipe, 0))) < blocks)
		wr(x, XI_PLANE_WM(x->pipe, 0), XI_WM_ENABLE |
		    XI_WM_LINES((blocks + per_line - 1) / per_line) | blocks);
}

/* ── Watermarks from memory latencies ────────────────────────────────── */

/* Ask the firmware; false if it does not answer. */
static bool
pcode_read(struct xi *x, uint32_t cmd, uint32_t *val)
{
	uint32_t mb;
	unsigned i;

	if (rd(x, XI_PCODE_MAILBOX) & XI_PCODE_READY)
		return (false);
	wr(x, XI_PCODE_DATA0, *val);
	wr(x, XI_PCODE_DATA1, 0);
	wr(x, XI_PCODE_MAILBOX, XI_PCODE_READY | cmd);
	for (i = 0; i < 200; i++) {	/* 20 ms */
		mb = rd(x, XI_PCODE_MAILBOX);
		if (!(mb & XI_PCODE_READY)) {
			*val = rd(x, XI_PCODE_DATA0);
			return (XI_PCODE_ERROR(mb) == 0);
		}
		x->hw.delay_us(x->hw.arg, 100);
	}
	return (false);
}

static void
read_latency(struct xi *x)
{
	uint32_t v[2] = { 0, 1 };
	char line[96];
	unsigned l, n;

	if (!pcode_read(x, XI_PCODE_MEM_LATENCY, &v[0]) ||
	    !pcode_read(x, XI_PCODE_MEM_LATENCY, &v[1])) {
		if (x->hw.log != NULL)
			x->hw.log(x->hw.arg,
			    "no memory latencies: the firmware's watermarks");
		return;
	}
	for (l = 0; l < XI_WM_NLEVELS; l++)
		x->lat[l] = (uint16_t)(v[l / 4] >> (8 * (l % 4)) & 0xff);
	n = xi_wm_adjust_latency(x->lat);
	x->lat_ok = true;
	snprintf(line, sizeof(line), "memory latencies %u %u %u %u %u %u %u %u "
	    "us, %u levels", x->lat[0], x->lat[1], x->lat[2], x->lat[3],
	    x->lat[4], x->lat[5], x->lat[6], x->lat[7], n);
	if (x->hw.log != NULL)
		x->hw.log(x->hw.arg, line);
}

static void
wm_plane(struct xi *x, uint32_t width, uint64_t mod,
    struct xi_wm_plane *p)
{

	*p = (struct xi_wm_plane){
		.width = width, .cpp = 4, .htotal = x->p.htotal,
		.pixel_khz = x->p.dotclock_khz,
		.x_tiled = mod == I915_FORMAT_MOD_X_TILED,
		.y_tiled = mod == I915_FORMAT_MOD_Y_TILED,
		.ipc = (rd(x, XI_DISP_ARB_CTL2) & XI_IPC_ENABLE) != 0,
	};
}

static uint32_t plane_buf_blocks(struct xi *x);

/* Level 0 of a picture in this layout, or 0 if none fits. */
static uint32_t
wm0_blocks(struct xi *x, uint64_t mod)
{
	struct xi_wm_level lv[XI_WM_NLEVELS];
	struct xi_wm_plane p;

	wm_plane(x, x->p.hdisplay, mod, &p);
	if (xi_wm_levels(&p, x->lat, plane_buf_blocks(x), lv) == 0)
		return (0);
	return (lv[0].blocks);
}

/*
 * The plane's levels for a whole-panel picture in this layout; they arm
 * with PLANE_SURF. No transition watermark: not on gen9.
 */
static void
plane_watermarks(struct xi *x, uint64_t mod)
{
	struct xi_wm_level lv[XI_WM_NLEVELS];
	struct xi_wm_plane p;
	unsigned l;

	wm_plane(x, x->p.hdisplay, mod, &p);
	x->wm_levels = xi_wm_levels(&p, x->lat, plane_buf_blocks(x), lv);
	if (x->wm_levels == 0)
		return;		/* keep what there is */
	for (l = 0; l < XI_WM_NLEVELS; l++)
		wr(x, XI_PLANE_WM(x->pipe, l), xi_wm_reg(&lv[l]));
	wr(x, XI_PLANE_WM_TRANS(x->pipe), 0);
	x->wm_set = true;
	x->wm_mod = mod;
	x->wm_ready = true;
}

/*
 * Level 0 of the plane's watermark for a tiled picture: enough lines to
 * cover TILED_LATENCY_PS, and for Y tiles 8 (4 rows, doubled: gen9's
 * memory bandwidth workaround). As Linux works it out (skl_watermark.c),
 * with more latency.
 */
static uint32_t
tiled_wm_blocks(const struct xi *x, uint64_t mod, uint32_t *lines)
{
	uint32_t per_line = (x->p.hdisplay * 4 + 511) / 512;
	uint32_t n = x->line_ps == 0 ? 8 :
	    (uint32_t)((TILED_LATENCY_PS + x->line_ps - 1) / x->line_ps) + 1;

	if (mod == I915_FORMAT_MOD_Y_TILED && n < 8)
		n = 8;
	if (n > 30)
		n = 30;		/* the field holds 31 */
	*lines = n + 1;
	return ((n + 1) * per_line + 1);
}

/* The plane's share of the display buffer, once the cursor has had its. */
static uint32_t
plane_buf_blocks(struct xi *x)
{
	uint32_t p = rd(x, XI_PLANE_BUF_CFG(x->pipe));
	uint32_t size = XI_BUF_END(p) - XI_BUF_START(p) + 1;

	if (x->cursor != NULL && !x->cursor_ready)
		size = size > CUR_BLOCKS ? size - CUR_BLOCKS : 0;
	return (size);
}

/*
 * A tiled picture needs more of the display buffer before memory is
 * asked for: raise level 0 (it arms with PLANE_SURF), and turn off the
 * deeper levels, worked out for linear by the firmware.
 */
static void
tiled_watermark(struct xi *x, uint64_t mod)
{
	uint32_t lines, blocks = tiled_wm_blocks(x, mod, &lines), wm, l;

	wm = rd(x, XI_PLANE_WM(x->pipe, 0));
	if (!(wm & XI_WM_ENABLE) || XI_WM_BLOCKS(wm) < blocks ||
	    (wm >> 14 & 0x1f) < lines)
		wr(x, XI_PLANE_WM(x->pipe, 0), XI_WM_ENABLE |
		    XI_WM_LINES(lines) | blocks);
	for (l = 1; l < XI_WM_LEVELS; l++) {
		wm = rd(x, XI_PLANE_WM(x->pipe, l));
		if (wm & XI_WM_ENABLE)
			wr(x, XI_PLANE_WM(x->pipe, l), wm & ~XI_WM_ENABLE);
	}
	wm = rd(x, XI_PLANE_WM_TRANS(x->pipe));
	if (wm & XI_WM_ENABLE)
		wr(x, XI_PLANE_WM_TRANS(x->pipe), wm & ~XI_WM_ENABLE);
}

/* Both: with the plane's registers, in the same frame. */
static void
scaler_off(struct xi *x)
{

	wr(x, XI_PIPESRC(x->pipe), (x->p.hdisplay - 1) << 16 |
	    (x->p.vdisplay - 1));
	wr(x, XI_PS_CTRL(x->pipe, 0), 0);
	wr(x, XI_PS_WIN_POS(x->pipe, 0), 0);
	wr(x, XI_PS_WIN_SZ(x->pipe, 0), 0);	/* arms */
}

static void
scaler_on(struct xi *x)
{

	wr(x, XI_PIPESRC(x->pipe), x->fw.src);
	wr(x, XI_PS_CTRL(x->pipe, 0), x->fw.ps_ctl);
	wr(x, XI_PS_WIN_POS(x->pipe, 0), x->fw.ps_pos);
	wr(x, XI_PS_WIN_SZ(x->pipe, 0), x->fw.ps_size);
}

/* ── Cursor buffer space ─────────────────────────────────────────────── */

static bool
cursor_has_space(struct xi *x)
{
	uint32_t c = rd(x, XI_CUR_BUF_CFG(x->pipe));
	uint32_t p = rd(x, XI_PLANE_BUF_CFG(x->pipe));

	return (XI_BUF_END(c) >= XI_BUF_START(c) + CUR_WM0_BLOCKS &&
	    (XI_BUF_START(c) > XI_BUF_END(p) || XI_BUF_END(c) < XI_BUF_START(p)));
}

/* Could the primary plane give the cursor some of its space? */
static bool
cursor_can_have_space(struct xi *x)
{
	uint32_t p = rd(x, XI_PLANE_BUF_CFG(x->pipe));
	uint32_t wm = rd(x, XI_PLANE_WM(x->pipe, 0));
	uint32_t left;

	if (cursor_has_space(x))
		return (true);
	if (XI_BUF_END(p) < XI_BUF_START(p) + PLANE_MIN_BLOCKS + CUR_BLOCKS)
		return (false);
	left = XI_BUF_END(p) - XI_BUF_START(p) + 1 - CUR_BLOCKS;
	return ((wm & XI_WM_ENABLE) != 0 && XI_WM_BLOCKS(wm) < left);
}

/*
 * The firmware gives the whole display buffer to its one plane: take the
 * last blocks for the cursor. The plane must have let go of them (a vblank
 * after the write) before the cursor gets them.
 */
static void
cursor_make_space(struct xi *x)
{
	unsigned pipe = x->pipe, l;

	if (!cursor_has_space(x)) {
		uint32_t p = rd(x, XI_PLANE_BUF_CFG(pipe));
		uint32_t end = XI_BUF_END(p) - CUR_BLOCKS;
		uint32_t left = end - XI_BUF_START(p) + 1;
		bool fits = true;

		for (l = 0; l < XI_WM_LEVELS; l++) {
			uint32_t wm = rd(x, XI_PLANE_WM(pipe, l));

			if (XI_WM_BLOCKS(wm) >= left)
				fits = false;	/* nor any deeper level */
			if (!fits)
				wr(x, XI_PLANE_WM(pipe, l), wm & ~XI_WM_ENABLE);
		}
		if (XI_WM_BLOCKS(rd(x, XI_PLANE_WM_TRANS(pipe))) >= left)
			wr(x, XI_PLANE_WM_TRANS(pipe), 0);
		wr(x, XI_PLANE_BUF_CFG(pipe), XI_BUF_CFG(XI_BUF_START(p), end));
		wr(x, XI_PLANE_SURF(pipe), rd(x, XI_PLANE_SURF(pipe)));
		wait_frame(x);
		wr(x, XI_CUR_BUF_CFG(pipe),
		    XI_BUF_CFG(end + 1, end + CUR_BLOCKS));
	}
	if (x->lat_ok) {
		/* For the biggest cursor, 256 wide: then any fits. */
		uint32_t c = rd(x, XI_CUR_BUF_CFG(pipe));
		struct xi_wm_level lv[XI_WM_NLEVELS];
		struct xi_wm_plane cp;

		wm_plane(x, 256, DRM_FORMAT_MOD_LINEAR, &cp);
		if (xi_wm_levels(&cp, x->lat,
		    XI_BUF_END(c) - XI_BUF_START(c) + 1, lv) > 0) {
			x->cur_levels = xi_wm_levels(&cp, x->lat,
			    XI_BUF_END(c) - XI_BUF_START(c) + 1, lv);
			for (l = 0; l < XI_WM_LEVELS; l++)
				wr(x, XI_CUR_WM(pipe, l), xi_wm_reg(&lv[l]));
			wr(x, XI_CUR_WM_TRANS(pipe), 0);
			x->cursor_ready = true;
			return;
		}
	}
	wr(x, XI_CUR_WM(pipe, 0), XI_WM_ENABLE | XI_WM_LINES(CUR_WM0_LINES) |
	    CUR_WM0_BLOCKS);
	for (l = 1; l < XI_WM_LEVELS; l++)
		wr(x, XI_CUR_WM(pipe, l), 0);
	wr(x, XI_CUR_WM_TRANS(pipe), 0);
	x->cursor_ready = true;
}

/* ── Planes ──────────────────────────────────────────────────────────── */

static void
show_primary(struct xi *x, const struct xdrm_plane_state *s, bool first)
{
	const struct xdrm_framebuffer *fb = s->fb;
	unsigned pipe = x->pipe;
	uint32_t addr, ctl;

	addr = xi_bind(&x->hw, x->surf, XI_SURF_SLOTS, SLOTS_BASE, XI_SURF_SLOT_SIZE,
	    &x->surf_now, fb->gem[0], (size_t)xi_fb_bytes(fb));
	ctl = x->fw.ctl & ~(XI_PLANE_RGBX | XI_PLANE_TILING_MASK);
	if (fb->format == DRM_FORMAT_XBGR8888)
		ctl |= XI_PLANE_RGBX;
	if (fb->modifier == I915_FORMAT_MOD_X_TILED)
		ctl |= XI_PLANE_TILED_X;
	else if (fb->modifier == I915_FORMAT_MOD_Y_TILED)
		ctl |= XI_PLANE_TILED_Y;
	if (x->lat_ok) {
		if (!x->wm_set || x->wm_mod != fb->modifier)
			plane_watermarks(x, fb->modifier);
	} else if (fb->modifier != DRM_FORMAT_MOD_LINEAR)
		tiled_watermark(x, fb->modifier);
	if (first && x->p.fit) {
		early_in_frame(x);
		scaler_off(x);
	}
	wr(x, XI_PLANE_STRIDE(pipe), fb->pitches[0] / xi_stride_unit(fb->modifier));
	wr(x, XI_PLANE_POS(pipe), 0);
	wr(x, XI_PLANE_SIZE(pipe), (x->p.vdisplay - 1) << 16 |
	    (x->p.hdisplay - 1));
	wr(x, XI_PLANE_OFFSET(pipe), (s->src_y >> 16) << 16 | s->src_x >> 16);
	wr(x, XI_PLANE_CTL(pipe), ctl);
	wr(x, XI_PLANE_SURF(pipe), addr);	/* arms all of it */
}

static void
hide_cursor(struct xi *x)
{

	if (!x->cursor_on)
		return;
	x->cursor_on = false;
	wr(x, XI_CURCNTR(x->pipe), 0);
	wr(x, XI_CURPOS(x->pipe), 0);
	wr(x, XI_CURBASE(x->pipe), 0);
}

static void
show_cursor(struct xi *x)
{
	const struct xdrm_plane_state *s;
	uint32_t addr, mode;

	if (x->cursor == NULL)
		return;
	s = x->cursor->state;
	if (s->fb == NULL || !s->visible) {
		hide_cursor(x);
		return;
	}
	addr = xi_bind(&x->hw, x->cur, XI_CUR_SLOTS, CUR_BASE, XI_CUR_SLOT_SIZE, &x->cur_now,
	    s->fb->gem[0], (size_t)s->fb->pitches[0] * s->fb->height);
	mode = s->fb->width == 64 ? XI_CUR_64_ARGB :
	    s->fb->width == 128 ? XI_CUR_128_ARGB : XI_CUR_256_ARGB;
	/* CURCNTR before CURPOS, CURBASE last: it arms them together. */
	wr(x, XI_CUR_FBC_CTL(x->pipe), 0);
	wr(x, XI_CURCNTR(x->pipe), mode);
	wr(x, XI_CURPOS(x->pipe), XI_CURPOS_FIELD(s->crtc_y) << 16 |
	    XI_CURPOS_FIELD(s->crtc_x));
	wr(x, XI_CURBASE(x->pipe), addr);
	x->cursor_on = true;
}

/* ── Panel self refresh ───────────────────────────────────────────────── */

/* ── Deep sleeps ─────────────────────────────────────────────────────── */

/*
 * With its program the DMC may take an idle display down to DC5 or DC6 and
 * bring it back with every register as it was; idle here means in panel
 * self refresh. Power well 2 must be off for that, which nothing here
 * needs: it feeds pipes B and C and the transcoders but eDP. While the DMC
 * may sleep, the AUX channel is not to be used. As Linux does on gen9
 * (intel_display_power_well.c), but with no other screens to think of.
 */

/* It does not always take at once, nor stay; so says Linux. */
static void
dc_write(struct xi *x, uint32_t state)
{
	uint32_t want = (rd(x, XI_DC_STATE_EN) & ~XI_DC_MASK) | state, now;
	unsigned rewrites = 0, rereads = 0;

	wr(x, XI_DC_STATE_EN, want);
	while (rewrites < 100 && rereads < 5) {
		now = rd(x, XI_DC_STATE_EN);
		if (now == want) {
			rereads++;
		} else {
			wr(x, XI_DC_STATE_EN, want);
			rewrites++;
			rereads = 0;
		}
	}
}

static void
dc_off(struct xi *x)
{

	if (!x->dc.on)
		return;
	x->dc.on = false;
	dc_write(x, 0);
}

/* ── Suspend and resume: the display core ────────────────────────────── */

static bool
wait_bits(struct xi *x, uint32_t reg, uint32_t mask, uint32_t want,
    unsigned us)
{
	unsigned i;

	for (i = 0; i <= us / 10; i++) {
		if ((rd(x, reg) & mask) == want)
			return (true);
		x->hw.delay_us(x->hw.arg, 10);
	}
	return ((rd(x, reg) & mask) == want);
}

/* pcode, before the display clock changes: until it is ready (3 ms). */
static bool
cdclk_prepare(struct xi *x)
{
	uint32_t v;
	unsigned i;

	for (i = 0; i < 30; i++) {
		v = XI_CDCLK_PREPARE;
		if (pcode_read(x, XI_PCODE_CDCLK, &v) &&
		    (v & XI_CDCLK_READY) == XI_CDCLK_READY)
			return (true);
		x->hw.delay_us(x->hw.arg, 100);
	}
	return (false);
}

/* ...and after: the voltage the new clock needs. */
static void
cdclk_done(struct xi *x, uint32_t ctl)
{
	uint32_t khz = (ctl & 0x7ff) * 500 + 1000, level;

	level = khz > 540000 ? 3 : khz > 450000 ? 2 : khz > 337500 ? 1 : 0;
	(void)pcode_read(x, XI_PCODE_CDCLK, &level);
}

/*
 * CDCLK at freq (select and decimal of CDCLK_CTL), DPLL0 on with dpll0
 * (its bits of DPLL_CTRL1), or off with dpll0 0. As Linux's
 * skl_set_cdclk, with WA 1183's override around DPLL0.
 */
static bool
cdclk_set(struct xi *x, uint32_t freq, uint32_t dpll0)
{
	uint32_t ctl;
	bool ok = true;

	if (!cdclk_prepare(x))
		return (false);
	if (rd(x, XI_LCPLL1_CTL) & XI_LCPLL_ON) {
		wr(x, XI_LCPLL1_CTL, rd(x, XI_LCPLL1_CTL) & ~XI_LCPLL_ON);
		ok = wait_bits(x, XI_LCPLL1_CTL, XI_LCPLL_LOCKED, 0, 1000);
	}
	ctl = (rd(x, XI_CDCLK_CTL) & ~XI_CDCLK_FREQ) | freq;
	wr(x, XI_CDCLK_CTL, ctl);
	ctl |= XI_CDCLK_OVERRIDE;
	wr(x, XI_CDCLK_CTL, ctl);
	(void)rd(x, XI_CDCLK_CTL);
	if (dpll0 != 0) {
		wr(x, XI_DPLL_CTRL1, (rd(x, XI_DPLL_CTRL1) & ~XI_DPLL0_BITS) |
		    dpll0 | XI_DPLL0_OVERRIDE);
		(void)rd(x, XI_DPLL_CTRL1);
		wr(x, XI_LCPLL1_CTL, rd(x, XI_LCPLL1_CTL) | XI_LCPLL_ON);
		ok = wait_bits(x, XI_LCPLL1_CTL, XI_LCPLL_LOCKED,
		    XI_LCPLL_LOCKED, 5000) && ok;
	}
	ctl &= ~XI_CDCLK_FREQ;
	wr(x, XI_CDCLK_CTL, ctl);
	ctl |= freq;
	wr(x, XI_CDCLK_CTL, ctl);
	ctl &= ~XI_CDCLK_OVERRIDE;
	wr(x, XI_CDCLK_CTL, ctl);
	(void)rd(x, XI_CDCLK_CTL);
	cdclk_done(x, freq);
	return (ok);
}

static uint32_t
recorded(struct xi *x, uint32_t reg)
{
	uint32_t v = 0;

	(void)xi_record_get(&x->rec, reg, &v);
	return (v);
}

/*
 * The display core from nothing, as Linux's skl_display_core_init: PCH
 * handshake, power well 1 and misc IO, CDCLK as the firmware had it,
 * the display buffer. Then the DMC needs its program again. NULL if all
 * came up, else what did not.
 */
static const char *
core_on(struct xi *x)
{
	const uint32_t freq = recorded(x, XI_CDCLK_CTL) & XI_CDCLK_FREQ;
	const uint32_t dpll0 = recorded(x, XI_DPLL_CTRL1) & XI_DPLL0_BITS;

	dc_write(x, 0);
	x->dc.on = false;
	wr(x, XI_NDE_RSTWRN_OPT, rd(x, XI_NDE_RSTWRN_OPT) |
	    (recorded(x, XI_NDE_RSTWRN_OPT) & XI_PCH_HANDSHAKE));
	if (!wait_bits(x, XI_FUSE_STATUS, XI_FUSE_PG(0), XI_FUSE_PG(0), 1000))
		return ("power gate 0 not ready");
	wr(x, XI_PWR_WELL_CTL2, (rd(x, XI_PWR_WELL_CTL2) & XI_PW_REQS) |
	    XI_PW_REQ(XI_PW_1));
	if (!wait_bits(x, XI_PWR_WELL_CTL2, XI_PW_STATE(XI_PW_1),
	    XI_PW_STATE(XI_PW_1), 1000) ||
	    !wait_bits(x, XI_FUSE_STATUS, XI_FUSE_PG(1), XI_FUSE_PG(1), 1000))
		return ("no power well 1");
	wr(x, XI_PWR_WELL_CTL2, (rd(x, XI_PWR_WELL_CTL2) & XI_PW_REQS) |
	    XI_PW_REQ(XI_PW_MISC_IO));
	if (!wait_bits(x, XI_PWR_WELL_CTL2, XI_PW_STATE(XI_PW_MISC_IO),
	    XI_PW_STATE(XI_PW_MISC_IO), 1000))
		return ("no misc IO power");
	if (freq == 0 || dpll0 == 0)
		return ("no display clock recorded");
	if (!(rd(x, XI_LCPLL1_CTL) & XI_LCPLL_LOCKED) ||
	    (rd(x, XI_CDCLK_CTL) & XI_CDCLK_FREQ) != freq ||
	    (rd(x, XI_DPLL_CTRL1) & (XI_DPLL0_BITS & ~XI_DPLL0_OVERRIDE)) !=
	    (dpll0 & ~XI_DPLL0_OVERRIDE)) {
		if (!cdclk_set(x, freq, dpll0))
			return ("the display clock did not start");
	}
	wr(x, XI_DBUF_CTL, rd(x, XI_DBUF_CTL) | XI_DBUF_ON);
	(void)rd(x, XI_DBUF_CTL);
	x->hw.delay_us(x->hw.arg, 10);
	if (!(rd(x, XI_DBUF_CTL) & XI_DBUF_POWERED))
		return ("no display buffer");
	x->dc.tried = x->dc.loaded = false;	/* the DMC lost its program */
	return (NULL);
}

/* ...and down, as skl_display_core_uninit (misc IO stays asked for). */
static void
core_off(struct xi *x)
{

	dc_off(x);
	wr(x, XI_DBUF_CTL, rd(x, XI_DBUF_CTL) & ~XI_DBUF_ON);
	(void)rd(x, XI_DBUF_CTL);
	x->hw.delay_us(x->hw.arg, 10);
	(void)cdclk_set(x, XI_CDCLK_337_308 | 46, 0);	/* 24 MHz, bypassed */
	wr(x, XI_PWR_WELL_CTL2, rd(x, XI_PWR_WELL_CTL2) & XI_PW_REQS &
	    ~XI_PW_REQ(XI_PW_1));
	x->hw.delay_us(x->hw.arg, 10);
}

/* Give the DMC its program, if it is to be had. */
static void
dmc_load(struct xi *x)
{
	struct xi_dmc *d = &x->dc.prog;
	char line[96];
	uint32_t i;

	if (x->hw.dmc == NULL) {
		x->dc.fault = "no DMC program (gpu-firmware-intel-kmod)";
		return;
	}
	x->dc.fault = xi_dmc_parse(x->hw.dmc, x->hw.dmc_len, 0, 0, d);
	if (x->dc.fault == NULL) {
		dc_write(x, 0);		/* whatever the firmware asked for */
		for (i = 0; i < d->words; i++)
			wr(x, XI_DMC_PROGRAM + i * 4, xi_dmc_word(d, i));
		for (i = 0; i < d->nmmio; i++)
			wr(x, d->addr[i], d->val[i]);
		wr(x, XI_DC_STATE_DEBUG, rd(x, XI_DC_STATE_DEBUG) |
		    XI_DC_MASK_CORES | XI_DC_MASK_MEMORY_UP);
		if (rd(x, XI_DMC_PROGRAM) != xi_dmc_word(d, 0) ||
		    rd(x, XI_DMC_PROGRAM + (d->words - 1) * 4) !=
		    xi_dmc_word(d, d->words - 1))
			x->dc.fault = "the DMC did not take its program";
		for (i = 0; i < d->nmmio && x->dc.fault == NULL; i++)
			if (rd(x, d->addr[i]) != d->val[i])
				x->dc.fault = "the DMC did not take its program";
	}
	if (x->dc.fault == NULL) {
		x->dc.loaded = true;
		snprintf(line, sizeof(line), "DMC program %u.%u: deep sleep "
		    "up to DC%u", d->major, d->minor, x->hw.dc >= 6 ? 6 : 5);
	} else {
		snprintf(line, sizeof(line), "DMC program: %s", x->dc.fault);
	}
	if (x->hw.log != NULL)
		x->hw.log(x->hw.arg, line);
}

/*
 * Power well 2 off: the firmware's request moves to ours, but for the
 * ones the panel needs, kept on. False if another requester keeps it.
 */
static bool
pw2_off(struct xi *x)
{
	const uint32_t keep = XI_PW_REQ(XI_PW_MISC_IO) | XI_PW_REQ(XI_PW_DDI_A_E);
	unsigned i;

	if (!x->dc.took) {
		x->dc.took = true;
		x->dc.bios = rd(x, XI_PWR_WELL_BIOS) & XI_PW_REQS;
		x->dc.drv = rd(x, XI_PWR_WELL_CTL2) & XI_PW_REQS;
		wr(x, XI_PWR_WELL_CTL2, (x->dc.drv | (x->dc.bios & keep)) &
		    ~XI_PW_REQ(XI_PW_2));
		wr(x, XI_PWR_WELL_BIOS, x->dc.bios & ~(keep | XI_PW_REQ(XI_PW_2)));
		for (i = 0; i < 20 && rd(x, XI_PWR_WELL_CTL2) & XI_PW2_ON; i++)
			x->hw.delay_us(x->hw.arg, 100);
	}
	return ((rd(x, XI_PWR_WELL_CTL2) & XI_PW2_ON) == 0);
}

/* The requests as the firmware left them, for whoever comes next. */
static void
pw2_restore(struct xi *x)
{
	unsigned i;

	if (!x->dc.took)
		return;
	x->dc.took = false;
	wr(x, XI_PWR_WELL_BIOS, x->dc.bios);
	wr(x, XI_PWR_WELL_CTL2, x->dc.drv);
	for (i = 0; i < 20 && (x->dc.bios | x->dc.drv) & XI_PW_REQ(XI_PW_2) &&
	    !(rd(x, XI_PWR_WELL_CTL2) & XI_PW2_ON); i++)
		x->hw.delay_us(x->hw.arg, 100);
}

static const char *
dc_blocker(struct xi *x)
{

	if (x->hw.dc == 0)
		return ("not asked for (hw.xdrm_intel.dc)");
	if (!x->showing)
		return ("the console's picture");
	if (x->asleep)
		return ("in the dark");
	if (x->shared)
		return ("a monitor is lit");
	if (!x->psr.on)
		return ("no panel self refresh");
	if (__atomic_load_n(&x->dc.gpu_hold, __ATOMIC_ACQUIRE))
		return ("the GPU is busy");
	/* Only now: until a client shows something, nothing changes. */
	if (!x->dc.tried) {
		x->dc.tried = true;
		dmc_load(x);
	}
	if (!x->dc.loaded)
		return (x->dc.fault);
	if (!pw2_off(x))
		return ("power well 2 is kept on");
	return (NULL);
}

/* After every change: may it sleep now? */
static void
dc_update(struct xi *x)
{
	const char *why = dc_blocker(x);

	if (why != NULL) {
		x->dc.why = why;
		dc_off(x);
		return;
	}
	if (x->dc.on)
		return;
	x->dc.why = NULL;
	wr(x, XI_CHICKEN_DCPR_1, rd(x, XI_CHICKEN_DCPR_1) | XI_ALT_DC_EXIT);
	dc_write(x, x->hw.dc >= 6 ? XI_DC_UPTO_DC6 : XI_DC_UPTO_DC5);
	x->dc.on = true;
}

#define DC_GPU_HOLD_NS	100000000u	/* Linux's too */

static void
dc_gpu_done(void *arg)
{
	struct xi *x = arg;

	__atomic_store_n(&x->dc.gpu_hold, false, __ATOMIC_RELEASE);
	xdrm_worker_kick(x->dc.gpu_worker);
}

static void
dc_gpu_look(void *arg)
{
	struct xi *x = arg;

	xdrm_lock_lock(x->dev->lock);
	dc_update(x);
	xdrm_lock_unlock(x->dev->lock);
}

void
xi_dc_gpu(struct xdrm_device *dev, bool awake)
{
	struct xi *x = dev != NULL ? dev->priv : NULL;

	if (x == NULL || x->dc.gpu_worker == NULL)
		return;
	xdrm_lock_lock(x->dc.gpu_lock);
	if (awake) {
		xdrm_timer_cancel(x->dc.gpu_timer);
		if (!x->dc.gpu_hold) {
			__atomic_store_n(&x->dc.gpu_hold, true,
			    __ATOMIC_RELEASE);
			xdrm_worker_kick(x->dc.gpu_worker);
		}
	} else if (x->dc.gpu_hold) {
		xdrm_timer_arm(x->dc.gpu_timer, xdrm_now_ns() + DC_GPU_HOLD_NS);
	}
	xdrm_lock_unlock(x->dc.gpu_lock);
}

static bool
dc_gpu_init(struct xi *x)
{

	x->dc.gpu_lock = xdrm_lock_create("xidcgpu", false);
	if (x->dc.gpu_lock == NULL)
		return (false);
	x->dc.gpu_timer = xdrm_timer_create(dc_gpu_done, x, x->dc.gpu_lock);
	if (x->dc.gpu_timer != NULL)
		x->dc.gpu_worker = xdrm_worker_create("xidcgpu", dc_gpu_look, x);
	return (x->dc.gpu_worker != NULL);
}

/* The GPU's are gone by now: nobody calls xi_dc_gpu(). */
static void
dc_gpu_fini(struct xi *x)
{

	if (x->dc.gpu_timer != NULL)		/* first: it kicks the worker */
		xdrm_timer_destroy(x->dc.gpu_timer);
	if (x->dc.gpu_worker != NULL)
		xdrm_worker_destroy(x->dc.gpu_worker);
	if (x->dc.gpu_lock != NULL)
		xdrm_lock_destroy(x->dc.gpu_lock);
	x->dc.gpu_worker = NULL;
}

void
xi_dc_status(struct xdrm_device *dev, char *buf, size_t len)
{
	struct xi *x = dev->priv;

	char now[64];

	xdrm_lock_lock(dev->lock);
	if (x->dc.on)
		snprintf(now, sizeof(now), "up to DC%u", x->hw.dc >= 6 ? 6 : 5);
	else
		snprintf(now, sizeof(now), "off: %s", x->dc.why != NULL ?
		    x->dc.why : x->hw.dc == 0 ? "not asked for (hw.xdrm_intel.dc)" :
		    "nothing shown yet");
	if (!x->dc.loaded)
		snprintf(buf, len, "%s", now);
	else
		snprintf(buf, len, "%s; DC5 %u times, DC6 %u times", now,
		    rd(x, XI_DMC_DC5_COUNT), rd(x, XI_DMC_DC6_COUNT));
	xdrm_lock_unlock(dev->lock);
}

void
xi_sound_status(struct xdrm_device *dev, char *buf, size_t len)
{
	struct xi *x = dev->priv;
	const struct xi_hdmi *h = &x->mon.h;
	unsigned t = h->pipe, i;
	size_t n;

	if (len == 0)
		return;
	xdrm_lock_lock(dev->lock);
	if (!x->mon.lit) {
		snprintf(buf, len, "no monitor is lit");
		xdrm_lock_unlock(dev->lock);
		return;
	}
	snprintf(buf, len, "DDI %c, transcoder %u, %u kHz, %s, sound description %u bytes:",
	    'A' + h->port, t, x->mon.mode.clock, h->sink.hdmi ? "HDMI" : "DVI",
	    h->sink.eld_len);
	n = strlen(buf);
	for (i = 0; i < h->sink.eld_len && i < 20 && n + 4 < len; i++, n += 3)
		snprintf(buf + n, len - n, " %02x", h->sink.eld[i]);
	snprintf(buf + n, len - n, "\npower wells %#x, clock control %#x (kept %#x), "
	    "pin %#x\nconfig %#x, M/CTS %#x, description control %#x, "
	    "transcoder %#x, infoframes %#x",
	    rd(x, XI_PWR_WELL_CTL2), rd(x, XI_AUD_FREQ), x->mon.aud_freq,
	    rd(x, XI_AUD_PIN), rd(x, XI_AUD_CFG(t)), rd(x, XI_AUD_M_CTS(t)),
	    rd(x, XI_AUD_ELD_CTL(t)), rd(x, XI_DDI_FUNC_CTL(t)), rd(x, XI_DIP_CTL(t)));
	xdrm_lock_unlock(dev->lock);
}

/* ── Monitors ────────────────────────────────────────────────────────── */

/* Under the device's lock. The south display is not to be asked while the
 * display may sleep. */
static void
ports_look(struct xi *x)
{
	char line[128];
	unsigned i;

	if (x->ports.n == 0)
		return;
	dc_off(x);
	if (xi_ports_look(&x->ports, xi_mon_asleep_at(&x->mon))) {
		for (i = 0; x->hw.log != NULL && i < x->ports.n; i++) {
			if (!x->ports.at[i].mon.plugged)
				continue;
			xi_ports_describe(&x->ports, i, line, sizeof(line));
			x->hw.log(x->hw.arg, line);
		}
		xi_mon_seen(&x->mon);
		x->plug.news = true;
	}
	dc_update(x);
}

/*
 * Asked every other second, not told by an interrupt: a socket with a bad
 * contact can't keep the machine busy that way.
 */
#define PLUG_NS		2000000000u

static void
plug_due(void *arg)
{
	struct xi *x = arg;

	xdrm_worker_kick(x->plug.worker);
}

static void
plug_arm(struct xi *x)
{

	if (x->plug.worker == NULL || x->ports.n == 0)
		return;
	xdrm_lock_lock(x->plug.lock);
	if (!x->plug.over)
		xdrm_timer_arm(x->plug.timer, xdrm_now_ns() + PLUG_NS);
	xdrm_lock_unlock(x->plug.lock);
}

static void
plug_look(void *arg)
{
	struct xi *x = arg;
	bool news = false;

	xdrm_lock_lock(x->dev->lock);
	if (x->dev->master != NULL && !x->out) {
		ports_look(x);
		news = x->plug.news;
		x->plug.news = false;
	}
	xdrm_lock_unlock(x->dev->lock);
	plug_arm(x);
	if (news)
		xdrm_tell_hotplug(x->dev);
}

static bool
plug_init(struct xi *x)
{

	x->plug.lock = xdrm_lock_create("xiplug", false);
	if (x->plug.lock == NULL)
		return (false);
	x->plug.timer = xdrm_timer_create(plug_due, x, x->plug.lock);
	if (x->plug.timer != NULL)
		x->plug.worker = xdrm_worker_create("xiplug", plug_look, x);
	return (x->plug.worker != NULL);
}

/* The timer kicks the worker, and the worker arms the timer: no more of that
 * first. */
static void
plug_fini(struct xi *x)
{

	if (x->plug.timer != NULL) {
		xdrm_lock_lock(x->plug.lock);
		x->plug.over = true;
		xdrm_timer_cancel(x->plug.timer);
		xdrm_lock_unlock(x->plug.lock);
		xdrm_timer_destroy(x->plug.timer);
	}
	if (x->plug.worker != NULL)
		xdrm_worker_destroy(x->plug.worker);
	if (x->plug.lock != NULL)
		xdrm_lock_destroy(x->plug.lock);
}

/* A program asks what is connected. */
static void
xi_probe(struct xdrm_device *dev, struct xdrm_connector *c)
{
	struct xi *x = dev->priv;

	if (c->type == DRM_MODE_CONNECTOR_HDMIA)
		ports_look(x);
}

void
xi_ports_status(struct xdrm_device *dev, char *buf, size_t len)
{
	struct xi *x = dev->priv;
	unsigned i;
	size_t n = 0;

	if (len == 0)
		return;
	xdrm_lock_lock(dev->lock);
	ports_look(x);
	snprintf(buf, len, "%s", x->ports.n == 0 ? "none known" : "");
	for (i = 0; i < x->ports.n && n + 1 < len; i++) {
		if (i > 0)
			buf[n++] = '\n';
		xi_ports_describe(&x->ports, i, buf + n, len - n);
		n += strlen(buf + n);
	}
	xdrm_lock_unlock(dev->lock);
}

/*
 * With nothing new for some frames the panel shows its own copy of the
 * picture, and the link and the display's memory reads rest. Anything new
 * ends it: a flip or a cursor move, through CURSURFLIVE (other register
 * writes are masked, as Linux does on gen9). As Linux's intel_psr.c sets
 * it up for gen9, with its safest wake-up times: there is no VBT here.
 */
static const char *
psr_blocker(struct xi *x)
{
	uint64_t vblank_ps;

	if (!x->hw.psr)
		return ("turned off (hw.xdrm_intel.psr=0)");
	if (!x->psr.can)
		return ("the panel cannot");
	if (x->p.trans != XI_TRANS_EDP || x->p.interlaced)
		return ("not the eDP panel");
	/*
	 * Not beside a monitor: the panel's pipe has half the buffer then, and
	 * the panel showed noise with a television lit (most likely this).
	 */
	if (x->shared)
		return ("a monitor is lit");
	/* Workaround 1136: not while any watermark level is off. */
	if (!x->lat_ok || x->wm_levels != XI_WM_NLEVELS ||
	    (x->cursor != NULL && x->cur_levels != XI_WM_NLEVELS))
		return ("watermark levels are off");
	/* It sets up in vblank, and memory must wake in it with room to fill. */
	vblank_ps = (uint64_t)(x->p.vtotal - x->p.vdisplay) * x->line_ps;
	if ((uint64_t)x->psr.setup_us * 1000000 > vblank_ps - x->line_ps)
		return ("vblank too short for the panel");
	if ((uint64_t)x->lat[XI_WM_NLEVELS - 1] * 1000000 +
	    16 * x->line_ps > vblank_ps)
		return ("vblank too short for memory");
	return (NULL);
}

/* Something new to show: out of self refresh. */
static void
psr_poke(struct xi *x)
{

	if (x->psr.on)
		wr(x, XI_CURSURFLIVE(x->pipe), 0);
}

static void
psr_on(struct xi *x)
{
	struct xi_aux aux;
	unsigned idle = x->psr.sync + 1 > 6 ? x->psr.sync + 1 : 6;

	if (x->psr.on || (x->psr.why = psr_blocker(x)) != NULL)
		return;
	/* (The DMC sleeps only in PSR: the AUX channel is there now.) */
	xi_aux_init(&aux, &x->hw, 0);
	if (xdrm_dp_psr_enable(&aux.dp) != 0) {
		x->psr.why = "the panel did not take it";
		return;
	}
	wr(x, XI_PSR_DEBUG, XI_PSR_MASK_HPD | XI_PSR_MASK_MEMUP |
	    XI_PSR_MASK_LPSP | XI_PSR_MASK_MAX_SLEEP | XI_PSR_MASK_REG_WRITE);
	wr(x, XI_PSR_CTL(XI_TRANS_EDP), (rd(x, XI_PSR_CTL(XI_TRANS_EDP)) & XI_PSR_RESTORE_CTX) |
	    XI_PSR_ENABLE | XI_PSR_MAX_SLEEP(0x1f) | XI_PSR_TP1_2500US |
	    XI_PSR_TP2_2500US | XI_PSR_CRC | XI_PSR_IDLE_FRAMES(idle > 15 ?
	    15 : idle));
	x->psr.on = true;
}

static void
psr_off(struct xi *x)
{
	struct xi_aux aux;
	int i;

	if (!x->psr.on)
		return;
	dc_off(x);
	x->psr.on = false;
	wr(x, XI_PSR_CTL(XI_TRANS_EDP), rd(x, XI_PSR_CTL(XI_TRANS_EDP)) & ~XI_PSR_ENABLE);
	/* Until the link is back and the source shows frames again. */
	for (i = 0; i < 200 && XI_PSR_STATE(rd(x, XI_PSR_STATUS)) != 0; i++)
		x->hw.delay_us(x->hw.arg, 1000);
	xi_aux_init(&aux, &x->hw, 0);
	xdrm_dp_psr_disable(&aux.dp);
}

void
xi_psr_status(struct xdrm_device *dev, char *buf, size_t len)
{
	struct xi *x = dev->priv;

	xdrm_lock_lock(dev->lock);
	if (x->psr.on)
		snprintf(buf, len, "on, state %u, %u in self refresh",
		    XI_PSR_STATE(rd(x, XI_PSR_STATUS)),
		    rd(x, XI_PSR_PERF_CNT) & 0xffffff);
	else
		snprintf(buf, len, "off: %s", x->psr.why != NULL ? x->psr.why :
		    (x->psr.why = psr_blocker(x)) != NULL ? x->psr.why :
		    "nothing shown yet");
	xdrm_lock_unlock(dev->lock);
}

static void
xi_dirty(struct xdrm_device *dev, struct xdrm_framebuffer *fb,
    const struct drm_clip_rect *clips, unsigned n)
{
	struct xi *x = dev->priv;

	(void)fb;
	(void)clips;
	(void)n;
	psr_poke(x);		/* (dev->lock held) */
}

/* In the dark: stop everything behind the light too. */
static void
sleep_panel(struct xi *x, bool wait)
{

	if (!x->link_ours || x->asleep)
		return;
	hide_cursor(x);
	wr(x, XI_PLANE_CTL(x->pipe), 0);
	wr(x, XI_PLANE_SURF(x->pipe), 0);
	wait_frame(x);
	x->asleep = true;
	xi_link_off(&x->link, wait);
}

/* The planes are off then. */
static void
wake_panel(struct xi *x)
{

	if (!x->asleep)
		return;
	x->asleep = false;
	(void)xi_link_on(&x->link);
}

/* The plane on the picture the firmware left, as it had it. */
static void
plane_firmware(struct xi *x)
{
	unsigned pipe = x->pipe;

	if (x->hw.fw_fb != NULL)
		memset(x->hw.fw_fb, 0, x->hw.fw_fb_size);
	if (x->p.fit) {
		early_in_frame(x);
		scaler_on(x);
	}
	wr(x, XI_PLANE_STRIDE(pipe), x->fw.stride);
	wr(x, XI_PLANE_POS(pipe), x->fw.pos);
	wr(x, XI_PLANE_SIZE(pipe), x->fw.size);
	wr(x, XI_PLANE_OFFSET(pipe), x->fw.offset);
	wr(x, XI_PLANE_CTL(pipe), x->fw.ctl);
	if (x->lat_ok)
		plane_watermarks(x, DRM_FORMAT_MOD_LINEAR);
	wr(x, XI_PLANE_SURF(pipe), x->fw.surf);
}

/*
 * ...and on the console's own: linear XRGB8888, the size of the panel. (The
 * format is the firmware's: xi_takeover_blocker takes only 8888.)
 */
static void
plane_console(struct xi *x)
{
	unsigned pipe = x->pipe;

	wr(x, XI_PLANE_STRIDE(pipe), x->con.stride /
	    xi_stride_unit(DRM_FORMAT_MOD_LINEAR));
	wr(x, XI_PLANE_POS(pipe), 0);
	wr(x, XI_PLANE_SIZE(pipe), (x->p.vdisplay - 1) << 16 |
	    (x->p.hdisplay - 1));
	wr(x, XI_PLANE_OFFSET(pipe), 0);
	wr(x, XI_PLANE_CTL(pipe), x->fw.ctl &
	    ~(XI_PLANE_RGBX | XI_PLANE_TILING_MASK));
	wr(x, XI_PLANE_SURF(pipe), CON_BASE);
}

/* Back to the console's picture: its own, or the firmware's. */
static void
show_console(struct xi *x)
{
	unsigned i;

	if (!x->showing)
		return;
	psr_off(x);		/* the console writes to its picture */
	x->showing = false;
	wake_panel(x);
	hide_cursor(x);
	if (x->con.on) {
		if (x->lat_ok)
			plane_watermarks(x, DRM_FORMAT_MOD_LINEAR);
		else if (x->p.fit && !x->wm_ready)
			raise_watermark(x);
		if (x->p.fit) {
			early_in_frame(x);
			scaler_off(x);
		}
		plane_console(x);
	} else
		plane_firmware(x);
	/* Our buffers may be freed once nothing reads them any more. */
	wait_frame(x);
	for (i = 0; i < XI_SURF_SLOTS; i++)
		xi_slot_clear(&x->surf[i]);
	for (i = 0; i < XI_CUR_SLOTS; i++)
		xi_slot_clear(&x->cur[i]);
	light_on(x);
	dc_update(x);		/* to say why not */
	if (x->hw.console_restore != NULL)
		x->hw.console_restore(x->hw.arg);
}

/* ── Next to a monitor ───────────────────────────────────────────────── */

/*
 * The display buffer is one, for all pipes. Where the panel's plane and
 * cursor end, or 0 if it has all of it.
 */
static uint32_t
buffer_end(struct xi *x)
{
	uint32_t p = XI_BUF_END(rd(x, XI_PLANE_BUF_CFG(x->pipe)));
	uint32_t c = XI_BUF_END(rd(x, XI_CUR_BUF_CFG(x->pipe)));

	if (c > p)
		p = c;
	return (p < XI_BUF_BLOCKS / 2 ? p : 0);
}

/* The plane's blocks as they now are, with watermarks for them; taken up at
 * the next vblank. */
static void
plane_buffer(struct xi *x, uint32_t cfg)
{

	wr(x, XI_PLANE_BUF_CFG(x->pipe), cfg);
	plane_watermarks(x, x->wm_set ? x->wm_mod : DRM_FORMAT_MOD_LINEAR);
	if (x->asleep)
		return;			/* (with the plane, on waking) */
	wr(x, XI_PLANE_SURF(x->pipe), rd(x, XI_PLANE_SURF(x->pipe)));
	wait_frame(x);
}

/*
 * The monitor's planes get the second half of the panel's plane's blocks (or
 * the half that the firmware left over). The panel has to have let go of
 * them first.
 */
static void
mon_on(struct xi *x)
{
	uint32_t p, first, last;
	const char *why;
	char line[128], sound[40] = "";

	dc_off(x);
	psr_off(x);
	if (x->cursor != NULL && !x->cursor_ready)
		cursor_make_space(x);
	x->shared = true;
	p = rd(x, XI_PLANE_BUF_CFG(x->pipe));
	if (buffer_end(x) != 0) {
		x->whole = 0;
		first = XI_BUF_BLOCKS / 2;
		last = XI_BUF_BLOCKS - 1;
	} else {
		x->whole = p;
		last = XI_BUF_END(p);
		first = XI_BUF_START(p) + (last - XI_BUF_START(p) + 1) / 2;
		plane_buffer(x, XI_BUF_CFG(XI_BUF_START(p), first - 1));
	}
	why = xi_mon_on(&x->mon, first, last);
	if (x->hw.log == NULL)
		return;
	/* With sound: the clock control put back, or that there was none. */
	if (why == NULL && x->mon.h.sink.hdmi && x->mon.h.sink.eld_len != 0)
		snprintf(sound, sizeof(sound), ", sound (clock control %#x)",
		    x->mon.aud_freq);
	snprintf(line, sizeof(line), "monitor on DDI %c: %s%ux%u at %u Hz%s%s%s",
	    'A' + x->mon.h.port, why != NULL ? "not lit, " : "",
	    x->mon.mode.hdisplay, x->mon.mode.vdisplay, x->mon.mode.vrefresh,
	    why != NULL ? ": " : "", why != NULL ? why : "", sound);
	x->hw.log(x->hw.arg, line);
}

/* The panel has it all again. */
static void
mon_off(struct xi *x)
{

	if (!x->shared)
		return;
	xi_mon_off(&x->mon);
	if (x->whole != 0)
		plane_buffer(x, x->whole);
	x->whole = 0;
	x->shared = false;
}

/* st: what changed, or NULL for all of it. */
static void
mon_show(struct xi *x, const struct xdrm_atomic_state *st)
{

	if (!xi_mon_wanted(&x->mon))
		return;
	if (st != NULL && st->crtcs[x->mon.crtc->index] != NULL &&
	    (st->crtcs[x->mon.crtc->index]->mode_changed ||
	    st->crtcs[x->mon.crtc->index]->active_changed))
		x->mon.failed = false;		/* asked again */
	if (!x->mon.lit && !x->mon.failed) {
		mon_on(x);
		if (!x->mon.lit)
			mon_off(x);
		st = NULL;
	}
	xi_mon_show(&x->mon, st);
}

/* ── The console's own picture ───────────────────────────────────────── */

int
xi_console_make(struct xdrm_device *dev, struct xi_console *c)
{
	struct xi *x = dev->priv;
	uint32_t stride = (x->p.hdisplay * 4 + 63) & ~63u;
	size_t size = ((size_t)stride * x->p.vdisplay + 4095) & ~(size_t)4095;

	if (x->con.mem != NULL)
		return (EBUSY);
	if (size > CON_SIZE)
		return (E2BIG);
	/* Write-combining: the display does not see the caches. */
	x->con.mem = xdrm_mem_alloc(size, true, &c->vaddr);
	if (x->con.mem == NULL)
		return (ENOMEM);
	x->con.pages = size / 4096;
	x->con.stride = stride;
	c->width = x->p.hdisplay;
	c->height = x->p.vdisplay;
	c->stride = stride;
	xdrm_lock_lock(dev->lock);
	con_map(x);
	xdrm_lock_unlock(dev->lock);
	return (0);
}

/* A program that has the screen keeps it; else the picture changes now. */
void
xi_console_use(struct xdrm_device *dev, bool on)
{
	struct xi *x = dev->priv;

	xdrm_lock_lock(dev->lock);
	if (x->con.mem != NULL && x->con.on != on) {
		x->con.on = on;
		if (!x->showing) {
			x->showing = true;	/* (show_console does only from ours) */
			show_console(x);
		}
	}
	xdrm_lock_unlock(dev->lock);
}

void
xi_console_free(struct xdrm_device *dev, bool keep)
{
	struct xi *x = dev->priv;

	xi_console_use(dev, false);
	xdrm_lock_lock(dev->lock);
	if (x->con.mem != NULL && !keep) {
		con_unmap(x);
		xdrm_mem_free(x->con.mem);
	}
	x->con.mem = NULL;
	x->con.pages = 0;
	xdrm_lock_unlock(dev->lock);
}

/*
 * show_console, for when nothing else runs. What that does by waiting or by
 * asking the panel is left out: it is harmless without, as the driver does
 * not come back from here. The panel is not told that self refresh is over:
 * it shows what the link brings it once the display sends frames again. Nor
 * is there scaling to undo: only the firmware's picture is ever scaled, and
 * the program's (x->showing) has ended that.
 */
void
xi_console_crash(struct xdrm_device *dev)
{
	struct xi *x = dev->priv;
	const uint32_t psr = XI_PSR_CTL(XI_TRANS_EDP);

	if (!x->con.on || !x->showing || x->asleep || x->light.off ||
	    x->con.crashed)
		return;
	x->con.crashed = true;		/* first: a fault here comes back */
	/* No more deep sleep. (dc_write reads back, 100 times at most.) */
	if (x->dc.on)
		dc_write(x, 0);
	hide_cursor(x);
	if (x->lat_ok)
		plane_watermarks(x, DRM_FORMAT_MOD_LINEAR);
	plane_console(x);
	if (x->psr.on) {
		psr_poke(x);
		wr(x, psr, rd(x, psr) & ~XI_PSR_ENABLE);
	}
}

/* ── Driver hooks ────────────────────────────────────────────────────── */

static int
xi_fb_check(struct xdrm_device *dev, const struct drm_mode_fb_cmd2 *r,
    const struct xdrm_gem *g)
{
	uint64_t mod = r->modifier[0];
	uint32_t rows = xi_tile_rows(mod);

	(void)dev;
	if (r->offsets[0] != 0 || r->pitches[0] % xi_stride_unit(mod) != 0 ||
	    r->pitches[0] > 32768 ||
	    (uint64_t)r->pitches[0] * ((r->height + rows - 1) / rows * rows) >
	    g->size)
		return (EINVAL);
	return (0);
}

static int
xi_check(struct xdrm_device *dev, struct xdrm_atomic_state *st)
{
	struct xi *x = dev->priv;
	const struct xdrm_crtc_state *cs = st->crtcs[x->crtc->index] ?
	    st->crtcs[x->crtc->index] :
	    x->crtc->state;
	const struct xdrm_plane_state *p = st->planes[x->primary->index] ?
	    st->planes[x->primary->index] : x->primary->state;
	const struct xdrm_plane_state *c;
	uint32_t blocks = plane_buf_blocks(x);

	if (xi_mon_check(&x->mon, st) != 0)
		return (EINVAL);
	if (st->crtcs[x->crtc->index] == NULL &&
	    st->planes[x->primary->index] == NULL && (x->cursor == NULL ||
	    st->planes[x->cursor->index] == NULL) && !xi_mon_in(&x->mon, st))
		return (0);
	/* The one mode. */
	if (cs->enable && (cs->mode.hdisplay != x->p.hdisplay ||
	    cs->mode.vdisplay != x->p.vdisplay))
		return (EINVAL);
	if (cs->active && !xi_covers(p, x->p.hdisplay, x->p.vdisplay))
		return (EINVAL);
	if (p->fb != NULL && !xi_picture_ok(p))
		return (EINVAL);
	if (p->fb != NULL && p->fb->modifier != DRM_FORMAT_MOD_LINEAR) {
		uint32_t lines, per_line = (x->p.hdisplay * 4 + 511) / 512;

		/* (Always so that a monitor could be lit beside it.) */
		if (x->mon.crtc != NULL && !x->shared && buffer_end(x) == 0)
			blocks /= 2;

		/* Its watermark and a line more must fit in the buffer. */
		if (x->lat_ok) {
			uint32_t b = wm0_blocks(x, p->fb->modifier);

			if (b == 0 || b + per_line > blocks)
				return (EINVAL);
		} else if (tiled_wm_blocks(x, p->fb->modifier, &lines) +
		    per_line > blocks)
			return (EINVAL);
	}
	if (x->cursor != NULL) {
		c = st->planes[x->cursor->index] ?
		    st->planes[x->cursor->index] : x->cursor->state;
		if (c->fb != NULL && !xi_cursor_ok(c))
			return (EINVAL);
	}
	return (0);
}

/* The panel's part of an update. */
/* The firmware's pictures on monitors go dark: their pipe, port and clock
 * (not DPLL0, the panel's), so ours can light them as it lights any. */
static void
fw_others_off(struct xi *x)
{
	struct xi_hdmi h;
	char line[80];
	unsigned i;

	for (i = 0; i < x->fw_others; i++) {
		h = (struct xi_hdmi){ .pipe = x->fw_other[i].trans,
		    .port = x->fw_other[i].port, .level = -1 };
		h.pll = rd(x, XI_DPLL_CTRL2) >> (h.port * 3 + 1) & 3;
		wr(x, XI_PLANE_CTL(x->fw_other[i].pipe), 0);
		wr(x, XI_PLANE_SURF(x->fw_other[i].pipe), 0);
		(void)xi_hdmi_off(&x->hw, &h);
		if (x->hw.log != NULL) {
			snprintf(line, sizeof(line), "the firmware's picture on "
			    "DDI %c: dark, for the desktop to light", 'A' + h.port);
			x->hw.log(x->hw.arg, line);
		}
	}
	x->fw_others = 0;
}

static void
panel_show(struct xi *x, const struct xdrm_atomic_state *st)
{
	const struct xdrm_crtc_state *cs = x->crtc->state;
	bool first, all;

	if (cs->enable && !cs->active && x->showing && x->light.ours) {
		psr_off(x);
		light_off(x);
		sleep_panel(x, false);		/* (dark: not waited for) */
		dc_update(x);
		return;
	}
	if (!cs->active) {
		show_console(x);
		return;
	}
	first = !x->showing;
	if (first)
		fw_others_off(x);
	psr_poke(x);		/* waking takes a while: start now */
	count_underruns(x);
	watch_underruns(x);
	/* What changed in the dark was not shown. */
	all = first || x->light.off || st == NULL;
	x->showing = true;
	wake_panel(x);
	if (first && x->p.fit && !x->wm_ready && !x->lat_ok)
		raise_watermark(x);
	if (first && x->cursor != NULL && !x->cursor_ready)
		cursor_make_space(x);
	if (all || st->planes[x->primary->index] != NULL)
		show_primary(x, x->primary->state, first);
	if (x->cursor != NULL &&
	    (all || st->planes[x->cursor->index] != NULL))
		show_cursor(x);
	if (x->light.off) {
		wait_frame(x);
		light_on(x);
	}
	/* What it shows now, the hardware needs told of; and PSR may change. */
	psr_poke(x);
	if (psr_blocker(x) != NULL)
		psr_off(x);
	else
		psr_on(x);
	dc_update(x);
}

/* st: what changed, or NULL for all of it. */
static void
show(struct xdrm_device *dev, const struct xdrm_atomic_state *st)
{
	struct xi *x = dev->priv;

	if (dev->master == NULL)
		return;		/* the screen is the console's */
	if (xi_mon_stale(&x->mon))
		mon_off(x);
	if (st == NULL || st->crtcs[x->crtc->index] != NULL ||
	    st->planes[x->primary->index] != NULL || (x->cursor != NULL &&
	    st->planes[x->cursor->index] != NULL) || !xi_mon_in(&x->mon, st))
		panel_show(x, st);
	if (xi_mon_in(&x->mon, st)) {
		mon_show(x, st);
		dc_update(x);
	}
}

/* ── Suspend and resume ──────────────────────────────────────────────── */

/* What resume cannot bring back, or NULL. */
static const char *
resume_blocker(const struct xi *x)
{

	if (!x->link_ours)
		return ("the link is not ours to start (hw.xdrm_intel.panel_off)");
	if (!x->light.ours)
		return ("the backlight is not ours to light");
	return (NULL);
}

/* The power wells as they were: the firmware's requests, or ours for them. */
static bool
wells_back(struct xi *x)
{
	const uint32_t keep = XI_PW_REQ(XI_PW_MISC_IO) | XI_PW_REQ(XI_PW_DDI_A_E);
	uint32_t bios, drv, want;

	if (x->dc.took) {
		bios = x->dc.bios & ~(keep | XI_PW_REQ(XI_PW_2));
		drv = (x->dc.drv | (x->dc.bios & keep)) & ~XI_PW_REQ(XI_PW_2);
	} else {
		bios = recorded(x, XI_PWR_WELL_BIOS) & XI_PW_REQS;
		drv = recorded(x, XI_PWR_WELL_CTL2) & XI_PW_REQS;
	}
	wr(x, XI_PWR_WELL_BIOS, bios);
	wr(x, XI_PWR_WELL_CTL2, (rd(x, XI_PWR_WELL_CTL2) & XI_PW_REQS) | drv);
	want = ((bios | drv) & XI_PW_REQS) >> 1;
	return (wait_bits(x, XI_PWR_WELL_CTL2, want, want, 1000));
}

/*
 * The panel's and pipe's registers as the firmware set them, but those the
 * core brought back, the power wells, and what the link turns on itself
 * (port buffer, transcoder function, TRANSCONF): xi_link_on does that.
 */
static void
replay(struct xi *x)
{
	const uint32_t skip[] = {
		XI_NDE_RSTWRN_OPT, XI_LCPLL1_CTL, XI_DPLL_CTRL1, XI_CDCLK_CTL,
		XI_DBUF_CTL, XI_PWR_WELL_BIOS, XI_PWR_WELL_CTL2,
		XI_DDI_BUF_CTL(x->p.port), XI_DDI_FUNC_CTL(x->p.trans),
		XI_TRANSCONF(x->p.trans),
	};
	unsigned i, j;
	uint32_t reg, val;

	for (i = 0; i < x->rec.n; i++) {
		reg = x->rec.reg[i];
		val = x->rec.val[i];
		for (j = 0; j < sizeof(skip) / sizeof(skip[0]); j++)
			if (skip[j] == reg)
				break;
		if (j < sizeof(skip) / sizeof(skip[0]) || val == 0)
			continue;	/* (zero: as power loss left it) */
		if (reg == XI_PWM_CTL1)
			val &= ~XI_PWM_ENABLE;	/* light_on, in its turn */
		wr(x, reg, val);
	}
}

/*
 * The display about to lose its power: planes, light and link off, the
 * panel's power too, as the dark does; then the display core.
 */
int
xi_display_suspend(struct xdrm_device *dev)
{
	struct xi *x = dev->priv;
	const char *why;
	char line[96];

	xdrm_lock_lock(dev->lock);
	why = resume_blocker(x);
	if (why == NULL) {
		dc_off(x);
		mon_off(x);
		psr_off(x);
		light_off(x);
		sleep_panel(x, true);		/* (the power goes next) */
		core_off(x);
		x->out = true;
	}
	xdrm_lock_unlock(dev->lock);
	if (why == NULL)
		return (0);
	snprintf(line, sizeof(line), "suspend: %s", why);
	if (x->hw.log != NULL)
		x->hw.log(x->hw.arg, line);
	return (EOPNOTSUPP);
}

/*
 * The display had no power: the core, the firmware's registers, then the
 * picture, as on taking over. What the driver knew of the hardware's state
 * is gone with it.
 */
int
xi_display_resume(struct xdrm_device *dev)
{
	struct xi *x = dev->priv;
	const char *why;
	char line[96];
	bool ours;

	xdrm_lock_lock(dev->lock);
	why = resume_blocker(x);
	if (why == NULL)
		why = core_on(x);
	if (why == NULL && !wells_back(x))
		why = "the panel's power wells do not come on";
	if (why == NULL) {
		x->out = false;
		replay(x);
		xi_slots_back(&x->hw, x->surf, XI_SURF_SLOTS, SLOTS_BASE, XI_SURF_SLOT_SIZE);
		xi_slots_back(&x->hw, x->cur, XI_CUR_SLOTS, CUR_BASE, XI_CUR_SLOT_SIZE);
		fw_ptes_back(x);
		if (x->con.mem != NULL)
			con_map(x);
		/* (Suspend left PSR, the light and cursor off, the panel
		 * asleep.) */
		x->watching = false;	/* (the replay put the firmware's IMR back) */
		x->cursor_ready = false;
		x->wm_set = false;
		x->wm_ready = false;
		/* A monitor may have come or gone. (It is lit by show.) */
		if (x->ports.n > 0) {
			xi_ports_start(&x->ports);
			ports_look(x);
			x->mon.failed = false;
		}
		ours = x->showing;
		x->showing = !ours;	/* (show_console does only from ours) */
		if (ours)
			show(dev, NULL);
		else
			show_console(x);
	}
	xdrm_lock_unlock(dev->lock);
	if (why == NULL)
		return (0);
	snprintf(line, sizeof(line), "resume: %s", why);
	if (x->hw.log != NULL)
		x->hw.log(x->hw.arg, line);
	return (EIO);
}

static void
xi_commit(struct xdrm_device *dev, struct xdrm_atomic_state *st)
{

	show(dev, st);
}

/* Without a master nobody draws: on a VT switch, say. */
/* Nobody has the screen: the console's. */
static void
console_back(struct xi *x)
{

	dc_off(x);
	mon_off(x);
	show_console(x);
	dc_update(x);
}

#define CONSOLE_WAIT_NS	400000000u	/* (a switch to a text console feels it) */

static void
back_due(void *arg)
{
	struct xi *x = arg;

	xdrm_worker_kick(x->back.worker);
}

static void
back_look(void *arg)
{
	struct xi *x = arg;

	xdrm_lock_lock(x->dev->lock);
	/* (One opening the device with nobody there has it, unannounced.) */
	if (x->back.due && x->dev->master == NULL && !x->out)
		console_back(x);
	x->back.due = false;
	xdrm_lock_unlock(x->dev->lock);
}

static bool
back_init(struct xi *x)
{

	x->back.lock = xdrm_lock_create("xicon", false);
	if (x->back.lock == NULL)
		return (false);
	x->back.timer = xdrm_timer_create(back_due, x, x->back.lock);
	if (x->back.timer != NULL)
		x->back.worker = xdrm_worker_create("xicon", back_look, x);
	return (x->back.worker != NULL);
}

static void
back_fini(struct xi *x)
{

	if (x->back.timer != NULL) {
		xdrm_lock_lock(x->back.lock);
		x->back.over = true;
		xdrm_timer_cancel(x->back.timer);
		xdrm_lock_unlock(x->back.lock);
		xdrm_timer_destroy(x->back.timer);
	}
	if (x->back.worker != NULL)
		xdrm_worker_destroy(x->back.worker);
	if (x->back.lock != NULL)
		xdrm_lock_destroy(x->back.lock);
}

static void
xi_master(struct xdrm_device *dev, bool there)
{
	struct xi *x = dev->priv;

	x->back.due = !there;
	if (there) {
		show(dev, NULL);
		return;
	}
	if (x->back.worker == NULL) {
		console_back(x);
		return;
	}
	xdrm_lock_lock(x->back.lock);
	if (!x->back.over)
		xdrm_timer_arm(x->back.timer, xdrm_now_ns() + CONSOLE_WAIT_NS);
	xdrm_lock_unlock(x->back.lock);
}

static void
xi_release(struct xdrm_device *dev)
{
	struct xi *x = dev->priv;

	if (x != NULL) {
		plug_fini(x);
		back_fini(x);
		dc_gpu_fini(x);
		dc_off(x);
		mon_off(x);
		show_console(x);
		dc_off(x);
		pw2_restore(x);
		if (x->watching)
			wr(x, XI_DE_PIPE_IMR(x->pipe), x->fw_imr);
		xdrm_free(x->fw_ptes);
		xdrm_free(x);
	}
}

static const struct xdrm_driver xi_driver = {
	.name = "xdrm_intel",
	.desc = "FreeBSD-X Intel display driver",
	.date = "20261210",
	.major = 1,
	.minor = 0,
	.patchlevel = 0,
	.probe = xi_probe,
	.fb_check = xi_fb_check,
	.atomic_check = xi_check,
	.atomic_commit = xi_commit,
	.master_changed = xi_master,
	.vblank_elapsed = xi_vblank_elapsed,
	.dirty = xi_dirty,
	.brightness = xi_brightness,
	.set_brightness = xi_set_brightness,
	.release = xi_release,
};

/* ── Setting up ──────────────────────────────────────────────────────── */

static void
fill_mode(struct drm_mode_modeinfo *m, const struct xi_pipe *p)
{

	xdrm_mode_simple(m, p->hdisplay, p->vdisplay,
	    (p->refresh_mhz + 500) / 1000);
	m->clock = p->dotclock_khz;
	m->hsync_start = (uint16_t)p->hsync_start;
	m->hsync_end = (uint16_t)p->hsync_end;
	m->htotal = (uint16_t)p->htotal;
	m->vsync_start = (uint16_t)p->vsync_start;
	m->vsync_end = (uint16_t)p->vsync_end;
	m->vtotal = (uint16_t)p->vtotal;
}

/*
 * Ask the panel what it is. Nothing here is needed to show a picture: a
 * panel that does not answer is just nameless.
 */
static void
ask_panel(struct xi *x, struct xdrm_device *dev, struct xdrm_connector *conn)
{
	uint8_t edid[256], caps[3], link[2];
	char name[24] = "unknown", line[128];
	struct xi_aux aux;
	size_t len;

	if (x->p.trans != XI_TRANS_EDP ||	/* always on port A */
	    (rd(x, XI_PP_STATUS) & XI_PP_ON) == 0)
		return;
	xi_aux_init(&aux, &x->hw, 0);
	if (xi_dpcd_read(&aux, XDRM_DPCD_REV, caps, sizeof(caps)) != 0 ||
	    xi_dpcd_read(&aux, XDRM_DPCD_LINK_BW, link, sizeof(link)) != 0) {
		if (x->hw.log != NULL)
			x->hw.log(x->hw.arg, "the panel does not answer");
		return;
	}
	{
		struct xdrm_dp_psr psr;

		if (xdrm_dp_psr_read(&aux.dp, &psr) == 0 && psr.can) {
			x->psr.can = true;
			x->psr.setup_us = psr.setup_us;
			x->psr.sync = psr.sync_frames;
		}
	}
	len = xdrm_dp_edid_read(&aux.dp, edid, sizeof(edid));
	if (len > 0) {
		xdrm_edid_name(edid, name, sizeof(name));
		(void)xdrm_connector_set_edid(dev, conn, edid, len);
	}
	/* A panel may instead pick its rate from a table: shown as 0. */
	snprintf(line, sizeof(line), "panel %s, %ux%u mm, DP %u.%u, "
	    "link %u of %u lanes at %u of %u MHz, %s", name, conn->mm_width,
	    conn->mm_height, caps[0] >> 4, caps[0] & 15, link[1] & 31,
	    caps[2] & 31, link[0] * 270u, caps[1] * 270u,
	    x->psr.can ? "self refresh" : "no self refresh");
	if (x->hw.log != NULL)
		x->hw.log(x->hw.arg, line);
}

/* A monitor the firmware lit that ours can take dark: HDMI or DVI, on B-D. */
static bool
other_monitor(const struct xi_pipe *p)
{

	return (p->trans < XI_PIPES && p->port >= 1 && p->port <= 3 &&
	    (p->mode == XI_DDI_MODE_HDMI || p->mode == XI_DDI_MODE_DVI));
}

int
xi_create(const struct xi_hw *hw, struct xdrm_device **out, const char **why)
{
	struct xdrm_device *dev;
	struct xdrm_encoder *enc;
	struct xdrm_connector *conn;
	struct xi_state st;
	struct xi *x;
	unsigned i, n = 0, pipe = 0;
	bool edp;
	int error;

	*why = NULL;
	xi_readout(hw->rd, hw->arg, &st);
	for (i = 0; i < XI_PIPES; i++)
		if (st.pipe[i].active) {
			pipe = i;
			n++;
		}
	/* The panel's and HDMI monitors' (the laptop started with one plugged
	 * in): the panel's is ours; the others are only noted here, as nothing
	 * changes until a client asks. (A DisplayPort one is still refused.) */
	if (n > 1) {
		unsigned panels = 0, others = 0;

		for (i = 0; i < XI_PIPES; i++)
			if (!st.pipe[i].active)
				continue;
			else if (st.pipe[i].trans == XI_TRANS_EDP) {
				pipe = i;
				panels++;
			} else if (other_monitor(&st.pipe[i]))
				others++;
		if (panels == 1 && panels + others == n)
			n = 1;
	}
	if (n == 0)
		*why = "no screen is on";
	else if (n > 1)
		*why = "more than one screen is on";
	else if ((*why = xi_takeover_blocker(&st.pipe[pipe])) == NULL &&
	    hw->ggtt_size < SLOTS_END)
		*why = "the GGTT is too small";
	else if (*why == NULL && st.pipe[pipe].ggtt >= SLOTS_BASE)
		*why = "the firmware's framebuffer is in our way";
	if (*why != NULL)
		return (ENODEV);

	x = xdrm_zalloc(sizeof(*x));
	if (x == NULL)
		return (ENOMEM);
	x->hw = *hw;
	x->p = st.pipe[pipe];
	x->pipe = pipe;
	for (i = 0; i < XI_PIPES; i++)
		if (i != pipe && st.pipe[i].active && other_monitor(&st.pipe[i])) {
			x->fw_other[x->fw_others].pipe = i;
			x->fw_other[x->fw_others].trans = st.pipe[i].trans;
			x->fw_other[x->fw_others++].port = st.pipe[i].port;
		}
	xi_record_take(hw->rd, hw->arg, &x->p, pipe, &x->rec);
	x->line_ps = (uint64_t)x->p.htotal * 1000000000ull / x->p.dotclock_khz;
	read_latency(x);
	x->fw.ctl = rd(x, XI_PLANE_CTL(pipe));
	x->fw.stride = rd(x, XI_PLANE_STRIDE(pipe));
	x->fw.pos = rd(x, XI_PLANE_POS(pipe));
	x->fw.size = rd(x, XI_PLANE_SIZE(pipe));
	x->fw.offset = rd(x, XI_PLANE_OFFSET(pipe));
	x->fw.surf = rd(x, XI_PLANE_SURF(pipe));
	if (x->p.fit) {
		x->fw.src = rd(x, XI_PIPESRC(pipe));
		x->fw.ps_ctl = rd(x, XI_PS_CTRL(pipe, 0));
		x->fw.ps_pos = rd(x, XI_PS_WIN_POS(pipe, 0));
		x->fw.ps_size = rd(x, XI_PS_WIN_SZ(pipe, 0));
	}
	edp = x->p.trans == XI_TRANS_EDP;
	light_init(x);

	fw_ptes_take(x);
	dev = xdrm_device_alloc(&xi_driver, x);
	if (dev == NULL) {
		xdrm_free(x->fw_ptes);
		xdrm_free(x);
		return (ENOMEM);
	}
	dev->max_width = dev->max_height = 8192;
	dev->wc_buffers = true;
	error = ENOMEM;
	x->primary = xdrm_plane_create(dev, DRM_PLANE_TYPE_PRIMARY, 1,
	    xi_primary_formats, XDRM_ARRAY_SIZE(xi_primary_formats));
	if (x->primary == NULL)
		goto fail;
	x->primary->modifiers = xi_primary_modifiers;
	x->primary->nmodifiers = XDRM_ARRAY_SIZE(xi_primary_modifiers);
	if (hw->hw_cursor && cursor_can_have_space(x)) {
		x->cursor = xdrm_plane_create(dev, DRM_PLANE_TYPE_CURSOR, 1,
		    xi_cursor_formats, XDRM_ARRAY_SIZE(xi_cursor_formats));
		if (x->cursor == NULL)
			goto fail;
	}
	x->crtc = xdrm_crtc_create(dev, x->primary, x->cursor);
	enc = xdrm_encoder_create(dev, DRM_MODE_ENCODER_TMDS, 1);
	conn = xdrm_connector_create(dev, edp ? DRM_MODE_CONNECTOR_eDP :
	    DRM_MODE_CONNECTOR_DisplayPort, 1);
	if (x->crtc == NULL || enc == NULL || conn == NULL)
		goto fail;
	conn->status = XDRM_CONNECTED;
	conn->mm_width = x->p.hdisplay * 254 / 960;	/* 96 dpi, if it does not say */
	conn->mm_height = x->p.vdisplay * 254 / 960;
	conn->nmodes = 1;
	fill_mode(&conn->modes[0], &x->p);
	ask_panel(x, dev, conn);
	x->link_ours = hw->panel_off && x->light.ours &&
	    xi_link_init(&x->link, &x->hw, x->p.trans);
	xi_ports_init(&x->ports, &x->hw, hw->ports);
	x->hw.ports = NULL;		/* (copied) */
	x->mon.hw = &x->hw;
	x->mon.ports = &x->ports;
	x->mon.dev = dev;
	x->mon.lat = x->lat;
	x->mon.blocks = buffer_end(x) != 0 ? XI_BUF_BLOCKS / 2 :
	    plane_buf_blocks(x) / 2;
	if (x->pipe == 0 && edp && x->lat_ok &&
	    x->mon.blocks >= XI_MON_MIN_BLOCKS &&
	    hw->ggtt_size >= XI_MON_END &&
	    (error = xi_mon_create(&x->mon)) != 0)
		goto fail;
	error = xdrm_device_init(dev);
	if (error != 0)
		goto fail;
	x->dev = dev;
	error = ENOMEM;
	if (!dc_gpu_init(x) || !plug_init(x) || !back_init(x))
		goto fail;
	xi_ports_start(&x->ports);
	xdrm_lock_lock(dev->lock);
	ports_look(x);
	x->plug.news = false;	/* (programs ask when they start) */
	xdrm_lock_unlock(dev->lock);
	plug_arm(x);
	*out = dev;
	return (0);
fail:
	xdrm_device_free(dev);	/* release frees x */
	return (error);
}
