/*
 * xdrm_radeon — display registers, DCE 5 (Radeon HD 6000, "Turks").
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The FreeBSD-X Project
 *
 * Offsets are bytes into the register BAR (BAR 2). From Linux 6.12 (MIT):
 * radeon/evergreen_reg.h, evergreend.h and r500_reg.h. Those marked [6] are
 * not in them and come from amdgpu's list for the next generation,
 * dce_6_0_d.h, whose display blocks sit at the same places wherever both
 * name a register.
 */
#ifndef XR_REGS_H
#define XR_REGS_H

#define XR_MMIO_SIZE		0x20000u
#define XR_CRTCS		6
#define XR_DIGS			6

/* Any register by number: Linux writes the cursor's control this way. */
#define XR_MM_INDEX		0x0000u
#define XR_MM_DATA		0x0004u

/* Memory */
#define XR_CONFIG_MEMSIZE	0x5428u		/* MB; 0 until the card is set up */
#define XR_MC_VM_FB_LOCATION	0x2024u		/* VRAM's addresses, 16 MB units */
#define XR_HDP_FLUSH		0x5480u		/* what the CPU wrote, to VRAM */

/* The VGA core may drive a CRTC instead of its own picture */
#define XR_D1VGA_CONTROL	0x0330u
#define XR_D2VGA_CONTROL	0x0338u
#define XR_D3VGA_CONTROL	0x03e0u		/* 4, 5, 6 follow, 4 apart */
#define XR_VGA_MODE_ENABLE	(1u << 0)

/* CRTC blocks: 0-1 and 2-5 are 0xc00 apart, with a gap between */
#define XR_CRTC_OFF(c)		((c) < 2 ? (uint32_t)(c) * 0xc00u : \
				    0x9800u + ((uint32_t)(c) - 2) * 0xc00u)

/* Picture */
#define XR_GRPH_ENABLE(c)	(0x6800u + XR_CRTC_OFF(c))
#define XR_GRPH_CONTROL(c)	(0x6804u + XR_CRTC_OFF(c))
#define  XR_GRPH_DEPTH(v)	((v) & 3)
#define  XR_GRPH_DEPTH_32	2
#define  XR_GRPH_FORMAT(v)	(((v) >> 8) & 7)
#define  XR_GRPH_FORMAT_8888	0
#define  XR_GRPH_ARRAY(v)	(((v) >> 20) & 7)
#define  XR_GRPH_LINEAR_ALIGNED	1		/* 0, 1: linear; above: tiled */
#define XR_GRPH_SWAP(c)		(0x680cu + XR_CRTC_OFF(c))
#define XR_GRPH_SURFACE(c)	(0x6810u + XR_CRTC_OFF(c))
#define  XR_SURFACE_MASK	0xffffff00u
#define XR_GRPH_PITCH(c)	(0x6818u + XR_CRTC_OFF(c))	/* pixels */
#define XR_GRPH_SURFACE_HI(c)	(0x681cu + XR_CRTC_OFF(c))
#define XR_GRPH_X_START(c)	(0x682cu + XR_CRTC_OFF(c))
#define XR_GRPH_Y_START(c)	(0x6830u + XR_CRTC_OFF(c))
#define XR_GRPH_X_END(c)	(0x6834u + XR_CRTC_OFF(c))
#define XR_GRPH_Y_END(c)	(0x6838u + XR_CRTC_OFF(c))
#define XR_GRPH_UPDATE(c)	(0x6844u + XR_CRTC_OFF(c))
#define  XR_SURFACE_PENDING	(1u << 2)	/* a new address, not yet shown */
#define  XR_GRPH_LOCK		(1u << 16)
#define XR_GRPH_FLIP_CTL(c)	(0x6848u + XR_CRTC_OFF(c))	/* 0: at vblank */
#define XR_OVL_ENABLE(c)	(0x6870u + XR_CRTC_OFF(c))	/* [6] */
#define XR_CUR_CONTROL(c)	(0x6998u + XR_CRTC_OFF(c))
#define  XR_CUR_ON		(1u << 0)
#define  XR_CUR_ARGB		(2u << 8 | 4u << 24)	/* premultiplied */
#define XR_CUR_SURFACE(c)	(0x699cu + XR_CRTC_OFF(c))
#define XR_CUR_SIZE(c)		(0x69a0u + XR_CRTC_OFF(c))	/* w-1 << 16 | h-1 */
#define XR_CUR_SURFACE_HI(c)	(0x69a4u + XR_CRTC_OFF(c))
#define XR_CUR_POSITION(c)	(0x69a8u + XR_CRTC_OFF(c))	/* x << 16 | y */
#define XR_CUR_HOT_SPOT(c)	(0x69acu + XR_CRTC_OFF(c))
#define XR_CUR_UPDATE(c)	(0x69b8u + XR_CRTC_OFF(c))
#define  XR_CUR_LOCK		(1u << 16)
/* The colour table, for CRTC 0 */
#define XR_LUT_RW_MODE		0x69e0u
#define XR_LUT_INDEX		0x69e4u
#define XR_LUT_30		0x69f0u		/* 10 bits each; moves the index */
#define XR_LUT_WRITE_MASK	0x69f8u
#define XR_LUT_CONTROL		0x6a00u
#define XR_LUT_BLACK		0x6a04u		/* blue, green, red */
#define XR_LUT_WHITE		0x6a10u
#define XR_VIEWPORT_START(c)	(0x6d70u + XR_CRTC_OFF(c))	/* x << 16 | y */
#define XR_VIEWPORT_SIZE(c)	(0x6d74u + XR_CRTC_OFF(c))	/* w << 16 | h */

