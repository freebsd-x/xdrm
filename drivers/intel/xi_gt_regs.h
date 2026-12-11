/*
 * xdrm_intel — Gen9 render engine: registers and commands.
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The FreeBSD-X Project
 *
 * Offsets and fields as in Linux 7.4-rc6 drivers/gpu/drm/i915/gt (MIT).
 * Only what the driver uses.
 */
#ifndef XI_GT_REGS_H
#define XI_GT_REGS_H

#define XI_BIT(n)		(1u << (n))
/* Many registers take a mask of the bits to change in the upper half. */
#define XI_SET(bits)		((uint32_t)(bits) << 16 | (uint32_t)(bits))
#define XI_CLEAR(bits)		((uint32_t)(bits) << 16)

/* Keeping the parts of the GPU awake. */
#define XI_FW_RENDER		0xa278
#define XI_FW_RENDER_ACK	0x0d84
#define XI_FW_GT		0xa188
#define XI_FW_GT_ACK		0x130044
#define XI_FW_MEDIA		0xa270
#define XI_FW_MEDIA_ACK		0x0d88
#define   XI_FW_KERNEL		XI_BIT(0)
#define   XI_FW_NUDGE		XI_BIT(15)

/* Its sleep, RC6. */
#define XI_RC6_CTX_INFO		0x8504		/* 0: cannot save its state */
#define XI_RC_CONTROL		0xa090
#define   XI_RC_ON		(XI_BIT(31) | XI_BIT(27) | XI_BIT(18))
#define   XI_RC_NOW		XI_BIT(18)	/* as XI_RC_STATE says */
#define XI_RC_STATE		0xa094
#define   XI_RC_STATE_RC6	(4u << 16)
#define XI_RC6_WAKE_LIMIT	0xa09c
#define XI_RC_INTERVAL		0xa0a8		/* in 1.28 us */
#define XI_RC_HYSTERESIS	0xa0ac
#define XI_RC_SLEEP		0xa0b0
#define XI_RC6_THRESHOLD	0xa0b8
#define XI_MEDIA_PG_HYSTERESIS	0xa0c4
#define XI_RENDER_PG_HYSTERESIS	0xa0c8
#define XI_PG_ENABLE		0xa210
#define XI_GUC_MAX_IDLE		0xc3e4
#define XI_MAX_IDLE(ring)	((ring) + 0x54u)
#define XI_CORE_STATUS		0x138060	/* which sleep it is in */
#define XI_RC6_TIME		0x138108	/* asleep so far, in 1.28 us */

#define XI_GDRST		0x941c
#define   XI_GDRST_ALL		XI_BIT(0)
#define   XI_GDRST_RENDER	XI_BIT(1)

/* What is there. */
#define XI_FUSE2		0x9120
#define   XI_FUSE2_SLICES(v)	(((v) >> 25) & 7)
#define   XI_FUSE2_SS_OFF(v)	(((v) >> 20) & 15)
#define XI_EU_OFF(slice)	(0x9134u + (uint32_t)(slice) * 4)

/* What page table entries' cache bits mean. */
#define XI_PAT_LO		0x40e0
#define XI_PAT_HI		0x40e4
#define XI_MOCS(i)		(0xc800u + (uint32_t)(i) * 4)
#define XI_L3_MOCS(i)		(0xb020u + (uint32_t)(i) * 4)	/* two each */
#define XI_FAULT		0x4094

/* The render engine. */
#define XI_RING_HEAD		0x2034
#define XI_RING_TAIL		0x2030
#define XI_RING_START		0x2038
#define XI_RING_CTL		0x203c
#define   XI_RING_VALID		XI_BIT(0)
#define XI_IPEHR		0x2068
#define XI_ACTHD		0x2074
#define XI_HWS_PGA		0x2080
#define XI_NOPID		0x2094
#define XI_HWSTAM		0x2098
#define XI_MI_MODE		0x209c
#define   XI_STOP_RING		XI_BIT(8)
#define   XI_MODE_IDLE		XI_BIT(9)
#define XI_IMR			0x20a8
#define XI_EIR			0x20b0
#define XI_EMR			0x20b4
#define XI_TIMESTAMP		0x2358
#define XI_RESET_CTL		0x20d0
#define   XI_RESET_REQUEST	XI_BIT(0)
#define   XI_RESET_READY	XI_BIT(1)
#define   XI_RESET_CAT_ERROR	XI_BIT(2)
#define XI_ELSP			0x2230
#define XI_CTX_CTL		0x2244
#define   XI_CTX_NO_RESTORE	XI_BIT(0)
#define   XI_CTX_RS		XI_BIT(1)
#define   XI_CTX_NO_SAVE	XI_BIT(2)
#define   XI_CTX_NO_SYNC_SWITCH	XI_BIT(3)
#define XI_GFX_MODE		0x229c
#define   XI_RUN_LIST		XI_BIT(15)
#define XI_CSB(i)		(0x2370u + (uint32_t)(i) * 8)
#define   XI_CSB_IDLE		XI_BIT(3)
#define XI_CSB_PTR		0x23a0
#define   XI_CSB_ENTRIES	6
#define XI_NONPRIV(i)		(0x24d0u + (uint32_t)(i) * 4)
#define   XI_NONPRIVS		12

/* Interrupts: from the source through IMR (a mask) to IIR (write to clear),
 * from there through IER to the master. */
