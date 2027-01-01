/*
 * xdrm_radeon — a first try of the card's 3D engine: its command processor,
 * and a rectangle and a triangle drawn with it.
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The FreeBSD-X Project
 *
 * Everything the card draws in 3D goes through its command processor ("CP"):
 * two small processors that run AMD's programs (the "PFP" and "ME" microcode)
 * and take commands from a ring in memory. This loads the two programs,
 * starts the processor and has it write one register. Then it has the engine
 * draw: it is told what a drawing begins with, and draws a rectangle copied
 * from a texture and a triangle of the same texture into a picture of 256x256
 * pixels, which the CPU then checks pixel by pixel. At the end the processor
 * is halted again. Texture, picture, shaders and vertices are all in the
 * scratch part of video memory; the screen's part of the card is not touched.
 *
 * The ring is in video memory, and the card's page table stays off (the try
 * refuses if it is on). Linux keeps the ring in main memory behind the page
 * table; whether the processor takes one in video memory, as the copy engine
 * does (xr_engine.c), is one of the things this is to find out.
 *
 * Linux draws to and from pictures laid out in tiles ("1D tiled thin"). Here
 * the CPU has to write the texture and read what was drawn, so the first try
 * is with pictures laid out row after row ("linear aligned"; 256 across is a
 * multiple of 64, 256 down one of 8). That differs from Linux, and whether the
 * card accepts it is one of the things a run is to find out. If what it drew
 * is not right, the same is drawn again with both pictures in tiles, the CPU
 * finding each pixel's place in them (at()): tiles of 8x8 pixels in rows, and
 * within a tile first row after row (as understood, not confirmed: the Linux
 * files don't say), then in the order AMD's address library is remembered to
 * have for 32-bit pixels (this is the one: the iMac, 2026-12-26). The report says which
 * layout drew right; when a layout does not, the memory of one tile is logged,
 * and as every texel says where it is from, the card's order can be read off.
 *
 * Before that, what Linux's evergreen_gpu_init writes of the 3D engine by hand
 * once at start for a Turks (tiling and backend map, queue sizes and so on)
 * is written: setup_once(); each register is saved first and put back at the
 * end. Without it the first drawing hangs the iMac's card (twice, on
 * 2026-12-26, each time freshly switched on): the vertices or texels it asks
 * for never come, and status 0xb2707828 says its shaders wait for them.
 *
 * A hung engine is reset whole, as Linux does (reset_all()); the smaller reset
 * of a start leaves the part that fetches textures stuck, and nothing works
 * after it. If the drawing in rows hangs, that is done and the tiles are
 * tried; and an engine found hung is reset before the try begins.
 *
 * Registers, their order and the commands follow Linux radeon (MIT). 6.12:
 * evergreen.c (evergreen_cp_load_microcode, evergreen_cp_resume,
 * evergreen_cp_start, evergreen_gpu_init), r600.c (r600_ring_test), rv770.c
 * (r700_cp_stop), evergreend.h. 3.8, which still drew its copies with the 3D
 * engine: evergreen_blit_kms.c (set_default_state for CHIP_TURKS, set_shaders,
 * set_tex_resource, set_render_target, set_scissors, set_vtx_resource,
 * draw_auto, cp_set_surface_sync), evergreen_blit_shaders.c (xr_cp_state.h),
 * r600_blit_kms.c (r600_kms_blit_copy: the vertices and the order of a
 * copy's commands), radeon_blit_common.h (the kinds of drawing, the format).
 * Unlike 3.8, the default state is put in the ring itself, not in a buffer
 * of its own the ring points to.
 */
#include "xr_cp.h"
#include "xr_cp_ring.h"
#include "xr_cp_state.h"
#include "xr_regs.h"

#ifdef _KERNEL
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#else
#include <errno.h>
#include <stdio.h>
#include <string.h>
#endif

#define CONFIG_MEMSIZE		0x5428u		/* MB */
#define MC_VM_FB_LOCATION	0x2024u		/* first, last: 16 MB units */
#define HDP_FLUSH		0x5480u		/* CPU and card agree on memory */
#define VM_CONTEXT0_CNTL	0x1410u
#define VM_CONTEXT1_CNTL	0x1414u
#define  VM_ENABLE		(1u << 0)

#define GRBM_CNTL		0x8000u
#define GRBM_STATUS		0x8010u
#define  TA_BUSY		(1u << 14)	/* fetching textures, vertices */
#define GRBM_STATUS_SE0		0x8014u
#define SRBM_STATUS		0x0e50u
#define CP_STALLED_STAT1	0x8674u
#define CP_STALLED_STAT2	0x8678u
#define CP_BUSY_STAT		0x867cu
#define CP_STAT			0x8680u
#define  CP_BUSY		(1u << 29)
#define  CP_COHERENCY_BUSY	(1u << 28)
#define  GUI_ACTIVE		(1u << 31)	/* the engine has work */
#define GRBM_SOFT_RESET		0x8020u
#define  RESET_CP		(1u << 0)
#define  RESET_PA		(1u << 5)
#define  RESET_SPI		(1u << 8)
#define  RESET_SH		(1u << 9)
#define  RESET_SX		(1u << 10)
#define  RESET_VGT		(1u << 14)
/* The rest of the 3D engine, for one that hangs (Linux's
 * evergreen_gpu_soft_reset): what draws pixels, and what fetches textures. */
#define  RESET_CB		(1u << 1)
#define  RESET_DB		(1u << 3)
#define  RESET_SC		(1u << 6)
#define  RESET_TC		(1u << 11)
#define  RESET_TA		(1u << 12)
#define  RESET_VC		(1u << 13)
#define WAIT_UNTIL		0x8040u		/* what follows waits until */
#define  WAIT_CP_DMA_IDLE	(1u << 8)
#define  WAIT_3D_IDLE		(1u << 15)
#define SCRATCH_REG0		0x8500u		/* seven of them, for anyone */
#define SCRATCH_UMSK		0x8540u
#define SCRATCH_ADDR		0x8544u
#define CP_SEM_WAIT_TIMER	0x85bcu
#define CP_SEM_INCOMPLETE	0x85c8u
#define CP_ME_CNTL		0x86d8u
#define  CP_ME_HALT		(1u << 28)
#define  CP_PFP_HALT		(1u << 26)
#define CP_RB_RPTR		0x8700u		/* words */
#define CP_RB_WPTR_DELAY	0x8704u
#define CP_QUEUE_THRESHOLDS	0x8760u
#define CP_MEQ_THRESHOLDS	0x8764u
#define CP_RB_BASE		0xc100u		/* address / 256 */
#define CP_RB_CNTL		0xc104u		/* log2(bytes / 8); a block's << 8 */
#define  RB_NO_UPDATE		(1u << 27)	/* no copy of the read pointer in memory */
#define  RB_RPTR_WR_ENA		(1u << 31)
#define CP_RB_RPTR_WR		0xc108u
#define CP_RB_RPTR_ADDR		0xc10cu
#define CP_RB_RPTR_ADDR_HI	0xc110u
#define CP_RB_WPTR		0xc114u		/* words */
#define CP_PFP_UCODE_ADDR	0xc150u
#define CP_PFP_UCODE_DATA	0xc154u
#define CP_ME_RAM_RADDR		0xc158u
#define CP_ME_RAM_WADDR		0xc15cu
#define CP_ME_RAM_DATA		0xc160u
#define CP_DEBUG		0xc1fcu

/* Of the 3D engine, written through the ring but not part of a drawing
 * context: these stay as written, so they are among the kept. */
#define VGT_PRIMITIVE_TYPE	0x8958u
#define  DI_PT_TRILIST		0x04u
#define  DI_PT_RECTLIST		0x11u	/* three corners of a rectangle */
#define VGT_INDEX_TYPE		0x895cu		/* (0: 16-bit) */
#define VGT_NUM_INSTANCES	0x8974u
#define SQ_CONFIG		0x8c00u		/* and ten more, to 0x8c28 */
#define  VC_ENABLE		(1u << 0)
#define  EXPORT_SRC_C		(1u << 1)
#define  VS_PRIO(x)		((uint32_t)(x) << 26)
#define  GS_PRIO(x)		((uint32_t)(x) << 28)
#define  ES_PRIO(x)		((uint32_t)(x) << 30)
#define SQ_DYN_GPR_CNTL_PS_FLUSH_REQ 0x8d8cu
#define SQ_LDS_RESOURCE_MGMT	0x8e2cu

/* Of the 3D engine, written by hand (setup_once()). */
#define GRBM_GFX_INDEX		0x802cu		/* which of its instances are meant */
#define  SE_INDEX(x)		((uint32_t)(x) << 16)
#define  INSTANCE_BROADCAST_WRITES (1u << 30)
#define  SE_BROADCAST_WRITES	(1u << 31)
#define CP_PERFMON_CNTL		0x87fcu
#define VGT_CACHE_INVALIDATION	0x88c4u
#define VGT_GS_VERTEX_REUSE	0x88d4u
#define PA_CL_ENHANCE		0x8a14u
#define PA_SU_LINE_STIPPLE_VALUE 0x8a60u
#define PA_SC_LINE_STIPPLE_STATE 0x8b10u
#define PA_SC_FORCE_EOV_MAX_CNTS 0x8b24u
#define PA_SC_FIFO_SIZE		0x8bccu
#define SQ_MS_FIFO_SIZES	0x8cf0u
#define SX_EXPORT_BUFFER_SIZES	0x900cu
#define SX_DEBUG_1		0x9058u
#define  ENABLE_NEW_SMX_ADDRESS	(1u << 16)
#define SPI_CONFIG_CNTL		0x9100u
#define SPI_CONFIG_CNTL_1	0x913cu
#define TA_CNTL_AUX		0x9508u
#define CC_RB_BACKEND_DISABLE	0x98f4u		/* read only: bits 16-23 */
#define GB_ADDR_CONFIG		0x98f8u
#define  TURKS_GB_ADDR_CONFIG	0x02010002u
#define GB_BACKEND_MAP		0x98fcu
/* Which of the textures' caches are off: none, says Linux. */
#define CGTS_SYS_TCC_DISABLE	0x3f90u
#define CGTS_USER_SYS_TCC_DISABLE 0x3f94u
#define CGTS_TCC_DISABLE	0x9148u
#define CGTS_USER_TCC_DISABLE	0x914cu
#define CB_PERF_CTR0_SEL_0	0x9a20u		/* eight, to 0x9a3c */
#define SQ_ALU_CONST_BUFFER_SIZE_PS_0 0x28140u	/* to 0x281fc */
#define VGT_VERTEX_REUSE_BLOCK_CNTL 0x28c58u
#define VGT_OUT_DEALLOC_CNTL	0x28c5cu
#define SQ_ALU_CONST_BUFFER_SIZE_HS_0 0x28f80u	/* to 0x28ffc */
/* A Turks, as Linux's evergreen_gpu_init has it. */
#define TURKS_BACKENDS		2u
#define TURKS_ALL_BACKENDS	8u		/* EVERGREEN_MAX_BACKENDS */
#define TURKS_GPRS		256u
#define TURKS_THREADS		248u
#define TURKS_STACK_ENTRIES	256u