/*
 * Timings. Counted from the start of the sync pulse: sync, back porch,
 * picture (from BLANK_END to BLANK_START), front porch.
 */
#define XR_CRTC_H_TOTAL(c)	(0x6e00u + XR_CRTC_OFF(c))	/* [6] less 1 */
#define XR_CRTC_H_BLANK(c)	(0x6e04u + XR_CRTC_OFF(c))	/* [6] */
#define XR_CRTC_H_SYNC(c)	(0x6e08u + XR_CRTC_OFF(c))	/* [6] */
#define XR_CRTC_H_SYNC_CNTL(c)	(0x6e0cu + XR_CRTC_OFF(c))	/* [6] */
#define XR_CRTC_V_TOTAL(c)	(0x6e1cu + XR_CRTC_OFF(c))	/* [6] less 1 */
#define XR_CRTC_V_BLANK(c)	(0x6e34u + XR_CRTC_OFF(c))
#define XR_CRTC_V_SYNC(c)	(0x6e38u + XR_CRTC_OFF(c))	/* [6] */
#define XR_CRTC_V_SYNC_CNTL(c)	(0x6e3cu + XR_CRTC_OFF(c))	/* [6] */
#define  XR_START(v)		((v) & 0x1fff)
#define  XR_END(v)		(((v) >> 16) & 0x1fff)
#define  XR_SYNC_NEG		(1u << 0)
#define XR_CRTC_CONTROL(c)	(0x6e70u + XR_CRTC_OFF(c))
#define  XR_CRTC_MASTER_EN	(1u << 0)
#define XR_CRTC_BLANK_CTL(c)	(0x6e74u + XR_CRTC_OFF(c))
#define  XR_CRTC_BLANK_DATA	(1u << 8)
#define XR_CRTC_INTERLACE(c)	(0x6e78u + XR_CRTC_OFF(c))	/* [6] */
#define XR_CRTC_POSITION(c)	(0x6e90u + XR_CRTC_OFF(c))	/* pixel << 16 | line */
#define XR_CRTC_FRAMES(c)	(0x6e98u + XR_CRTC_OFF(c))
#define  XR_FRAMES_MASK		0xffffffu
#define XR_MASTER_UPDATE(c)	(0x6ef8u + XR_CRTC_OFF(c))	/* 0: all vblank */

/*
 * The panel's light. Named in no list for this generation: these are what the
 * iMac12,1's video BIOS uses (link control table 1.4, actions 2 to 4), the
 * names after their likeness to DCE 6's.
 */
#define XR_LIGHT_CLOCK		0x063cu
#define  XR_LIGHT_NO_LOCK	(1u << 16)	/* it leaves the lock alone then */
#define XR_LIGHT_SWITCH		0x6588u
#define  XR_LIGHT_ON		(1u << 24)
#define  XR_LIGHT_BY_HAND	(1u << 25)	/* ON counts, not the sequencer */
#define XR_PWM_DUTY		0x659cu
#define  XR_PWM_LEVEL		0xffffu		/* of 16 * the period */
#define  XR_PWM_ON		(1u << 31)
#define XR_PWM_PERIOD		0x65a4u
#define  XR_PWM_TICKS(v)	((v) & 0xffff)
#define  XR_PWM_BITS(v)		(((v) >> 16) & 0xff)	/* it uses 12 */
#define XR_PWM_LOCK		0x65a8u
#define  XR_PWM_LOCKED		(1u << 0)
#define  XR_PWM_PENDING		(1u << 8)

/* Digital outputs: front end (takes a CRTC), back end (drives a link) */
#define XR_DIG_FE_CNTL(d)	(0x7000u + XR_CRTC_OFF(d))
#define  XR_DIG_FE_CRTC(v)	((v) & 7)	/* Linux masks with 3 */
#define  XR_DIG_FE_ON		(1u << 24)
#define XR_DIG_BE_CNTL(d)	(0x7140u + XR_CRTC_OFF(d))
#define  XR_DIG_BE_FES(v)	(((v) >> 8) & 0x3f)	/* one bit each */
#define  XR_DIG_BE_MODE(v)	(((v) >> 16) & 7)
#define   XR_MODE_DP		0
#define   XR_MODE_LVDS		1
#define   XR_MODE_DVI		2
#define   XR_MODE_HDMI		3
#define   XR_MODE_DP_MST	5
#define XR_DIG_BE_EN(d)		(0x7144u + XR_CRTC_OFF(d))
#define  XR_DIG_BE_ENABLE	(1u << 0)
#define XR_DP_PIXEL_FORMAT(d)	(0x7304u + XR_CRTC_OFF(d))	/* [6] */
#define  XR_DP_DEPTH(v)		(((v) >> 24) & 7)
#define XR_DP_CONFIG(d)		(0x7308u + XR_CRTC_OFF(d))	/* [6] */
#define  XR_DP_LANES(v)		(((v) & 3) + 1)

#endif
