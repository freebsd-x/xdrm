/*
 * xdrm_intel — Gen9 (Skylake/Kaby Lake) display registers.
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The FreeBSD-X Project
 *
 * Offsets and fields as in Linux 7.4-rc6 drivers/gpu/drm/i915/display
 * (MIT). Only what the driver uses.
 */
#ifndef XI_REGS_H
#define XI_REGS_H

/* Pipes A-C at 0x1000 strides; the eDP transcoder has its own block. */
#define XI_PIPES		3
#define XI_TRANS_EDP		3	/* after A, B, C */
#define XI_TRANS(t, a)		((a) + ((t) == XI_TRANS_EDP ? 0xf000u : \
				    (uint32_t)(t) * 0x1000u))
#define XI_PIPE(p, a)		((a) + (uint32_t)(p) * 0x1000u)

/* Transcoder: the timings. Each field holds the value minus one. */
#define XI_HTOTAL(t)		XI_TRANS(t, 0x60000)
#define XI_HBLANK(t)		XI_TRANS(t, 0x60004)
#define XI_HSYNC(t)		XI_TRANS(t, 0x60008)
#define XI_VTOTAL(t)		XI_TRANS(t, 0x6000c)
#define XI_VBLANK(t)		XI_TRANS(t, 0x60010)
#define XI_VSYNC(t)		XI_TRANS(t, 0x60014)
#define XI_VSYNCSHIFT(t)	XI_TRANS(t, 0x60028)
#define XI_TRANS_MULT(t)	XI_TRANS(t, 0x6002c)
#define XI_LINK_M1(t)		XI_TRANS(t, 0x60040)
#define XI_LINK_N1(t)		XI_TRANS(t, 0x60044)
#define   XI_M_N_MASK		0x00ffffffu
#define XI_DDI_FUNC_CTL(t)	XI_TRANS(t, 0x60400)
#define   XI_DDI_ENABLE		(1u << 31)
#define   XI_DDI_PORT(v)	(((v) >> 28) & 7)
#define   XI_DDI_PORT_MASK	(7u << 28)
#define   XI_DDI_MODE_MASK	(7u << 24)
#define   XI_DDI_MODE(v)	(((v) >> 24) & 7)
#define   XI_DDI_MODE_HDMI	0
#define   XI_DDI_MODE_DVI	1
#define   XI_DDI_MODE_DP_SST	2
#define   XI_DDI_MODE_DP_MST	3
#define   XI_DDI_BPC(v)		(((v) >> 20) & 7)
#define   XI_DDI_PVSYNC		(1u << 17)	/* the sync is a high signal */
#define   XI_DDI_PHSYNC		(1u << 16)
#define   XI_DDI_EDP_INPUT(v)	(((v) >> 12) & 7)
#define   XI_DDI_LANES(v)	((((v) >> 1) & 7) + 1)
#define XI_TRANSCONF(t)		XI_TRANS(t, 0x70008)
#define   XI_CONF_ENABLE	(1u << 31)
#define   XI_CONF_STATE		(1u << 30)
#define   XI_CONF_INTERLACE(v)	(((v) >> 21) & 3)

/* Pipe. */
#define XI_PIPESRC(p)		XI_PIPE(p, 0x6001c)
#define XI_PIPEDSL(p)		XI_PIPE(p, 0x70000)
#define   XI_DSL_MASK		0xfffffu
#define XI_FRMCOUNT(p)		XI_PIPE(p, 0x70040)
#define XI_CURCNTR(p)		XI_PIPE(p, 0x70080)
#define   XI_CUR_MODE(v)	((v) & 0x27)