/* Of a drawing context: set through the ring only, and gone with the reset
 * the next start does. Nothing to put back. */
#define PA_SC_SCREEN_SCISSOR_TL	0x28030u
#define PA_SC_WINDOW_SCISSOR_TL	0x28204u
#define PA_SC_GENERIC_SCISSOR_TL 0x28240u
#define SQ_PGM_START_PS		0x28840u
#define SQ_PGM_START_VS		0x2885cu
#define CB_COLOR0_BASE		0x28c60u	/* and 14 more: the picture drawn to */
#define  CB_FORMAT_8888		(0x1au << 2)
#define  CB_ARRAY_MODE(x)	((uint32_t)(x) << 8)
#define  CB_EXPORT_NORM		(1u << 24)
#define TEX_FORMAT_8888		0x1au
#define TEX_ARRAY_MODE(x)	((uint32_t)(x) << 28)

/* How a picture lies in memory. */
#define ARRAY_LINEAR_ALIGNED	1u
#define ARRAY_1D_TILED_THIN1	2u		/* what Linux draws with */
/* The first tried. Not Linux's: see the top of this file. */
#define ARRAY_FIRST		ARRAY_LINEAR_ALIGNED

/* A command: its kind, and how many words follow its first. */
#define PACKET3(op, n)		((3u << 30) | (((op) & 0xffu) << 8) | \
				    (((n) & 0x3fffu) << 16))
#define P3_NOP			0x10u
#define P3_CLEAR_STATE		0x12u		/* a context as the preamble had it */
#define P3_MODE_CONTROL		0x18u
#define P3_CONTEXT_CONTROL	0x28u
#define P3_INDEX_TYPE		0x2au
#define P3_DRAW_INDEX_AUTO	0x2du		/* vertices 0, 1, 2, ... */
#define  DI_SRC_SEL_AUTO_INDEX	2u
#define P3_NUM_INSTANCES	0x2fu
#define P3_INDIRECT_BUFFER	0x32u		/* run commands elsewhere */
#define P3_WAIT_REG_MEM		0x3cu
#define  WAIT_EQUAL		3u
#define  WAIT_IN_MEMORY		(1u << 4)
#define P3_EVENT_WRITE_EOP	0x47u		/* once all before is done */
#define  CACHE_FLUSH_AND_INV_EVENT_TS 0x14u
#define  EVENT_INDEX_EOP	(5u << 8)
#define  EOP_INTERRUPT		(2u << 24)	/* after the write */
#define  EOP_DATA_32		(1u << 29)
#define P3_CP_DMA		0x41u		/* copy memory */
#define  CP_DMA_SYNC		(1u << 31)
#define P3_SURFACE_SYNC		0x43u		/* caches and memory agree */
#define  CB0_DEST_BASE_ENA	(1u << 6)
#define  FULL_CACHE_ENA		(1u << 20)	/* all of a cache (RV770 and later) */
#define  TC_ACTION_ENA		(1u << 23)	/* textures */
#define  VC_ACTION_ENA		(1u << 24)	/* vertices */
#define  CB_ACTION_ENA		(1u << 25)	/* what was drawn */
#define  SH_ACTION_ENA		(1u << 27)	/* shaders */
#define P3_ME_INITIALIZE	0x44u
#define P3_PREAMBLE_CNTL	0x4au
#define  PREAMBLE_BEGIN_CLEAR_STATE (2u << 28)
#define  PREAMBLE_END_CLEAR_STATE (3u << 28)
#define P3_SET_CONFIG_REG	0x68u		/* registers 0x8000-0xabff */
#define  CONFIG_REG_FIRST	0x8000u
#define P3_SET_CONTEXT_REG	0x69u		/* 0x28000-0x28fff */
#define  CONTEXT_REG_FIRST	0x28000u
#define P3_SET_RESOURCE		0x6du		/* textures, vertex buffers: 8 words each */
#define  RESOURCE_TEXTURE0	0u
#define  RESOURCE_VERTICES0	0x580u
#define P3_SET_SAMPLER		0x6eu
#define P3_SET_CTL_CONST	0x6fu

#define RING_WORDS		(1u << 14)	/* 64 KB */
#define RING_CNTL		((9u << 8) | 13u)	/* blocks of 4 KB; 64 KB */
#define CONTEXTS		8u		/* Turks has that many */

/* The two pictures: square, 32 bits a pixel. */
#define PIC			256u
#define PIC_BYTES		(PIC * PIC * 4)
/* The rectangle: where in the picture, how large, from where in the texture.
 * From a place that is no whole number of tiles away: copied a tile at a
 * time, a wrong order within the tiles would not show. */
#define RECT_X			16u
#define RECT_Y			24u
#define RECT_W			128u
#define RECT_H			96u
#define RECT_S			75u
#define RECT_T			41u
/* The triangle's texels are those this far left of and above its pixels. */
#define TRI_DS			93u
#define TRI_DT			101u

/* Where things are in the scratch part. */
#define AT_RING			0u
#define AT_NOTES		(64u << 10)	/* what the card would copy out; unused */
#define AT_VS			(128u << 10)	/* the vertex shader */
#define AT_PS			(192u << 10)	/* the pixel shader */
#define AT_VERTICES		(256u << 10)	/* the rectangle's three */
#define AT_VERTICES_TRI		(AT_VERTICES + 256)	/* the triangle's */
#define AT_GUARD0		(320u << 10)	/* 64 KB nothing may change */
#define AT_FROM			(384u << 10)	/* the texture, 256 KB */
#define AT_GUARD1		(640u << 10)	/* 128 KB */
#define AT_TO			(768u << 10)	/* the picture drawn to, 256 KB */
#define AT_GUARD2		(1024u << 10)	/* 64 KB */
#define NEEDED			(2u << 20)
#define GUARD_WORDS		((64u << 10) / 4)

/* Put back at the end. (CP_ME_CNTL is left halted, whatever it was.) */
static const uint32_t kept[] = {
	GRBM_CNTL, CP_QUEUE_THRESHOLDS, CP_MEQ_THRESHOLDS, CP_SEM_WAIT_TIMER,
	CP_SEM_INCOMPLETE, CP_RB_WPTR_DELAY, CP_RB_RPTR_ADDR,
	CP_RB_RPTR_ADDR_HI, SCRATCH_ADDR, SCRATCH_UMSK, CP_RB_BASE, CP_DEBUG,
	CP_RB_CNTL, SCRATCH_REG0,
	/* Written through the ring: */
	SQ_CONFIG, SQ_CONFIG + 4, SQ_CONFIG + 8, SQ_CONFIG + 12, SQ_CONFIG + 16,
	SQ_CONFIG + 20, SQ_CONFIG + 24, SQ_CONFIG + 28, SQ_CONFIG + 32,
	SQ_CONFIG + 36, SQ_CONFIG + 40, SQ_DYN_GPR_CNTL_PS_FLUSH_REQ,
	SQ_LDS_RESOURCE_MGMT, VGT_PRIMITIVE_TYPE, VGT_INDEX_TYPE,
	VGT_NUM_INSTANCES
};
#define KEPT	(sizeof(kept) / sizeof(kept[0]))
_Static_assert(KEPT == XR_CP_KEPT, "xr_cp_ring.h has another number");

/*
 * What is written by hand besides (setup_once()): put back at
 * the end too, in this order, so that which instances are meant comes last.
 * Those from 0x28000 are a drawing context's, written by hand as Linux does.
 */
static const struct {
	uint32_t first, n;
} once[] = {
	{ CGTS_SYS_TCC_DISABLE, 2 }, { CGTS_TCC_DISABLE, 2 },
	{ GB_ADDR_CONFIG, 1 }, { GB_BACKEND_MAP, 1 }, { TA_CNTL_AUX, 1 },
	{ SX_DEBUG_1, 1 }, { SX_EXPORT_BUFFER_SIZES, 1 }, { PA_SC_FIFO_SIZE, 1 },
	{ SPI_CONFIG_CNTL, 1 }, { SPI_CONFIG_CNTL_1, 1 }, { CP_PERFMON_CNTL, 1 },
	{ SQ_MS_FIFO_SIZES, 1 }, { PA_SC_FORCE_EOV_MAX_CNTS, 1 },
	{ VGT_CACHE_INVALIDATION, 1 }, { VGT_GS_VERTEX_REUSE, 1 },
	{ PA_SU_LINE_STIPPLE_VALUE, 1 }, { PA_SC_LINE_STIPPLE_STATE, 1 },
	{ VGT_VERTEX_REUSE_BLOCK_CNTL, 1 }, { VGT_OUT_DEALLOC_CNTL, 1 },
	{ CB_PERF_CTR0_SEL_0, 8 },
	/* CB_COLOR0_BASE to CB_COLOR11_BASE */
	{ 0x28c60, 1 }, { 0x28c9c, 1 }, { 0x28cd8, 1 }, { 0x28d14, 1 },
	{ 0x28d50, 1 }, { 0x28d8c, 1 }, { 0x28dc8, 1 }, { 0x28e04, 1 },
	{ 0x28e40, 1 }, { 0x28e5c, 1 }, { 0x28e78, 1 }, { 0x28e94, 1 },
	{ SQ_ALU_CONST_BUFFER_SIZE_PS_0, 48 },
	{ SQ_ALU_CONST_BUFFER_SIZE_HS_0, 32 },
	{ PA_CL_ENHANCE, 1 }, { GRBM_GFX_INDEX, 1 }
};
#define ONCE	(4u + 17 + 8 + 12 + 48 + 32 + 2)
_Static_assert(ONCE == XR_CP_ONCE, "xr_cp_ring.h has another number");