#define XI_IRQ_MASTER		0x44200
#define   XI_IRQ_MASTER_ON	XI_BIT(31)
#define   XI_IRQ_RENDER		XI_BIT(0)
#define XI_GT_IMR(i)		(0x44304u + (uint32_t)(i) * 16)
#define XI_GT_IIR(i)		(0x44308u + (uint32_t)(i) * 16)
#define XI_GT_IER(i)		(0x4430cu + (uint32_t)(i) * 16)
#define   XI_IRQ_CTX_SWITCH	XI_BIT(8)	/* in IIR 0, and XI_IMR */
#define XI_DE_PIPE_IER(i)	(0x4440cu + (uint32_t)(i) * 16)
#define XI_DE_PORT_IER		0x4444c
#define XI_DE_MISC_IER		0x4446c
#define XI_PCU_IER		0x444ec
#define XI_SDE_IER		0xc400c

/* The GPU's clock. What it can be: in units of 50 MHz; else, of a third. */
#define XI_RP_CAP		0x145998
#define   XI_RP_CAP_MAX(v)	((v) & 0xff)
#define   XI_RP_CAP_MIN(v)	(((v) >> 16) & 0xff)
#define XI_RP_REQUEST		0xa008
#define   XI_RP_FREQ(x)		((uint32_t)(x) << 23)
#define XI_RP_LIMITS		0xa014
#define XI_RP_STATUS		0xa01c
#define   XI_RP_ACTUAL(v)	((v) >> 23)
#define XI_RP_CONTROL		0xa024
#define   XI_RP_ON		(XI_BIT(11) | 2u << 9 | XI_BIT(8) | XI_BIT(7) |\
				    2u << 3 | 2u)	/* as we ask */
#define XI_PM_INTR_MASK		0xa168

/* A context's descriptor: 48-bit address space of its own. */
#define XI_DESC_VALID		XI_BIT(0)
#define XI_DESC_FORCE_RESTORE	XI_BIT(2)
#define XI_DESC_48BIT		(3u << 3)
#define XI_DESC_PRIVILEGE	XI_BIT(8)

/* Where in a context's register page what is (dwords; the values). */
#define XI_LRC_CTL		0x03
#define XI_LRC_HEAD		0x05
#define XI_LRC_TAIL		0x07
#define XI_LRC_START		0x09
#define XI_LRC_RING_CTL		0x0b
#define XI_LRC_WA_BB		0x1b
#define XI_LRC_WA_BB_AT		0x1d
#define XI_LRC_PML4_HI		0x31
#define XI_LRC_PML4_LO		0x33
#define XI_LRC_POWER		0x43
#define XI_WA_BB_AT_GEN9	(0x26u << 6)

/* Page tables. */
#define XI_PTE_ON		3u		/* present, writable */
#define XI_PTE_RO		1u		/* only present */
#define XI_PTE_WB		0x80u		/* cached (PAT entry 4) */
#define XI_PTE_UC		0x18u		/* not (PAT entry 3) */

/* Commands. */
#define XI_MI(op, rest)		((uint32_t)(op) << 23 | (uint32_t)(rest))
#define XI_MI_NOOP		0u
#define XI_MI_USER_INTERRUPT	XI_MI(0x02, 0)
#define XI_MI_ARB_CHECK		XI_MI(0x05, 0)
#define XI_MI_ARB_OFF		XI_MI(0x08, 0)
#define XI_MI_ARB_ON		XI_MI(0x08, 1)
#define XI_MI_BATCH_END		XI_MI(0x0a, 0)
#define XI_MI_STORE_DWORD	XI_MI(0x20, 2)
#define XI_MI_LRI(n)		XI_MI(0x22, 2 * (n) - 1)
#define   XI_MI_LRI_POSTED	XI_BIT(12)
#define XI_MI_STORE_REG		XI_MI(0x24, 2)
#define XI_MI_LOAD_REG		XI_MI(0x29, 2)
#define   XI_MI_GGTT		XI_BIT(22)
#define XI_MI_BATCH_START	XI_MI(0x31, 1)
#define   XI_MI_BATCH_PPGTT	XI_BIT(8)	/* and unprivileged */
#define XI_PIPE_CONTROL		0x7a000004u
#define   XI_PC_DEPTH_FLUSH	XI_BIT(0)
#define   XI_PC_STATE_INV	XI_BIT(2)
#define   XI_PC_CONST_INV	XI_BIT(3)
#define   XI_PC_VF_INV		XI_BIT(4)
#define   XI_PC_DC_FLUSH	XI_BIT(5)
#define   XI_PC_FLUSH		XI_BIT(7)
#define   XI_PC_TEXTURE_INV	XI_BIT(10)
#define   XI_PC_INSTR_INV	XI_BIT(11)
#define   XI_PC_RT_FLUSH	XI_BIT(12)
#define   XI_PC_WRITE		XI_BIT(14)
#define   XI_PC_TLB_INV		XI_BIT(18)
#define   XI_PC_CS_STALL	XI_BIT(20)
#define   XI_PC_IN_HWSP		XI_BIT(21)	/* the address is in the context */
#define   XI_PC_GGTT		XI_BIT(24)
#define   XI_PC_L3_FLUSH	XI_BIT(27)
#define XI_HWSP_SCRATCH		(0x34u * 4)	/* free for anyone */

/* Chicken bits and such: named in xi_gt.c, by the workaround they serve. */

#endif