/* Universal plane 1 (the primary). */
#define XI_PLANE_CTL(p)		XI_PIPE(p, 0x70180)
#define   XI_PLANE_ENABLE	(1u << 31)
#define   XI_PLANE_FORMAT(v)	(((v) >> 24) & 0xf)
#define   XI_PLANE_FMT_2101010	2
#define   XI_PLANE_FMT_8888	4
#define   XI_PLANE_FMT_565	14
#define   XI_PLANE_RGBX		(1u << 20)
#define   XI_PLANE_CSC		(1u << 23)	/* through the pipe's XI_CSC_* */
#define   XI_PLANE_NO_GAMMA	(1u << 13)
#define   XI_PLANE_TILING(v)	(((v) >> 10) & 7)
#define   XI_PLANE_TILING_MASK	(7u << 10)
#define   XI_PLANE_TILED_X	(1u << 10)
#define   XI_PLANE_TILED_Y	(4u << 10)
#define   XI_PLANE_ROTATE(v)	((v) & 3)
#define XI_PLANE_STRIDE(p)	XI_PIPE(p, 0x70188)	/* in tiles' widths; linear 64 bytes */
#define XI_PLANE_POS(p)		XI_PIPE(p, 0x7018c)
#define XI_PLANE_SIZE(p)	XI_PIPE(p, 0x70190)
#define XI_PLANE_SURF(p)	XI_PIPE(p, 0x7019c)
#define   XI_SURF_MASK		0xfffff000u
#define XI_PLANE_OFFSET(p)	XI_PIPE(p, 0x701a4)
#define XI_PLANE_SURFLIVE(p)	XI_PIPE(p, 0x701ac)

#define XI_PLANE2_CTL(p)	XI_PIPE(p, 0x70280)
#define XI_PLANE3_CTL(p)	XI_PIPE(p, 0x70380)
#define XI_PS_CTRL(p, n)	((uint32_t)(0x68180 + (p) * 0x800 + (n) * 0x100))
#define   XI_PS_ENABLE		(1u << 31)
#define   XI_PS_BINDING(v)	(((v) >> 25) & 7)	/* 0: whole pipe */
#define XI_PS_WIN_POS(p, n)	((uint32_t)(0x68170 + (p) * 0x800 + (n) * 0x100))
#define XI_PS_WIN_SZ(p, n)	((uint32_t)(0x68174 + (p) * 0x800 + (n) * 0x100))

/* Cursor. */
#define   XI_CUR_64_ARGB	0x27
#define   XI_CUR_128_ARGB	0x22
#define   XI_CUR_256_ARGB	0x23
#define   XI_CUR_CSC		(1u << 24)
#define XI_CURBASE(p)		XI_PIPE(p, 0x70084)	/* written last: arms */
#define XI_CURPOS(p)		XI_PIPE(p, 0x70088)
#define   XI_CURPOS_FIELD(v)	((v) < 0 ? 0x8000u | (uint32_t)-(v) : (uint32_t)(v))
#define XI_CUR_FBC_CTL(p)	XI_PIPE(p, 0x700a0)

/* A pipe's events: IMR unmasked, they stay in IIR (write 1 to clear); with
 * IER off (xi_gt.c), no interrupt comes of them. */
#define XI_DE_PIPE_IMR(p)	(0x44404u + (uint32_t)(p) * 16)
#define XI_DE_PIPE_IIR(p)	(0x44408u + (uint32_t)(p) * 16)
#define XI_DE_PIPE_IER(i)	(0x4440cu + (uint32_t)(i) * 16)	/* as xi_gt_regs.h */
#define   XI_PIPE_UNDERRUN	(1u << 31)	/* the plane ran out of data */