/* The k-th of them; 0 after the last. */
static uint32_t
once_reg(unsigned k)
{
	unsigned i;

	for (i = 0; i < sizeof(once) / sizeof(once[0]); k -= once[i++].n)
		if (k < once[i].n)
			return (once[i].first + 4 * k);
	return (0);
}

/* (What all here works on, struct xr_cp_ring, is in xr_cp_ring.h: the try of
 * the card's page table, xr_gart.c, starts the processor with it too.) */

static void
say(const struct xr_cp_ring *c, const char *fmt, uint64_t a, uint64_t b)
{
	char line[160];

	if (c->hw->log == NULL)
		return;
	snprintf(line, sizeof(line), fmt, (unsigned long long)a,
	    (unsigned long long)b);
	c->hw->log(c->hw->arg, line);
}

static void
tell(const struct xr_cp_ring *c, const char *line)
{

	if (c->hw->log != NULL)
		c->hw->log(c->hw->arg, line);
}

/*
 * The card's registers are mapped for their first 128 KB only; those above
 * (the 3D engine's context registers, from 0x28000) are reached through the
 * index and data pair at the start, as Linux's r100_mm_rreg does.
 */
static uint32_t
rd(const struct xr_cp_ring *c, uint32_t r)
{

	if (r < XR_MMIO_SIZE)
		return (c->hw->rd(c->hw->arg, r));
	if (c->hw->rd_far != NULL)
		return (c->hw->rd_far(c->hw->arg, r));
	c->hw->wr(c->hw->arg, XR_MM_INDEX, r);
	return (c->hw->rd(c->hw->arg, XR_MM_DATA));
}

static void
wr(const struct xr_cp_ring *c, uint32_t r, uint32_t v)
{

	if (r < XR_MMIO_SIZE) {
		c->hw->wr(c->hw->arg, r, v);
		return;
	}
	if (c->hw->wr_far != NULL) {
		c->hw->wr_far(c->hw->arg, r, v);
		return;
	}
	c->hw->wr(c->hw->arg, XR_MM_INDEX, r);
	c->hw->wr(c->hw->arg, XR_MM_DATA, v);
}
static void wait_us(const struct xr_cp_ring *c, unsigned us) { c->hw->delay_us(c->hw->arg, us); }

static void
put(struct xr_cp_ring *c, uint32_t word)
{

	c->ring[c->wptr / XR_CP_PAGE_WORDS][c->wptr % XR_CP_PAGE_WORDS] = word;
	c->wptr = (c->wptr + 1) & (RING_WORDS - 1);
}

/* Run what was put, and wait until the processor has read it all. */
static bool
run(struct xr_cp_ring *c, unsigned most_ms)
{
	unsigned waited;

	wr(c, HDP_FLUSH, 1);
	wr(c, CP_RB_WPTR, c->wptr);
	(void)rd(c, CP_RB_WPTR);
	for (waited = 0; waited < most_ms * 20; waited++) {
		if ((rd(c, CP_RB_RPTR) & (RING_WORDS - 1)) == c->wptr)
			return (true);
		wait_us(c, 50);
	}
	say(c, "it stopped reading: at word %llu of %llu",
	    rd(c, CP_RB_RPTR) & (RING_WORDS - 1), c->wptr);
	say(c, "  status 0x%llx, processor control 0x%llx", rd(c, GRBM_STATUS),
	    rd(c, CP_ME_CNTL));
	return (false);
}

/* Run what was put, and wait until the engine has nothing left to do. */
static bool
run_to_rest(struct xr_cp_ring *c, unsigned most_ms)
{
	unsigned waited;

	if (!run(c, most_ms))
		return (false);
	for (waited = 0; waited < most_ms * 20; waited++) {
		if ((rd(c, GRBM_STATUS) & GUI_ACTIVE) == 0)
			return (true);
		wait_us(c, 50);
	}
	say(c, "the engine does not come to rest: status 0x%llx, ring read to"
	    " word %llu", rd(c, GRBM_STATUS),
	    rd(c, CP_RB_RPTR) & (RING_WORDS - 1));
	say(c, "  of %llu; processor control 0x%llx", c->wptr,
	    rd(c, CP_ME_CNTL));
	return (false);
}

static void
put_all(struct xr_cp_ring *c, const uint32_t *words, size_t n)
{
	size_t i;

	for (i = 0; i < n; i++)
		put(c, words[i]);
}

/* What follows sets n registers of a drawing context, from this one on. */
static void
put_context(struct xr_cp_ring *c, uint32_t reg, uint32_t n)
{

	put(c, PACKET3(P3_SET_CONTEXT_REG, n));
	put(c, (reg - CONTEXT_REG_FIRST) >> 2);
}

static void
put_config(struct xr_cp_ring *c, uint32_t reg, uint32_t n)
{

	put(c, PACKET3(P3_SET_CONFIG_REG, n));
	put(c, (reg - CONFIG_REG_FIRST) >> 2);
}

/* The card's caches of this memory are to agree with it. */
static void
put_sync(struct xr_cp_ring *c, uint32_t what, uint32_t bytes, uint64_t addr)
{

	put(c, PACKET3(P3_SURFACE_SYNC, 3));
	put(c, what);
	put(c, (bytes + 255) >> 8);
	put(c, (uint32_t)(addr >> 8));
	put(c, 10);			/* (how often it looks) */
}

/* What Linux sends once after the start (evergreen_cp_start): the state a
 * context is cleared to, a context cleared to it, and three more. */
static void
put_clear_state(struct xr_cp_ring *c)
{

	put(c, PACKET3(P3_PREAMBLE_CNTL, 0));
	put(c, PREAMBLE_BEGIN_CLEAR_STATE);
	put_all(c, xr_cp_default_state, XR_CP_DEFAULT_STATE_WORDS);
	put(c, PACKET3(P3_PREAMBLE_CNTL, 0));
	put(c, PREAMBLE_END_CLEAR_STATE);
	put(c, PACKET3(P3_CLEAR_STATE, 0));
	put(c, 0);
	put(c, PACKET3(P3_SET_CTL_CONST, 2));	/* SQ_VTX_BASE_VTX_LOC */
	put(c, 0);
	put(c, 0);
	put(c, 0);
	put(c, PACKET3(P3_SET_CTL_CONST, 3));	/* "clear consts" */
	put(c, 0xbc4);
	put(c, 0xffffffff);
	put(c, 0xffffffff);
	put(c, 0xffffffff);
	put_context(c, 0x28c58, 2);		/* VGT_VERTEX_REUSE_BLOCK_CNTL */
	put(c, 0xe);
	put(c, 0x10);
}

/* What Linux 3.8 sent before each of its copies (set_default_state, with a
 * Turks's numbers; set_shaders). */
static void
put_copy_state(struct xr_cp_ring *c)
{

	put(c, PACKET3(P3_CLEAR_STATE, 0));
	put(c, 0);
	put_config(c, SQ_DYN_GPR_CNTL_PS_FLUSH_REQ, 1);
	put(c, 0);
	put_config(c, SQ_LDS_RESOURCE_MGMT, 1);
	put(c, 0x10001000);
	put_config(c, SQ_CONFIG, 11);
	put(c, VC_ENABLE | EXPORT_SRC_C | VS_PRIO(1) | GS_PRIO(2) | ES_PRIO(3));
	put(c, 93u | 46u << 16 | 4u << 28);	/* registers: PS, VS, temporary */
	put(c, 31u | 31u << 16);		/* GS, ES */
	put(c, 23u | 23u << 16);		/* HS, LS */
	put(c, 0);
	put(c, 0);
	put(c, 128u | 20u << 8 | 20u << 16 | 20u << 24);	/* threads */
	put(c, 20u | 20u << 8);
	put(c, 42u | 42u << 16);		/* stack entries */
	put(c, 42u | 42u << 16);
	put(c, 42u | 42u << 16);
	put(c, PACKET3(P3_CONTEXT_CONTROL, 1));
	put(c, 0x80000000);
	put(c, 0x80000000);
	put(c, PACKET3(P3_SET_CTL_CONST, 2));	/* SQ_VTX_BASE_VTX_LOC */
	put(c, 0);
	put(c, 0);
	put(c, 0);
	put(c, PACKET3(P3_SET_SAMPLER, 3));	/* the nearest texel, no blend */
	put(c, 0);
	put(c, 0x12);
	put(c, 0);
	put(c, 0);
	put(c, PACKET3(P3_MODE_CONTROL, 0));	/* ("DX10/11 mode") */
	put(c, 1);
	/* (Linux: a buffer of its own with these, pointed to.) */
	put_all(c, xr_cp_default_state, XR_CP_DEFAULT_STATE_WORDS);

	put_context(c, SQ_PGM_START_VS, 3);
	put(c, (uint32_t)((c->base + AT_VS) >> 8));
	put(c, 2);
	put(c, 0);
	put_context(c, SQ_PGM_START_PS, 4);
	put(c, (uint32_t)((c->base + AT_PS) >> 8));
	put(c, 1);
	put(c, 0);
	put(c, 2);
	put_sync(c, SH_ACTION_ENA, 512, c->base + AT_VS);
}

/* A layout to try. */
struct layout {
	enum xr_cp_layout is;
	uint32_t mode;
	bool blocks;
	const char *name;
};

static const struct layout layouts[] = {
	{ XR_CP_LINEAR, ARRAY_FIRST, false, "row after row" },
	{ XR_CP_TILED_ROWS, ARRAY_1D_TILED_THIN1, false, "tiles of rows" },
	{ XR_CP_TILED_BLOCKS, ARRAY_1D_TILED_THIN1, true, "tiles of blocks" }
};
#define LAYOUTS	(sizeof(layouts) / sizeof(layouts[0]))

/*
 * Which word of a picture's memory a pixel is. In tiles ("1D tiled thin"):
 * tiles of 8x8 pixels, row after row of tiles, each 64 words. Within a tile,
 * either row after row (as understood, not confirmed), or 4 across, then 2
 * down, then those 4x2 blocks 2 across and 4 down: the bits of the place are
 * x0 x1 y0 x2 y1 y2, as AMD's address library is remembered to have it for
 * 32-bit pixels that can be shown (not in the Linux files; the iMac's card
 * drew right in it, 2026-12-26).
 */
static uint32_t
at(const struct layout *l, uint32_t x, uint32_t y)
{
	uint32_t in;

	if (l->mode != ARRAY_1D_TILED_THIN1)
		return (y * PIC + x);
	if (l->blocks)
		in = (x & 3) | (y & 1) << 2 | (x & 4) << 1 | (y & 6) << 3;
	else
		in = (y & 7) * 8 + (x & 7);
	return (((y / 8) * (PIC / 8) + x / 8) * 64 + in);
}

/* The texture: every texel says where it is. The picture drawn to, before. */
static uint32_t
texel(uint32_t x, uint32_t y)
{

	return (0xff000000u | y << 16 | x << 8 | ((x * 3 + y * 5) & 0xff));
}

static uint32_t ground(uint32_t x, uint32_t y) { return (0x00550000u | y << 8 | x); }
static uint32_t guard(uint32_t i) { return (0x6d000000u | i); }

/* The triangle's corners in the picture. */
static const int32_t tri[3][2] = { { 152, 128 }, { 244, 160 }, { 176, 244 } };

/*
 * A pixel and the triangle: 1 if it is inside and 2 pixels or more from every
 * edge, -1 if 2 or more outside, 0 if too near an edge to say what the card
 * should have done. Whole numbers only: places are doubled, a pixel's middle
 * is odd.
 */
static int
in_triangle(uint32_t x, uint32_t y)
{
	int64_t px = 2 * (int64_t)x + 1, py = 2 * (int64_t)y + 1;
	int64_t ex, ey, e, area;
	bool deep = true, outside = false;
	unsigned i, j;

	if ((int32_t)x < 152 - 2 || (int32_t)x >= 244 + 2 ||
	    (int32_t)y < 128 - 2 || (int32_t)y >= 244 + 2)
		return (-1);
	area = (int64_t)(tri[1][0] - tri[0][0]) * (tri[2][1] - tri[0][1]) -
	    (int64_t)(tri[1][1] - tri[0][1]) * (tri[2][0] - tri[0][0]);
	for (i = 0; i < 3; i++) {
		j = (i + 1) % 3;
		ex = 2 * (int64_t)(tri[j][0] - tri[i][0]);
		ey = 2 * (int64_t)(tri[j][1] - tri[i][1]);
		e = ex * (py - 2 * tri[i][1]) - ey * (px - 2 * tri[i][0]);
		if (area < 0)
			e = -e;
		/* (e is the distance from the edge's line, times twice the
		 * doubled edge's length.) */
		if (e * e < 16 * (ex * ex + ey * ey))
			deep = false;
		else if (e < 0)
			outside = true;
		if (e < 0)
			deep = false;
	}
	return (deep ? 1 : outside ? -1 : 0);
}

/* A whole number from 0 to 2^24 as the card's 32-bit floating point. */
static uint32_t
float_of(uint32_t n)
{
	uint32_t e;

	if (n == 0)
		return (0);
	for (e = 23; (n >> e) == 0; e--)
		;
	return ((127 + e) << 23 | ((n << (23 - e)) & 0x7fffffu));
}

/* A vertex as the shaders take it: a place in the picture, one in the texture. */
static void
vertex(struct xr_cp_ring *c, uint32_t where, unsigned i, uint32_t x, uint32_t y,
    uint32_t s, uint32_t t)
{
	volatile uint32_t *v = c->mem + where / 4 + i * 4;

	v[0] = float_of(x);
	v[1] = float_of(y);
	v[2] = float_of(s);
	v[3] = float_of(t);
}

/* All a drawing reads and writes, as before any. */
static void
prepare(struct xr_cp_ring *c, const struct layout *l)
{
	uint32_t i, x, y;

	for (i = 0; i < 64; i++) {
		c->mem[AT_VS / 4 + i] = i < XR_CP_VS_WORDS ? xr_cp_vs[i] : 0;
		c->mem[AT_PS / 4 + i] = i < XR_CP_PS_WORDS ? xr_cp_ps[i] : 0;
	}
	/* The rectangle as Linux gives one (r600_kms_blit_copy): top left,
	 * bottom left, bottom right. */
	vertex(c, AT_VERTICES, 0, RECT_X, RECT_Y, RECT_S, RECT_T);
	vertex(c, AT_VERTICES, 1, RECT_X, RECT_Y + RECT_H, RECT_S,
	    RECT_T + RECT_H);
	vertex(c, AT_VERTICES, 2, RECT_X + RECT_W, RECT_Y + RECT_H,
	    RECT_S + RECT_W, RECT_T + RECT_H);
	for (i = 0; i < 3; i++)
		vertex(c, AT_VERTICES_TRI, i, (uint32_t)tri[i][0],
		    (uint32_t)tri[i][1], (uint32_t)tri[i][0] - TRI_DS,
		    (uint32_t)tri[i][1] - TRI_DT);
	for (y = 0; y < PIC; y++)
		for (x = 0; x < PIC; x++) {
			c->mem[AT_FROM / 4 + at(l, x, y)] = texel(x, y);
			c->mem[AT_TO / 4 + at(l, x, y)] = ground(x, y);
		}
	for (i = 0; i < GUARD_WORDS; i++) {
		c->mem[AT_GUARD0 / 4 + i] = guard(i);
		c->mem[AT_GUARD1 / 4 + i] = guard(i);
		c->mem[AT_GUARD1 / 4 + GUARD_WORDS + i] = guard(i);
		c->mem[AT_GUARD2 / 4 + i] = guard(i);
	}
}

/*
 * One drawing of three vertices, in the order Linux 3.8 sent a copy's
 * (r600_blit_kms.c, r600_kms_blit_copy):
 * the texture, the picture drawn to, what of it may be drawn on, the
 * vertices, the drawing itself, and what was drawn out of the card's caches.
 */
static void
put_drawing(struct xr_cp_ring *c, const struct layout *l, uint32_t kind,
    uint32_t vertices, uint32_t x1, uint32_t y1, uint32_t x2, uint32_t y2)
{
	const uint64_t from = c->base + AT_FROM, to = c->base + AT_TO;
	const uint64_t vb = c->base + vertices;

	/* set_tex_resource */
	put_sync(c, TC_ACTION_ENA, PIC_BYTES, from);
	put(c, PACKET3(P3_SET_RESOURCE, 8));
	put(c, RESOURCE_TEXTURE0);
	put(c, 1u | ((PIC >> 3) - 1) << 6 | (PIC - 1) << 18);	/* 2D; pitch; width */
	put(c, (PIC - 1) | TEX_ARRAY_MODE(l->mode));
	put(c, (uint32_t)(from >> 8));
	put(c, (uint32_t)(from >> 8));
	put(c, 0u << 16 | 1u << 19 | 2u << 22 | 3u << 25);	/* its four as they are */
	put(c, 0);
	put(c, 0);
	put(c, TEX_FORMAT_8888 | 2u << 30);		/* (a texture, valid) */

	/* set_render_target */
	put_context(c, CB_COLOR0_BASE, 15);
	put(c, (uint32_t)(to >> 8));
	put(c, PIC / 8 - 1);
	put(c, PIC * PIC / 64 - 1);
	put(c, 0);
	put(c, CB_FORMAT_8888 | CB_EXPORT_NORM | CB_ARRAY_MODE(l->mode));
	put(c, 0);
	put(c, (PIC - 1) | (PIC - 1) << 16);
	put(c, 0);
	put(c, 0);
	put(c, 0);
	put(c, 0);
	put(c, 0);
	put(c, 0);
	put(c, 0);
	put(c, 0);

	/* set_scissors */
	put_context(c, PA_SC_SCREEN_SCISSOR_TL, 2);
	put(c, x1 | y1 << 16);
	put(c, x2 | y2 << 16);
	put_context(c, PA_SC_GENERIC_SCISSOR_TL, 2);
	put(c, x1 | y1 << 16 | 1u << 31);
	put(c, x2 | y2 << 16);
	put_context(c, PA_SC_WINDOW_SCISSOR_TL, 2);
	put(c, x1 | y1 << 16 | 1u << 31);
	put(c, x2 | y2 << 16);

	/* set_vtx_resource */
	put(c, PACKET3(P3_SET_RESOURCE, 8));
	put(c, RESOURCE_VERTICES0);
	put(c, (uint32_t)vb);
	put(c, 48 - 1);
	put(c, ((uint32_t)(vb >> 32) & 0xff) | 16u << 8);	/* 16 bytes each */
	put(c, 0u << 3 | 1u << 6 | 2u << 9 | 3u << 12);
	put(c, 0);
	put(c, 0);
	put(c, 0);
	put(c, 3u << 30);				/* (a buffer, valid) */
	put_sync(c, VC_ACTION_ENA, 48, vb);

	/* draw_auto */
	put_config(c, VGT_PRIMITIVE_TYPE, 1);
	put(c, kind);
	put(c, PACKET3(P3_INDEX_TYPE, 0));
	put(c, 0);
	put(c, PACKET3(P3_NUM_INSTANCES, 0));
	put(c, 1);
	put(c, PACKET3(P3_DRAW_INDEX_AUTO, 1));
	put(c, 3);
	put(c, DI_SRC_SEL_AUTO_INDEX);

	put_sync(c, CB_ACTION_ENA | CB0_DEST_BASE_ENA, PIC_BYTES, to);
}

/* The memory of the tile where the rectangle begins (in rows: of its first
 * 8x8 pixels), for whoever reads the log to see what the card made of it. */