/* The display buffer, shared out in 512-byte blocks, and watermarks. */
#define XI_PLANE_BUF_CFG(p)	XI_PIPE(p, 0x7027c)
#define XI_CUR_BUF_CFG(p)	XI_PIPE(p, 0x7017c)
#define   XI_BUF_START(v)	((v) & 0x1fff)
#define   XI_BUF_END(v)		(((v) >> 16) & 0x1fff)	/* inclusive */
#define   XI_BUF_CFG(s, e)	((uint32_t)(e) << 16 | (uint32_t)(s))
#define   XI_BUF_BLOCKS		892	/* gen9: all there are for planes */
#define XI_WM_LEVELS		8
#define XI_PLANE_WM(p, l)	(XI_PIPE(p, 0x70240) + (uint32_t)(l) * 4)
#define XI_PLANE_WM_TRANS(p)	XI_PIPE(p, 0x70268)
/* Panel self refresh (PSR1), on the eDP transcoder. */
#define   XI_PSR_ENABLE		(1u << 31)
#define   XI_PSR_RESTORE_CTX	(1u << 29)	/* the hardware's own */
#define   XI_PSR_MAX_SLEEP(n)	((uint32_t)(n) << 20)
#define   XI_PSR_CRC		(1u << 10)
#define   XI_PSR_TP2_2500US	(2u << 8)
#define   XI_PSR_TP1_2500US	(2u << 4)
#define   XI_PSR_IDLE_FRAMES(n)	((uint32_t)(n))
#define XI_PSR_STATUS		0x6f840
#define   XI_PSR_STATE(v)	((v) >> 29)	/* 0: idle */
#define XI_PSR_PERF_CNT		0x6f844
#define XI_PSR_DEBUG		0x6f860
#define   XI_PSR_MASK_MAX_SLEEP	(1u << 28)
#define   XI_PSR_MASK_LPSP	(1u << 27)
#define   XI_PSR_MASK_MEMUP	(1u << 26)
#define   XI_PSR_MASK_HPD	(1u << 25)
#define   XI_PSR_MASK_REG_WRITE	(1u << 16)
/* Written: the screen has news, and PSR ends (display workaround 0884). */
#define XI_CURSURFLIVE(p)	XI_PIPE(p, 0x700ac)
#define XI_DISP_ARB_CTL2	0x45004
#define   XI_IPC_ENABLE		(1u << 3)
/* The firmware's mailbox (pcode): memory latencies for the watermarks. */
#define XI_PCODE_MAILBOX	0x138124
#define   XI_PCODE_READY	(1u << 31)
#define   XI_PCODE_ERROR(v)	((v) & 0xff)
#define   XI_PCODE_MEM_LATENCY	0x6
#define XI_PCODE_DATA0		0x138128
#define XI_PCODE_DATA1		0x13812c
#define XI_CUR_WM(p, l)		(XI_PIPE(p, 0x70140) + (uint32_t)(l) * 4)
#define XI_CUR_WM_TRANS(p)	XI_PIPE(p, 0x70168)
#define   XI_WM_ENABLE		(1u << 31)
#define   XI_WM_LINES(n)	((uint32_t)(n) << 14)
#define   XI_WM_BLOCKS(v)	((v) & 0xfff)

/* Things that change what is on the screen behind a driver's back. */
#define XI_PSR_CTL(t)		XI_TRANS(t, 0x60800)
#define XI_PSR2_CTL(t)		XI_TRANS(t, 0x60900)
#define XI_FBC_CTL		0x43208
#define   XI_ON			(1u << 31)

/* Clocks: which DPLL feeds a port, and the DP link rate it makes. */
#define XI_DPLL_CTRL1		0x6c058
#define   XI_CTRL1_RATE(v, id)	(((v) >> ((id) * 6 + 1)) & 7)
#define   XI_CTRL1_HDMI(id)	(1u << ((id) * 6 + 5))
#define XI_DPLL_CTRL2		0x6c05c
#define   XI_CTRL2_OVERRIDE(port) (1u << ((port) * 3))
#define   XI_CTRL2_DPLL(v, port) (((v) >> ((port) * 3 + 1)) & 3)
#define   XI_CTRL2_CLK_OFF(port) (1u << ((port) + 15))
#define   XI_CTRL1_BITS(id)	(0x3fu << ((id) * 6))
#define   XI_CTRL1_OVERRIDE(id)	(1u << ((id) * 6))
/* DPLL 1 to 3: on or off (XI_ON), and what they make (xi_pll.c). */
#define XI_DPLL_ENABLE(id)	((id) == 1 ? 0x46014u : \
				    0x46040u + ((id) - 2) * 0x20u)
#define XI_DPLL_CFGCR1(id)	(0x6c040u + ((id) - 1) * 8u)
#define   XI_PLL_FREQ_ON	(1u << 31)
#define XI_DPLL_CFGCR2(id)	(0x6c044u + ((id) - 1) * 8u)
#define   XI_PLL_Q_ON		(1u << 7)
#define XI_DPLL_STATUS		0x6c060
#define   XI_DPLL_LOCKED(id)	(1u << ((id) * 8))

/* Power well 2 feeds pipes B and C and every transcoder but eDP. */
#define XI_PWR_WELL_CTL2	0x45404
#define   XI_PW1_ON		(1u << 28)
#define   XI_PW2_ON		(1u << 30)
/* Four requesters, each with a bit per well: the firmware's is the first. */
#define XI_PWR_WELL_BIOS	0x45400
#define   XI_PW_REQ(i)		(2u << ((i) * 2))
#define   XI_PW_REQS		0xaaaaaaaau
#define   XI_PW_MISC_IO		0
#define   XI_PW_1		14
#define   XI_PW_STATE(i)	(1u << ((i) * 2))

/* The display core (gen9): what suspend takes down and resume brings up. */
#define XI_FUSE_STATUS		0x42000
#define   XI_FUSE_PG(n)		(1u << (27 - (n)))	/* power gate n ready */
#define XI_NDE_RSTWRN_OPT	0x46408
#define   XI_PCH_HANDSHAKE	(1u << 4)
#define XI_CDCLK_CTL		0x46000
#define   XI_CDCLK_FREQ		(3u << 26 | 0x7ffu)	/* select, decimal */
#define   XI_CDCLK_337_308	(2u << 26)
#define   XI_CDCLK_OVERRIDE	(1u << 19)	/* WA 1183 */
#define XI_LCPLL1_CTL		0x46010		/* DPLL0, behind CDCLK */
#define   XI_LCPLL_ON		(1u << 31)
#define   XI_LCPLL_LOCKED	(1u << 30)
#define   XI_DPLL0_BITS		0x3fu		/* its part of DPLL_CTRL1 */
#define   XI_DPLL0_OVERRIDE	(1u << 0)
#define XI_DBUF_CTL		0x45008
#define   XI_DBUF_ON		(1u << 31)
#define   XI_DBUF_POWERED	(1u << 30)
#define   XI_PCODE_CDCLK	0x7
#define     XI_CDCLK_PREPARE	0x3
#define     XI_CDCLK_READY	0x1
#define   XI_PW_DDI_A_E		1
#define   XI_PW_2		15

/*
 * Deep sleeps: how deep the DMC may take the display when it is idle. DC5
 * lets the display's clocks and memory rest, DC6 its power well 1 too.
 */
#define XI_DC_STATE_EN		0x45504
#define   XI_DC_MASK		3u
#define   XI_DC_UPTO_DC5	1u
#define   XI_DC_UPTO_DC6	2u
#define XI_DC_STATE_DEBUG	0x45520
#define   XI_DC_MASK_CORES	(1u << 0)
#define   XI_DC_MASK_MEMORY_UP	(1u << 1)
#define XI_CHICKEN_DCPR_1	0x46430
#define   XI_ALT_DC_EXIT	(1u << 30)	/* display workaround 1183 */
/* The DMC's counts of its sleeps. */
#define XI_DMC_DC5_COUNT	0x80030		/* DC3 to DC5 */
#define XI_DMC_DC6_COUNT	0x8002c		/* DC5 to DC6 */

/*
 * The panel's light: switched by the panel power sequencer, its brightness a
 * PWM signal. Both are in the south display. (From Cannon Point on the PWM's
 * registers are others.)
 */
#define XI_PP_STATUS		0xc7200
#define   XI_PP_ON		(1u << 31)
#define   XI_PP_BUSY		(3u << 28)	/* going on or off */
#define   XI_PP_WAITING	(1u << 27)	/* not to go on yet */
#define   XI_PP_STATE		0xfu
#define   XI_PP_STATE_ON	0x8u
#define XI_PP_CONTROL		0xc7204
#define   XI_PP_VDD		(1u << 3)
#define   XI_PP_LIGHT		(1u << 2)
#define   XI_PP_RESET		(1u << 1)	/* power off at a reset */
#define   XI_PP_POWER		(1u << 0)
#define XI_PP_ON_DELAYS		0xc7208
#define   XI_PP_LIGHT_ON(v)	((v) & 0x1fff)		/* 100 us */
#define XI_PP_OFF_DELAYS	0xc720c
#define   XI_PP_LIGHT_OFF(v)	((v) & 0x1fff)		/* 100 us */
#define XI_PWM_CTL1		0xc8250
#define   XI_PWM_ENABLE		(1u << 31)
#define XI_PWM_CTL2		0xc8254
#define   XI_PWM_PERIOD(v)	((v) >> 16)
#define   XI_PWM_DUTY(v)	((v) & 0xffff)