static void
show_tile(const struct xr_cp_ring *c, const struct layout *l)
{
	const volatile uint32_t *p = c->mem + AT_TO / 4;
	char line[160];
	uint32_t i, k, w[8];

	snprintf(line, sizeof(line), "  %s: the memory of the 8x8 pixels at"
	    " %u,%u, a texel being 0xffYYXX..:", l->name, RECT_X, RECT_Y);
	tell(c, line);
	for (i = 0; i < 8; i++) {
		for (k = 0; k < 8; k++)
			w[k] = l->mode == ARRAY_1D_TILED_THIN1 ?
			    p[at(l, RECT_X, RECT_Y) + i * 8 + k] :
			    p[(RECT_Y + i) * PIC + RECT_X + k];
		snprintf(line, sizeof(line), "    %08x %08x %08x %08x %08x %08x"
		    " %08x %08x", w[0], w[1], w[2], w[3], w[4], w[5], w[6],
		    w[7]);
		tell(c, line);
	}
}

/*
 * The picture drawn to: the rectangle's pixels are the texture's, so are
 * those well inside the triangle once it is drawn, and all others, but
 * those too near the triangle's edges to say, are as they were.
 */
static bool
picture_is(const struct xr_cp_ring *c, const struct layout *l, bool triangle,
    const char *what)
{
	const volatile uint32_t *p = c->mem + AT_TO / 4;
	uint32_t x, y, want, got, wrong = 0, fx = 0, fy = 0, fgot = 0, fwant = 0;
	char line[160];
	int in;

	for (y = 0; y < PIC; y++)
		for (x = 0; x < PIC; x++) {
			if (x >= RECT_X && x < RECT_X + RECT_W && y >= RECT_Y &&
			    y < RECT_Y + RECT_H)
				want = texel(x - RECT_X + RECT_S,
				    y - RECT_Y + RECT_T);
			else {
				in = triangle ? in_triangle(x, y) : -1;
				if (in == 0)
					continue;
				want = in > 0 ? texel(x - TRI_DS, y - TRI_DT) :
				    ground(x, y);
			}
			got = p[at(l, x, y)];
			if (got != want && wrong++ == 0) {
				fx = x;
				fy = y;
				fgot = got;
				fwant = want;
			}
		}
	if (wrong != 0) {
		snprintf(line, sizeof(line), "%s, %s: %u pixels wrong, the first"
		    " at %u,%u: 0x%08x, not 0x%08x", l->name, what, wrong, fx,
		    fy, fgot, fwant);
		tell(c, line);
		show_tile(c, l);
	}
	return (wrong == 0);
}

/* The texture is as it was, and so is what lies around the two pictures. */
static bool
others_kept(const struct xr_cp_ring *c, const struct layout *l)
{
	static const uint32_t guards[] = { AT_GUARD0, AT_GUARD1,
	    AT_GUARD1 + GUARD_WORDS * 4, AT_GUARD2 };
	uint32_t i, g, x, y, wrong = 0, first = 0;

	for (g = 0; g < sizeof(guards) / sizeof(guards[0]); g++)
		for (i = 0; i < GUARD_WORDS; i++)
			if (c->mem[guards[g] / 4 + i] != guard(i) && wrong++ == 0)
				first = guards[g] + i * 4;
	for (y = 0; y < PIC; y++)
		for (x = 0; x < PIC; x++)
			if (c->mem[AT_FROM / 4 + at(l, x, y)] != texel(x, y) &&
			    wrong++ == 0)
				first = AT_FROM + at(l, x, y) * 4;
	if (wrong != 0)
		say(c, "memory it was not to write changed: %llu words, the"
		    " first 0x%llx bytes into the scratch part", wrong, first);
	return (wrong == 0);
}

static void
load(const struct xr_cp_ring *c, uint32_t at, uint32_t data, const uint8_t *file,
    size_t bytes)
{
	size_t i;

	wr(c, at, 0);
	for (i = 0; i + 3 < bytes; i += 4)
		wr(c, data, (uint32_t)file[i] << 24 | (uint32_t)file[i + 1] << 16 |
		    (uint32_t)file[i + 2] << 8 | file[i + 3]);
}

/* Halted, an empty ring, and the registers as they were. */
static void
stop(struct xr_cp_ring *c, struct xr_cp_report *rep)
{
	unsigned i;

	wr(c, CP_ME_CNTL, CP_ME_HALT | CP_PFP_HALT);
	wr(c, SCRATCH_UMSK, 0);
	wait_us(c, 50);
	wr(c, CP_RB_CNTL, RING_CNTL | RB_NO_UPDATE | RB_RPTR_WR_ENA);
	wr(c, CP_RB_RPTR_WR, 0);
	wr(c, CP_RB_WPTR, 0);
	for (i = 0; i < KEPT; i++)
		wr(c, kept[i], c->was[i]);
	for (i = 0; c->once_saved && i < ONCE && once_reg(i) != 0; i++)
		wr(c, once_reg(i), c->once_was[i]);
	rep->restored = true;
	for (i = 0; c->once_saved && i < ONCE && once_reg(i) != 0; i++)
		if (rd(c, once_reg(i)) != c->once_was[i]) {
			say(c, "register 0x%llx reads 0x%llx,", once_reg(i),
			    rd(c, once_reg(i)));
			say(c, "  not 0x%llx as before", c->once_was[i], 0);
			rep->restored = false;
		}
	for (i = 0; i < KEPT; i++)
		if (rd(c, kept[i]) != c->was[i]) {
			say(c, "register 0x%llx reads 0x%llx,", kept[i],
			    rd(c, kept[i]));
			say(c, "  not 0x%llx as before", c->was[i], 0);
			rep->restored = false;
		}
	if ((rd(c, CP_ME_CNTL) & (CP_ME_HALT | CP_PFP_HALT)) !=
	    (CP_ME_HALT | CP_PFP_HALT)) {
		say(c, "it would not halt: control 0x%llx, status 0x%llx",
		    rd(c, CP_ME_CNTL), rd(c, GRBM_STATUS));
		rep->restored = false;
	}
	say(c, rep->restored ? "halted; its other registers are as they were" :
	    "halted, but its registers are NOT as they were", 0, 0);
}

/* What the engine is at, for whoever reads the log. */
static void
show_status(const struct xr_cp_ring *c)
{

	say(c, "  engine 0x%llx, its shaders' half 0x%llx", rd(c, GRBM_STATUS),
	    rd(c, GRBM_STATUS_SE0));
	say(c, "  memory and bus 0x%llx, processor 0x%llx", rd(c, SRBM_STATUS),
	    rd(c, CP_STAT));
	say(c, "  it waits for 0x%llx, 0x%llx", rd(c, CP_STALLED_STAT1),
	    rd(c, CP_STALLED_STAT2));
	say(c, "  it is busy with 0x%llx", rd(c, CP_BUSY_STAT), 0);
}

/*
 * The whole 3D engine reset, as Linux does with one that hangs
 * (evergreen_gpu_soft_reset_gfx). Linux keeps the screen from reading its
 * picture meanwhile; the display isn't touched here. False if the engine
 * still isn't at rest.
 */
static bool
reset_all(const struct xr_cp_ring *c)
{
	uint32_t status;

	say(c, "resetting the whole 3D engine", 0, 0);
	show_status(c);
	wr(c, CP_ME_CNTL, CP_ME_HALT | CP_PFP_HALT);
	wr(c, GRBM_SOFT_RESET, RESET_CP | RESET_CB | RESET_DB | RESET_PA |
	    RESET_SC | RESET_SPI | RESET_SH | RESET_SX | RESET_TC | RESET_TA |
	    RESET_VC | RESET_VGT);
	(void)rd(c, GRBM_SOFT_RESET);
	wait_us(c, 50);
	wr(c, GRBM_SOFT_RESET, 0);
	(void)rd(c, GRBM_SOFT_RESET);
	wait_us(c, 100);
	status = rd(c, GRBM_STATUS);
	say(c, "after the reset:", 0, 0);
	show_status(c);
	return ((status & (GUI_ACTIVE | CP_BUSY | TA_BUSY)) == 0);
}

/* Start, or start again: what Linux sets of the card for it, a reset of the
 * processor and what it feeds, the ring empty, and the command that starts
 * it. */
static bool
start(struct xr_cp_ring *c)
{

	wr(c, CP_ME_CNTL, CP_ME_HALT | CP_PFP_HALT);	/* (if it ran) */
	wr(c, SCRATCH_UMSK, 0);
	wait_us(c, 50);
	wr(c, GRBM_CNTL, 0xff);
	wr(c, CP_QUEUE_THRESHOLDS, 0x16u | (0x2bu << 8));
	wr(c, CP_MEQ_THRESHOLDS, 0x30);
	wr(c, GRBM_SOFT_RESET, RESET_CP | RESET_PA | RESET_SH | RESET_VGT |
	    RESET_SPI | RESET_SX);
	(void)rd(c, GRBM_SOFT_RESET);
	wait_us(c, 15000);
	wr(c, GRBM_SOFT_RESET, 0);
	(void)rd(c, GRBM_SOFT_RESET);
	wr(c, CP_RB_CNTL, RING_CNTL);
	wr(c, CP_SEM_WAIT_TIMER, 0);
	wr(c, CP_SEM_INCOMPLETE, 0);
	wr(c, CP_RB_WPTR_DELAY, 0);
	wr(c, CP_RB_CNTL, RING_CNTL | RB_RPTR_WR_ENA);
	wr(c, CP_RB_RPTR_WR, 0);
	wr(c, CP_RB_WPTR, 0);
	c->wptr = 0;
	wr(c, CP_RB_RPTR_ADDR, (uint32_t)c->rptr_at & 0xfffffffcu);
	wr(c, CP_RB_RPTR_ADDR_HI, (uint32_t)(c->rptr_at >> 32) & 0xff);
	wr(c, SCRATCH_ADDR, (uint32_t)(c->scratch_at >> 8));
	/* Whether it copies its read pointer, and the scratch registers it
	 * writes, out to memory (Linux: "if (rdev->wb.enabled)"). */
	wr(c, SCRATCH_UMSK, c->notes ? 0xff : 0);
	wait_us(c, 1000);
	wr(c, CP_RB_CNTL, c->notes ? RING_CNTL : RING_CNTL | RB_NO_UPDATE);
	wr(c, CP_RB_BASE, (uint32_t)(c->ring_at >> 8));
	wr(c, CP_DEBUG, (1u << 27) | (1u << 28));
	put(c, PACKET3(P3_ME_INITIALIZE, 5));
	put(c, 1);
	put(c, 0);
	put(c, CONTEXTS - 1);
	put(c, 1u << 16);		/* (device id 1) */
	put(c, 0);
	put(c, 0);
	wr(c, HDP_FLUSH, 1);
	wr(c, CP_RB_WPTR, c->wptr);
	(void)rd(c, CP_RB_WPTR);
	wr(c, CP_ME_CNTL, 0xff);	/* (both run) */
	if (!run(c, 200)) {
		say(c, "not started: control 0x%llx, status 0x%llx",
		    rd(c, CP_ME_CNTL), rd(c, GRBM_STATUS));
		return (false);
	}
	say(c, "started: control 0x%llx, status 0x%llx", rd(c, CP_ME_CNTL),
	    rd(c, GRBM_STATUS));
	return (true);
}

/* One register, as Linux tries a ring. */
static bool
word(struct xr_cp_ring *c, uint32_t *took_us)
{
	uint64_t t0;
	uint32_t i, got;

	wr(c, SCRATCH_REG0, 0xcafedead);
	put(c, PACKET3(P3_SET_CONFIG_REG, 1));
	put(c, (SCRATCH_REG0 - CONFIG_REG_FIRST) >> 2);
	put(c, 0xdeadbeef);
	t0 = c->hw->now_ns(c->hw->arg);
	if (!run(c, 200))
		return (false);
	for (i = 0, got = 0; i < 4000; i++) {
		if ((got = rd(c, SCRATCH_REG0)) == 0xdeadbeef)
			break;
		wait_us(c, 50);
	}
	*took_us = (uint32_t)((c->hw->now_ns(c->hw->arg) - t0) / 1000);
	if (got != 0xdeadbeef) {
		say(c, "the register it was to write reads 0x%llx; status"
		    " 0x%llx", got, rd(c, GRBM_STATUS));
		return (false);
	}
	say(c, "it wrote the register, in %llu us; status 0x%llx", *took_us,
	    rd(c, GRBM_STATUS));
	return (true);
}

/* Write a register by hand, and log what it was, and what it is now. */
static void
set(const struct xr_cp_ring *c, uint32_t reg, uint32_t val)
{
	char line[160];
	uint32_t was = rd(c, reg);

	wr(c, reg, val);
	snprintf(line, sizeof(line), "  set up: register 0x%x was 0x%08x,"
	    " written 0x%08x, reads 0x%08x", reg, was, val, rd(c, reg));
	tell(c, line);
}

/* Which backend each of 1 << pipes pipes renders with, a nibble each: Linux's
 * r6xx_remap_render_backend (r600.c). False if it can't be said. */
static bool
backend_map(uint32_t pipes, uint32_t backends, uint32_t all_backends,
    uint32_t disabled, uint32_t *map)
{
	uint32_t n, i, j, ratio, remain, tmp, data = 0, bits = 0;
	uint32_t mask = 1u << (backends - 1);

	/* Those the card doesn't have; but one at least is to remain. */
	tmp = disabled | ((0xffu << backends) & 0xff);
	if ((tmp & 0xff) != 0xff)
		disabled = tmp;
	for (i = 0; i < 32; i++)
		bits += (disabled >> i) & 1;
	n = 1u << pipes;
	if (bits >= all_backends || n < all_backends - bits)
		return (false);		/* (Linux stops the machine here) */
	ratio = n / (all_backends - bits);
	remain = n - ratio * (all_backends - bits);
	for (i = 0; i < backends; i++) {
		if ((mask & disabled) == 0) {
			for (j = 0; j < ratio; j++)
				data = data << 4 | (backends - i - 1);
			if (remain != 0) {
				data = data << 4 | (backends - i - 1);
				remain--;
			}
		}
		mask >>= 1;
	}
	*map = data;
	return (true);
}

void
xr_cp_sq_defaults(uint32_t sq[5])
{
	const uint32_t ps_threads = 128;
	const uint32_t threads = (TURKS_THREADS - ps_threads) / 6 / 8 * 8;
	const uint32_t stack = TURKS_STACK_ENTRIES / 6;

	sq[0] = ps_threads | threads << 8 | threads << 16 | threads << 24;
	sq[1] = threads | threads << 8;
	sq[2] = sq[3] = sq[4] = stack | stack << 16;
}

/*
 * The 3D engine's part of what Linux writes by hand once at start, for a
 * Turks (6.12 evergreen.c, evergreen_gpu_init, from GRBM_CNTL on), with the
 * values worked out as there. Each register is saved first; stop() puts them
 * back.
 *
 * Left out, as not the 3D engine's (which is 0x8000-0x9fff and
 * 0x28000-0x28fff): the memory controller's loop from 0x2c14, SRBM_INT_*,
 * the PCI read request size, RLC_GFX_INDEX (0x3fc4), DMIF_ADDR_CONFIG,
 * HDP_ADDR_CONFIG, DMA_TILING_CONFIG, the UVD_* three, HDP_MISC_CNTL and
 * HDP_HOST_PATH_CNTL. And SMX_DC_CTL0 (0xa020, the number of sets): the
 * iMac's firmware leaves the 4 a Turks is to have; it is among those logged
 * as found. Two outside the range are written, as they say which of the
 * textures' caches are on: 0x3f90 and 0x3f94. What Linux reads there
 * only for numbers it keeps (memory banks, shader pipes) is not read.
 */
static void
setup_once(struct xr_cp_ring *c)
{
	const uint32_t gprs = TURKS_GPRS - 4 * 2;
	uint32_t i, disabled, map, sq_config, lds, sq[5];

	for (i = 0; !c->once_saved && i < ONCE && once_reg(i) != 0; i++)
		c->once_was[i] = rd(c, once_reg(i));
	c->once_saved = true;
	say(c, "the one-time set-up of the 3D engine, as Linux's:", 0, 0);

	wr(c, GRBM_CNTL, 0xff);
	/* The one shader engine's backends that are off. */
	set(c, GRBM_GFX_INDEX, INSTANCE_BROADCAST_WRITES | SE_INDEX(0));
	disabled = (rd(c, CC_RB_BACKEND_DISABLE) & 0x00ff0000) >> 16;
	say(c, "  backends off: 0x%llx", disabled, 0);
	if ((disabled & ((1u << TURKS_BACKENDS) - 1)) ==
	    (1u << TURKS_BACKENDS) - 1)
		disabled &= ~((1u << TURKS_BACKENDS) - 1);
	set(c, GRBM_GFX_INDEX, INSTANCE_BROADCAST_WRITES | SE_BROADCAST_WRITES);
	set(c, GB_ADDR_CONFIG, TURKS_GB_ADDR_CONFIG);
	if (backend_map(TURKS_GB_ADDR_CONFIG & 0xf, TURKS_BACKENDS,
	    TURKS_ALL_BACKENDS, disabled, &map))
		set(c, GB_BACKEND_MAP, map);
	else
		say(c, "  no backend map for backends off 0x%llx: left", disabled,
		    0);

	set(c, CGTS_SYS_TCC_DISABLE, 0);
	set(c, CGTS_TCC_DISABLE, 0);
	set(c, CGTS_USER_SYS_TCC_DISABLE, 0);
	set(c, CGTS_USER_TCC_DISABLE, 0);

	wr(c, CP_QUEUE_THRESHOLDS, 0x16u | (0x2bu << 8));
	wr(c, CP_MEQ_THRESHOLDS, 0x30);
	set(c, TA_CNTL_AUX, 1u << 1 | 1u << 24 | 1u << 25 | 1u << 26);
	set(c, SX_DEBUG_1, rd(c, SX_DEBUG_1) | ENABLE_NEW_SMX_ADDRESS);
	set(c, SX_EXPORT_BUFFER_SIZES, (256 / 4 - 1) | (64 / 4 - 1) << 8 |
	    (192 / 4 - 1) << 16);
	set(c, PA_SC_FIFO_SIZE, 0x100u | 0x30u << 12 | 0x130u << 20);
	set(c, VGT_NUM_INSTANCES, 1);
	set(c, SPI_CONFIG_CNTL, 0);
	set(c, SPI_CONFIG_CNTL_1, 4);
	set(c, CP_PERFMON_CNTL, 0);
	set(c, SQ_MS_FIFO_SIZES, 16u * 2 | 0x4u << 8 | 0xe0u << 16 | 0x8u << 24);

	sq_config = rd(c, SQ_CONFIG) & ~(3u << 24 | VS_PRIO(3) | GS_PRIO(3) |
	    ES_PRIO(3));
	sq_config |= VC_ENABLE | EXPORT_SRC_C | VS_PRIO(1) | GS_PRIO(2) |
	    ES_PRIO(3);
	lds = rd(c, SQ_LDS_RESOURCE_MGMT);
	set(c, SQ_CONFIG, sq_config);
	set(c, SQ_CONFIG + 4, gprs * 12 / 32 | (gprs * 6 / 32) << 16 | 4u << 28);
	set(c, SQ_CONFIG + 8, gprs * 4 / 32 | (gprs * 4 / 32) << 16);
	set(c, SQ_CONFIG + 12, gprs * 3 / 32 | (gprs * 3 / 32) << 16);
	xr_cp_sq_defaults(sq);
	for (i = 0; i < 5; i++)
		set(c, SQ_CONFIG + 24 + i * 4, sq[i]);
	set(c, SQ_DYN_GPR_CNTL_PS_FLUSH_REQ, 0);
	set(c, SQ_LDS_RESOURCE_MGMT, lds);

	set(c, PA_SC_FORCE_EOV_MAX_CNTS, 4095u | 255u << 16);
	set(c, VGT_CACHE_INVALIDATION, 2u | 3u << 6);
	set(c, VGT_GS_VERTEX_REUSE, 16);
	set(c, PA_SU_LINE_STIPPLE_VALUE, 0);
	set(c, PA_SC_LINE_STIPPLE_STATE, 0);
	set(c, VGT_VERTEX_REUSE_BLOCK_CNTL, 14);
	set(c, VGT_OUT_DEALLOC_CNTL, 16);
	/* And 0 to: the eight CB_PERF_CTR*_SEL_*, the twelve CB_COLOR*_BASE,
	 * and the sizes of the shaders' constant buffers. */
	for (i = 0; i < ONCE && once_reg(i) != 0; i++)
		if ((once_reg(i) >= CB_PERF_CTR0_SEL_0 &&
		    once_reg(i) < CB_PERF_CTR0_SEL_0 + 32) ||
		    (once_reg(i) >= CB_COLOR0_BASE && once_reg(i) <= 0x28e94) ||
		    (once_reg(i) >= SQ_ALU_CONST_BUFFER_SIZE_PS_0 &&
		    once_reg(i) < 0x28200) ||
		    once_reg(i) >= SQ_ALU_CONST_BUFFER_SIZE_HS_0)
			wr(c, once_reg(i), 0);
	say(c, "  set up: 0 written to 0x9a20-0x9a3c, the twelve picture bases"
	    " from 0x28c60,", 0, 0);
	say(c, "    0x28140-0x281fc and 0x28f80-0x28ffc", 0, 0);
	set(c, PA_CL_ENHANCE, 1u | 3u << 1);
	wait_us(c, 50);
}