/* The south display's clocks; GMBUS's must run while it is used. */
#define XI_SOUTH_GATE		0xc2020
#define   XI_GMBUS_GATE_OFF	(1u << 31)
/* Monitors plugged in: now (SDEISR), and what happened since it was last
 * written back. A byte for each of ports B, C, D (and A). */
#define XI_SDEISR		0xc4000
#define   XI_SDE_PLUGGED_B	(1u << 21)	/* C 22, D 23 */
#define XI_HOTPLUG		0xc4030
#define   XI_HOTPLUG_ON_B	(1u << 4)
#define   XI_HOTPLUG_LONG_B	(1u << 1)	/* in or out; bit 0: a short pulse */
#define   XI_HOTPLUG_EVENTS	0x03030303u
/* The I2C bus to a monitor's description. */
#define XI_GMBUS0		0xc5100
#define   XI_GMBUS_100KHZ	(0u << 8)	/* and the pin */
#define XI_GMBUS1		0xc5104
#define   XI_GMBUS_CLEAR	(1u << 31)
#define   XI_GMBUS_READY	(1u << 30)	/* ours */
#define   XI_GMBUS_STOP		(4u << 25)
#define   XI_GMBUS_INDEX	(2u << 25)
#define   XI_GMBUS_WAIT		(1u << 25)
#define   XI_GMBUS_READ		1u
#define XI_GMBUS2		0xc5108
#define   XI_GMBUS_WAITING	(1u << 14)
#define   XI_GMBUS_HW_READY	(1u << 11)
#define   XI_GMBUS_NAK		(1u << 10)
#define   XI_GMBUS_ACTIVE	(1u << 9)
#define XI_GMBUS3		0xc510c		/* four bytes */
#define XI_GMBUS4		0xc5110
#define XI_GMBUS5		0xc5120

/* The DisplayPort AUX channel of port A.. (five data registers follow). */
#define XI_AUX_CTL(port)	(0x64010u + (uint32_t)(port) * 0x100)
#define   XI_AUX_BUSY		(1u << 31)	/* write: send */
#define   XI_AUX_DONE		(1u << 30)
#define   XI_AUX_INTERRUPT	(1u << 29)
#define   XI_AUX_TIMEOUT	(1u << 28)
#define   XI_AUX_TIMEOUT_MAX	(3u << 26)
#define   XI_AUX_ERROR		(1u << 25)
#define   XI_AUX_SIZE(n)	((uint32_t)(n) << 20)
#define   XI_AUX_SIZE_OF(v)	(((v) >> 20) & 0x1f)
#define   XI_AUX_SYNC		(17u << 5 | 31u)	/* 18 fast wake, 32 sync */

/* A port's drivers, and what it sends. */
#define XI_DDI_BUF_CTL(port)	(0x64000u + (uint32_t)(port) * 0x100)
#define   XI_BUF_ENABLE		(1u << 31)
#define   XI_BUF_LEVEL_MASK	(0xfu << 24)
#define   XI_BUF_LEVEL(n)	((uint32_t)(n) << 24)
#define   XI_BUF_LEVEL_OF(v)	(((v) >> 24) & 0xf)
#define   XI_BUF_IDLE		(1u << 7)