/* How much of the picture a drawing that hung had changed. */
static void
show_drawn(const struct xr_cp_ring *c, const struct layout *l)
{
	uint32_t x, y, n = 0;

	wr(c, HDP_FLUSH, 1);
	for (y = 0; y < PIC; y++)
		for (x = 0; x < PIC; x++)
			n += c->mem[AT_TO / 4 + at(l, x, y)] != ground(x, y);
	say(c, "  %llu pixels of the picture had changed when it hung", n, 0);
}

enum drew { DREW, DREW_WRONG, HUNG };

/*
 * What a drawing begins with, then the two drawings: in each layout, from
 * this one on, until one is right. If none was, or the engine hung, the step
 * reported is that of the layout that got furthest, or where it hung.
 */
static enum drew
drawings(struct xr_cp_ring *c, struct xr_cp_report *rep, uint32_t from)
{
	/*
	 * What was set by hand, and one more Linux sets (0xa020).
	 * Then, only read here, what the try of the page table (xr_gart.c)
	 * needs to be as it expects: where video memory is, the system
	 * aperture (first page, last page, default), and the page table's
	 * controls (L2, context 0, the first MD and MB L1 TLB).
	 */
	static const uint32_t found[] = { GB_ADDR_CONFIG, GB_BACKEND_MAP,
	    CC_RB_BACKEND_DISABLE, SX_EXPORT_BUFFER_SIZES, PA_SC_FIFO_SIZE,
	    SQ_MS_FIFO_SIZES, SPI_CONFIG_CNTL_1, VGT_CACHE_INVALIDATION,
	    SX_DEBUG_1, 0xa020, TA_CNTL_AUX, SQ_CONFIG, GRBM_GFX_INDEX,
	    0x2024, 0x2034, 0x2038, 0x203c, 0x1400, 0x1410, 0x1414, 0x2654,
	    0x2234 };
	const struct xr_engine_hw *hw = c->hw;
	const struct layout *l;
	uint64_t t0;
	uint32_t i, us;
	enum drew how = HUNG;
	char line[160];

	rep->reached = XR_CP_STATE;
	rep->layout = XR_CP_NO_LAYOUT;
	for (i = 0; i < sizeof(found) / sizeof(found[0]); i++)
		say(c, "  as found: register 0x%llx reads 0x%llx", found[i],
		    rd(c, found[i]));
	put_clear_state(c);
	if (!run_to_rest(c, 200))
		goto failed;
	say(c, "it took the state a context is cleared to; status 0x%llx",
	    rd(c, GRBM_STATUS), 0);
	prepare(c, &layouts[from]);
	put_copy_state(c);
	if (!run_to_rest(c, 200))
		goto failed;
	say(c, "it took the state and the shaders of a copy; status 0x%llx",
	    rd(c, GRBM_STATUS), 0);

	rep->reached = XR_CP_RECT;
	for (i = from; i < LAYOUTS && rep->layout == XR_CP_NO_LAYOUT; i++) {
		l = &layouts[i];
		prepare(c, l);
		put_drawing(c, l, DI_PT_RECTLIST, AT_VERTICES, RECT_X, RECT_Y,
		    RECT_X + RECT_W, RECT_Y + RECT_H);
		t0 = hw->now_ns(hw->arg);
		if (!run_to_rest(c, 200)) {
			rep->reached = XR_CP_RECT;
			say(c, "it hung at the rectangle", 0, 0);
			tell(c, l->name);
			show_drawn(c, l);
			goto failed;
		}
		us = (uint32_t)((hw->now_ns(hw->arg) - t0) / 1000);
		wr(c, HDP_FLUSH, 1);
		if (!picture_is(c, l, false, "the rectangle") ||
		    !others_kept(c, l))
			continue;
		snprintf(line, sizeof(line), "%s: it drew the rectangle, and"
		    " nothing around it, in %u us", l->name, us);
		tell(c, line);

		rep->reached = XR_CP_TRIANGLE;
		put_drawing(c, l, DI_PT_TRILIST, AT_VERTICES_TRI, 0, 0, PIC,
		    PIC);
		t0 = hw->now_ns(hw->arg);
		if (!run_to_rest(c, 200)) {
			say(c, "it hung at the triangle", 0, 0);
			tell(c, l->name);
			goto failed;
		}
		us += (uint32_t)((hw->now_ns(hw->arg) - t0) / 1000);
		wr(c, HDP_FLUSH, 1);
		if (!picture_is(c, l, true, "the triangle") ||
		    !others_kept(c, l))
			continue;
		snprintf(line, sizeof(line), "%s: it drew the triangle too;"
		    " both in %u us", l->name, us);
		tell(c, line);
		rep->layout = l->is;
		rep->draw_us = us;
	}
	if (rep->layout != XR_CP_NO_LAYOUT) {
		rep->reached = XR_CP_DONE;
		return (DREW);
	}
	say(c, "it drew right in no layout", 0, 0);
	how = DREW_WRONG;
failed:
	say(c, "failed: status 0x%llx, processor control 0x%llx",
	    rd(c, GRBM_STATUS), rd(c, CP_ME_CNTL));
	say(c, "  ring read to word %llu of %llu",
	    rd(c, CP_RB_RPTR) & (RING_WORDS - 1), c->wptr);
	return (how);
}

/*
 * What xr_gart.c uses of the above (xr_cp_ring.h).
 */
bool
xr_cp_fw_ok(const struct xr_cp_fw *fw)
{

	return (fw != NULL && fw->pfp != NULL && fw->me != NULL &&
	    fw->pfp_size == XR_CP_PFP_BYTES && fw->me_size == XR_CP_ME_BYTES);
}

void
xr_cp_keep(struct xr_cp_ring *c)
{
	unsigned i;

	for (i = 0; i < KEPT; i++)
		c->was[i] = rd(c, kept[i]);
}

/* Its programs, with both processors halted. */
void
xr_cp_load(struct xr_cp_ring *c, const struct xr_cp_fw *fw)
{

	wr(c, CP_ME_CNTL, CP_ME_HALT | CP_PFP_HALT);
	wr(c, SCRATCH_UMSK, 0);
	wr(c, CP_RB_CNTL, RB_NO_UPDATE | (15u << 8) | 3u);
	load(c, CP_PFP_UCODE_ADDR, CP_PFP_UCODE_DATA, fw->pfp, fw->pfp_size);
	wr(c, CP_PFP_UCODE_ADDR, 0);
	load(c, CP_ME_RAM_WADDR, CP_ME_RAM_DATA, fw->me, fw->me_size);
	wr(c, CP_PFP_UCODE_ADDR, 0);
	wr(c, CP_ME_RAM_WADDR, 0);
	wr(c, CP_ME_RAM_RADDR, 0);
	say(c, "programs loaded: control 0x%llx, status 0x%llx",
	    rd(c, CP_ME_CNTL), rd(c, GRBM_STATUS));
}

bool
xr_cp_start(struct xr_cp_ring *c)
{

	return (start(c));
}

bool
xr_cp_word(struct xr_cp_ring *c, uint32_t *took_us)
{

	return (word(c, took_us));
}

/* n commands that do nothing, of two words each. */
void
xr_cp_put_nothing(struct xr_cp_ring *c, unsigned n)
{

	while (n-- != 0) {
		put(c, PACKET3(P3_NOP, 0));
		put(c, 0);
	}
}

bool
xr_cp_run(struct xr_cp_ring *c, unsigned most_ms)
{

	return (run(c, most_ms));
}

/*
 * What the driver runs (xr_gt.c). A "done" signal, Linux's
 * r600_fence_ring_emit: the caches the card reads through are emptied, then,
 * once all before it is drawn and written out, it writes seq to where (as it
 * counts addresses) and raises an interrupt.
 * All of each cache, as Linux says for an RV770 and later: without that word a
 * program went on seeing parts of a picture as they had been before another
 * program drew into it (the desktop's noise at a window's top left, and things
 * not drawn, 2026-12-29).
 */
void
xr_cp_put_fence(struct xr_cp_ring *c, uint64_t where, uint32_t seq)
{

	put(c, PACKET3(P3_SURFACE_SYNC, 3));
	put(c, FULL_CACHE_ENA | TC_ACTION_ENA | VC_ACTION_ENA | SH_ACTION_ENA);
	put(c, 0xffffffff);
	put(c, 0);
	put(c, 10);
	put(c, PACKET3(P3_EVENT_WRITE_EOP, 4));
	put(c, CACHE_FLUSH_AND_INV_EVENT_TS | EVENT_INDEX_EOP);
	put(c, (uint32_t)where & 0xfffffffcu);
	put(c, ((uint32_t)(where >> 32) & 0xff) | EOP_DATA_32 | EOP_INTERRUPT);
	put(c, seq);
	put(c, 0);
}