/* An HDMI port (xi_hdmi.c). */
#define XI_DDI_TRANS_LO(port, i) (0x64e00u + (uint32_t)(port) * 0x60 + (i) * 8)
#define XI_DDI_TRANS_HI(port, i) (XI_DDI_TRANS_LO(port, i) + 4)
#define XI_BOOST		0x6c00c
#define   XI_BOOST_MASK(port)	(7u << (8 + 3 * (port)))
#define   XI_BOOST_OFF(port)	(1u << (23 + (port)))
#define XI_CHICKEN_TRANS(t)	(0x420c0u + (uint32_t)(t) * 4)
#define   XI_TRAIN_OVERRIDE	(3u << 18)	/* on, and the value */
#define XI_TRANS_CLK_SEL(t)	(0x46140u + (uint32_t)(t) * 4)
#define   XI_TRANS_CLK_PORT(port) (((uint32_t)(port) + 1) << 29)
#define XI_DIP_CTL(t)		XI_TRANS(t, 0x60200)
#define   XI_DIP_AVI_ON		(1u << 12)
#define XI_DIP_AVI(t)		XI_TRANS(t, 0x60220)
#define   XI_DIP_SIZE		32
/* HDMI's sound (xi_hdmi.c), for transcoders A to C: its clock, and what the
 * sound chip reads of the monitor (ELD), written a dword at a time. */
#define XI_AUD_CFG(t)		(0x65000u + (uint32_t)(t) * 0x100)
#define   XI_AUD_N_INDEX	(1u << 29)
#define   XI_AUD_N_PROG		(1u << 28)
#define   XI_AUD_N_MASK		(0xffu << 20 | 0xfffu << 4)
#define   XI_AUD_PIXEL_MASK	(0xfu << 16)
#define XI_AUD_M_CTS(t)		(0x65028u + (uint32_t)(t) * 0x100)
#define   XI_AUD_M_PROG		(3u << 20)	/* index and programmed */
#define XI_AUD_ELD_DATA(t)	(0x65050u + (uint32_t)(t) * 0x100)
#define XI_AUD_ELD_CTL(t)	(0x650b4u + (uint32_t)(t) * 0x100)
#define   XI_AUD_ELD_ADDR	(0x1fu << 5)
#define   XI_AUD_ELD_ROOM(v)	(((v) >> 10 & 0x1f) * 4)	/* bytes */
#define XI_AUD_PIN		0x650c0
/* The sound clock's control: power well 2's, so lost when it's off, and
 * the firmware's value put back before sound (Linux's AUD_FREQ_CNTRL). */
#define XI_AUD_FREQ		0x65900
#define   XI_AUD_OUT(t)		(4u << (4 * (t)))
#define   XI_AUD_ELD_OK(t)	(1u << (4 * (t)))
#define XI_PIPE_MISC(p)		XI_PIPE(p, 0x70030)
#define XI_LINETIME(p)		(0x45270u + (uint32_t)(p) * 4)
/* What becomes of a pipe's colours: nine factors, two to a register and one
 * alone, three times over; what is added before and after. */
#define XI_CSC_COEFF(p, i)	(0x49010u + (uint32_t)(p) * 0x100 + (i) * 4)
#define   XI_CSC_219		0xdb0u		/* 219/255 */
#define XI_CSC_MODE(p)		(0x49028u + (uint32_t)(p) * 0x100)
#define XI_CSC_PREOFF(p, i)	(0x49030u + (uint32_t)(p) * 0x100 + (i) * 4)
#define XI_CSC_POSTOFF(p, i)	(0x49040u + (uint32_t)(p) * 0x100 + (i) * 4)
#define   XI_CSC_16		0x100u		/* 16/255 */
#define XI_DP_TP_CTL(port)	(0x64040u + (uint32_t)(port) * 0x100)
#define   XI_TP_ENABLE		(1u << 31)
#define   XI_TP_ENHANCED	(1u << 18)
#define   XI_TP_PATTERN_MASK	(7u << 8)
#define   XI_TP_PAT1		(0u << 8)
#define   XI_TP_PAT2		(1u << 8)
#define   XI_TP_IDLE		(2u << 8)
#define   XI_TP_NORMAL		(3u << 8)
#define   XI_TP_PAT3		(4u << 8)

/* The panel's registers (DPCD): xdrm/xdrm_dp.h. */

/* The GGTT: 8-byte entries in the upper half of BAR 0. */
#define XI_MMIO_SIZE		0x800000u
#define   XI_PTE_PRESENT	1u
#define XI_GFX_FLSH		0x101008	/* written after PTEs */
#define XI_GGTT_PTE(ggtt)	(XI_MMIO_SIZE + ((ggtt) >> 12) * 8)

#endif