/*
 * It runs the commands there: a multiple of 8 words. (Linux says "DX10/11
 * mode" before each program's.)
 */
void
xr_cp_put_commands(struct xr_cp_ring *c, uint64_t where, uint32_t words)
{

	put(c, PACKET3(P3_MODE_CONTROL, 0));
	put(c, 1);
	put(c, PACKET3(P3_INDIRECT_BUFFER, 2));
	put(c, (uint32_t)where & 0xfffffffcu);
	put(c, (uint32_t)(where >> 32) & 0xff);
	put(c, words);
}

/* It waits until the word there is what: for ever, if nobody writes it. */
void
xr_cp_put_wait(struct xr_cp_ring *c, uint64_t where, uint32_t what)
{

	put(c, PACKET3(P3_WAIT_REG_MEM, 5));
	put(c, WAIT_IN_MEMORY | WAIT_EQUAL);
	put(c, (uint32_t)where & 0xfffffffcu);
	put(c, (uint32_t)(where >> 32) & 0xff);
	put(c, what);
	put(c, 0xffffffff);
	put(c, 10);
}

/* Linux's r600_copy_cpdma; in pieces that are whole pages. */
void
xr_cp_put_copy(struct xr_cp_ring *c, uint64_t from, uint64_t to, uint64_t bytes)
{
	uint32_t n;

	put_config(c, WAIT_UNTIL, 1);
	put(c, WAIT_3D_IDLE);
	for (; bytes != 0; bytes -= n, from += n, to += n) {
		n = bytes < XR_CP_COPY_PIECE ? (uint32_t)bytes :
		    XR_CP_COPY_PIECE;
		put(c, PACKET3(P3_CP_DMA, 4));
		put(c, (uint32_t)from);
		put(c, ((uint32_t)(from >> 32) & 0xff) |
		    (n == bytes ? CP_DMA_SYNC : 0));
		put(c, (uint32_t)to);
		put(c, (uint32_t)(to >> 32) & 0xff);
		put(c, n);
	}
	put_config(c, WAIT_UNTIL, 1);
	put(c, WAIT_CP_DMA_IDLE);
}

void
xr_cp_kick(struct xr_cp_ring *c)
{

	__sync_synchronize();
	wr(c, HDP_FLUSH, 1);
	wr(c, CP_RB_WPTR, c->wptr);
	(void)rd(c, CP_RB_WPTR);
}

/* How many words can be put without running into those not read yet. */
uint32_t
xr_cp_room(const struct xr_cp_ring *c)
{

	return ((rd(c, CP_RB_RPTR) - c->wptr - 1) & (RING_WORDS - 1));
}

bool
xr_cp_at_rest(const struct xr_cp_ring *c)
{

	return ((rd(c, CP_ME_CNTL) & (CP_ME_HALT | CP_PFP_HALT)) ==
	    (CP_ME_HALT | CP_PFP_HALT) &&
	    (rd(c, GRBM_STATUS) & (GUI_ACTIVE | CP_BUSY | TA_BUSY)) == 0);
}

bool
xr_cp_reset(const struct xr_cp_ring *c)
{

	return (reset_all(c));
}

void
xr_cp_set_up(struct xr_cp_ring *c)
{

	setup_once(c);
	put_clear_state(c);
}

/* The two drawings of the try, in the layout the iMac's card drew right in. */
void
xr_cp_try_prepare(struct xr_cp_ring *c)
{

	prepare(c, &layouts[LAYOUTS - 1]);
	wr(c, HDP_FLUSH, 1);
	put_copy_state(c);
}

void
xr_cp_try_put(struct xr_cp_ring *c, bool triangle)
{

	if (triangle)
		put_drawing(c, &layouts[LAYOUTS - 1], DI_PT_TRILIST,
		    AT_VERTICES_TRI, 0, 0, PIC, PIC);
	else
		put_drawing(c, &layouts[LAYOUTS - 1], DI_PT_RECTLIST,
		    AT_VERTICES, RECT_X, RECT_Y, RECT_X + RECT_W,
		    RECT_Y + RECT_H);
}

bool
xr_cp_try_right(const struct xr_cp_ring *c)
{
	const struct layout *l = &layouts[LAYOUTS - 1];

	wr(c, HDP_FLUSH, 1);
	return (picture_is(c, l, true, "the two drawings") &&
	    others_kept(c, l));
}

bool
xr_cp_stop(struct xr_cp_ring *c)
{
	struct xr_cp_report rep;

	memset(&rep, 0, sizeof(rep));
	stop(c, &rep);
	return (rep.restored);
}

int
xr_cp_try(const struct xr_engine_hw *hw, const struct xr_cp_fw *fw,
    struct xr_cp_report *rep)
{
	struct xr_cp_ring c;
	uint64_t vram_first, vram_last;
	uint32_t i, loc, us;
	enum drew how;

	memset(rep, 0, sizeof(*rep));
	memset(&c, 0, sizeof(c));
	c.hw = hw;
	rep->reached = XR_CP_CHECKS;

	/* Checks: only reads. */
	loc = rd(&c, MC_VM_FB_LOCATION);
	vram_first = (uint64_t)(loc & 0xffff) << 24;
	vram_last = (((uint64_t)(loc >> 16) + 1) << 24) - 1;
	if (rd(&c, CONFIG_MEMSIZE) == 0 || rd(&c, CONFIG_MEMSIZE) == ~0u ||
	    vram_last <= vram_first) {
		say(&c, "the card is off or was never set up", 0, 0);
		return (ENODEV);
	}
	if (!xr_cp_fw_ok(fw)) {
		say(&c, "its programs aren't the two files they should be"
		    " (%llu and %llu bytes)", fw != NULL ? fw->pfp_size : 0,
		    fw != NULL ? fw->me_size : 0);
		return (ENODEV);
	}
	if (hw->scratch_size < NEEDED || (hw->scratch & 0xffff) != 0 ||
	    hw->scratch + hw->scratch_size > hw->vram_size ||
	    vram_first + hw->scratch + hw->scratch_size - 1 > vram_last) {
		say(&c, "no room for the try in video memory", 0, 0);
		return (ENODEV);
	}
	if (((rd(&c, VM_CONTEXT0_CNTL) | rd(&c, VM_CONTEXT1_CNTL)) &
	    VM_ENABLE) != 0) {
		say(&c, "the card's page table is on (0x%llx, 0x%llx): something"
		    " else drives it", rd(&c, VM_CONTEXT0_CNTL),
		    rd(&c, VM_CONTEXT1_CNTL));
		return (ENODEV);
	}
	/*
	 * As the firmware leaves it: halted, and nothing at work. A try that
	 * was cut short or hung leaves it otherwise, and what it then says of
	 * a drawing says nothing: reset it first.
	 */
	if ((rd(&c, CP_ME_CNTL) & (CP_ME_HALT | CP_PFP_HALT)) !=
	    (CP_ME_HALT | CP_PFP_HALT) ||
	    (rd(&c, GRBM_STATUS) & (GUI_ACTIVE | CP_BUSY | TA_BUSY)) != 0) {
		say(&c, "the 3D engine is not as the firmware leaves it (processor"
		    " control 0x%llx, status 0x%llx)", rd(&c, CP_ME_CNTL),
		    rd(&c, GRBM_STATUS));
		rep->was_hung = true;
		if (!reset_all(&c)) {
			say(&c, "it is still not at rest: switch the machine off"
			    " and on first", 0, 0);
			return (ENODEV);
		}
	}
	xr_cp_keep(&c);
	say(&c, "checks passed; processor control 0x%llx, card status 0x%llx",
	    rd(&c, CP_ME_CNTL), rd(&c, GRBM_STATUS));
	say(&c, "  its ring was: control 0x%llx, at 0x%llx00", c.was[12],
	    c.was[10]);
	c.mem = (volatile uint32_t *)(void *)((uint8_t *)hw->vram + hw->scratch);
	c.base = vram_first + hw->scratch;
	for (i = 0; i < XR_CP_RING_PAGES; i++)
		c.ring[i] = c.mem + AT_RING / 4 + i * XR_CP_PAGE_WORDS;
	c.ring_at = c.base + AT_RING;
	c.rptr_at = c.base + AT_NOTES;
	c.scratch_at = c.base + AT_NOTES + 1024;
	for (i = 0; i < RING_WORDS; i++)
		c.mem[AT_RING / 4 + i] = PACKET3(P3_NOP, 0x3fff);
	for (i = 0; i < 64; i++)
		c.mem[AT_NOTES / 4 + i] = 0;
	wr(&c, HDP_FLUSH, 1);
	if (c.mem[AT_RING / 4 + 5] != PACKET3(P3_NOP, 0x3fff)) {
		say(&c, "video memory does not keep what is written to it", 0, 0);
		return (ENODEV);
	}

	rep->reached = XR_CP_LOAD;
	xr_cp_load(&c, fw);

	/* Start. */
	rep->reached = XR_CP_START;
	if (!start(&c))
		goto failed;

	rep->reached = XR_CP_WORD;
	if (!word(&c, &rep->word_us))
		goto failed;

	/* State and drawings: in rows, then in tiles; if the rows hung it,
	 * the tiles after a reset. */
	rep->attempts = 1;
	say(&c, "first attempt", 0, 0);
	setup_once(&c);
	how = drawings(&c, rep, 0);
	rep->first_reached = rep->reached;
	if (how == HUNG && rep->reached > XR_CP_STATE) {
		if (!reset_all(&c) || !start(&c) || !word(&c, &us)) {
			say(&c, "it did NOT start again after the failure: no"
			    " second attempt", 0, 0);
			goto failed;
		}
		rep->recovered = true;
		rep->attempts = 2;
		say(&c, "second attempt: in tiles", 0, 0);
		setup_once(&c);
		how = drawings(&c, rep, 1);
	}
	if (how == HUNG)
		(void)reset_all(&c);	/* (not left hung) */
	if (how != DREW)
		goto failed;

	stop(&c, rep);
	return (rep->restored ? 0 : EIO);
failed:
	stop(&c, rep);
	return (EIO);
}
