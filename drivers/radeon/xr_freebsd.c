/*
 * xdrm_radeon — FreeBSD module.
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The FreeBSD-X Project
 *
 * Attaches to the GPU under vgapci(4), where drm-kmod's radeonkms would;
 * refuses while that is loaded. Nothing on the card is written until a
 * client turns the display on.
 *
 * The 3D engine is off unless asked for: hw.xdrm_radeon.gt=1 before the
 * module is loaded, or at any time dev.drmn.0.gpu: 1 turns it on and tests
 * it, 2 also hangs it on purpose and recovers, 0 turns it off. No program can
 * use it yet. Its three programs of AMD's come from FreeBSD's packages
 * gpu-firmware-radeon-kmod-turks and -btc.
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/bus.h>
#include <sys/conf.h>
#include <sys/firmware.h>
#include <sys/kernel.h>
#include <sys/linker.h>
#include <sys/lock.h>
#include <sys/malloc.h>
#include <sys/module.h>
#include <sys/mutex.h>
#include <sys/rman.h>
#include <sys/sx.h>
#include <sys/sysctl.h>

#include <vm/vm.h>
#include <vm/pmap.h>

#include <machine/bus.h>
#include <machine/metadata.h>
#include <machine/resource.h>

#include <dev/backlight/backlight.h>
#include <dev/pci/pcireg.h>
#include <dev/pci/pcivar.h>

#include "backlight_if.h"
#include "xr_drv.h"
#include "xr_gt.h"
#include "xr_gem.h"
#include "xr_atom.h"
#include "xr_exec.h"
#include <sys/endian.h>
#include "xr_readout.h"
#include "xr_regs.h"

/* As much of video memory as the driver uses, and some. */
#define VRAM_MAPPED	(128ul << 20)

/* Pages of the machine's memory lent to the card. */
struct xr_pages {
	bus_dma_tag_t tag;
	void *va[XR_GT_PAGES];
	bus_dmamap_t map[XR_GT_PAGES];
	uint64_t bus[XR_GT_PAGES];
	unsigned count;
};

enum { FW_PFP, FW_ME, FW_RLC, FW_COUNT };

struct xr_softc {
	device_t self;
	struct resource *regs, *vram;	/* BAR 2, BAR 0 */
	int regs_rid, vram_rid;
	void *map;			/* of vram, write-combining */
	struct xdrm_device *dev;
	void *bios;			/* a copy of the video BIOS */
	char mem_said[240];		/* what loading the memory controller's
					 * program came to; under gt_lock */
	bool sleeps;
	struct cdev *light;		/* /dev/backlight */
	struct mtx far_lock;		/* the index and data registers */

	/* The 3D engine; under gt_lock, but for what the interrupt uses. */
	struct xr_gt gt;
	struct xr_pages *pages;
	const struct firmware *fw[FW_COUNT];
	bool master_was;		/* bus mastering, before */
	bool gt_slept;			/* on, when the machine went to sleep */
	bool gt_gone;			/* left in a state not to be tried again */
	struct xr_gt_report tested;
	int test_error;			/* -1: not tested */
	struct resource *irq;
	void *intr;
	struct mtx irq_lock;
	volatile u_int irqs;
	u_int strays;
};

/* (Not in the softc: a sysctl may wait for it while the device goes.) */
#define BUFFERS_TRY	(4u << 20)	/* bytes, of three */

static struct sx gt_lock;
SX_SYSINIT(xr_gt_lock, &gt_lock, "xr_gt");

static uint32_t
xr_rd(void *arg, uint32_t reg)
{
	struct xr_softc *sc = arg;

	return (bus_read_4(sc->regs, reg));
}

static void
xr_wr(void *arg, uint32_t reg, uint32_t val)
{
	struct xr_softc *sc = arg;

	bus_write_4(sc->regs, reg, val);
}

/* Registers beyond those mapped, and the cursor's: two writes that must not
 * mix with another's. */
static uint32_t
xr_rd_far(void *arg, uint32_t reg)
{
	struct xr_softc *sc = arg;
	uint32_t val;

	mtx_lock(&sc->far_lock);
	bus_write_4(sc->regs, XR_MM_INDEX, reg);
	val = bus_read_4(sc->regs, XR_MM_DATA);
	mtx_unlock(&sc->far_lock);
	return (val);
}

static void
xr_wr_far(void *arg, uint32_t reg, uint32_t val)
{
	struct xr_softc *sc = arg;

	mtx_lock(&sc->far_lock);
	bus_write_4(sc->regs, XR_MM_INDEX, reg);
	bus_write_4(sc->regs, XR_MM_DATA, val);
	mtx_unlock(&sc->far_lock);
}

static uint64_t
xr_now(void *arg)
{

	(void)arg;
	return (xdrm_now_ns());
}

static void
xr_delay(void *arg, unsigned us)
{

	(void)arg;
	pause_sbt("xrwait", us * SBT_1US, 0, 0);
}

static void
xr_log(void *arg, const char *line)
{
	struct xr_softc *sc = arg;

	device_printf(sc->self, "%s\n", line);
}

static int
xr_probe(device_t dev)
{

	if (pci_get_class(dev) != PCIC_DISPLAY ||
	    !xr_supported(pci_get_vendor(dev), pci_get_device(dev)))
		return (ENXIO);
	device_set_desc(dev, "AMD Turks display (xdrm)");
	return (BUS_PROBE_DEFAULT);
}

/*
 * The console draws at the address the loader was given. It must be where
 * this card says its picture is: that shows it is this card's screen, and
 * that BAR 0 shows video memory from its start, which the driver relies on.
 */
static const char *
console_blocker(struct xr_softc *sc)
{
	const struct efi_fb *efi;
	struct xr_state st;
	unsigned i;

	efi = (const struct efi_fb *)preload_search_info(preload_kmdp,
	    MODINFO_METADATA | MODINFOMD_EFI_FB);
	if (efi == NULL)
		return ("no framebuffer from the loader (not a UEFI boot?)");
	xr_readout(xr_rd, sc, &st);
	for (i = 0; i < XR_CRTCS; i++)
		if (st.crtc[i].active && st.crtc[i].plane_on &&
		    st.crtc[i].in_vram && efi->fb_addr ==
		    rman_get_start(sc->vram) + st.crtc[i].vram_off)
			return (NULL);
	device_printf(sc->self, "console at 0x%jx, video memory at 0x%jx\n",
	    (uintmax_t)efi->fb_addr, (uintmax_t)rman_get_start(sc->vram));
	return ("the console's picture is not the one this card shows");
}

/*
 * The video BIOS, if it is there and this card's: as the system's firmware
 * copied it to memory, or else from the card, whose ROM is shown for as long
 * as that takes.
 */
static void *
read_bios(struct xr_softc *sc, size_t *size)
{
	const size_t len = 128 << 10;
	struct resource *res = NULL;
	struct xr_atom a;
	const char *why = "it is nowhere to be found";
	void *copy, *from;
	uint32_t was = 0;
	int rid = PCIR_BIOS, try;

	copy = malloc(len, M_DEVBUF, M_WAITOK | M_ZERO);
	for (try = 0; try < 2; try++) {
		if (try == 0) {
			from = pmap_mapbios(0xc0000, len);
			memcpy(copy, from, len);
			pmap_unmapbios(from, len);
		} else {
			was = pci_read_config(sc->self, rid, 4);
			res = bus_alloc_resource_any(sc->self, SYS_RES_MEMORY,
			    &rid, RF_ACTIVE | RF_SHAREABLE);
			if (res == NULL)
				break;
			bus_read_region_4(res, 0, copy,
			    MIN(len, rman_get_size(res)) / 4);
			bus_release_resource(sc->self, SYS_RES_MEMORY, rid,
			    res);
			pci_write_config(sc->self, rid, was, 4);
		}
		if (xr_atom_open(&a, copy, len, &why) &&
		    a.vendor == pci_get_vendor(sc->self) &&
		    a.device == pci_get_device(sc->self)) {
			*size = len;
			return (copy);
		}
	}
	device_printf(sc->self, "no video BIOS: %s\n", why);
	free(copy, M_DEVBUF);
	return (NULL);
}

/* What Mesa is told of the card. Its video BIOS is read for it, if it has
 * not been. */
static struct xr_gem_card
card_for_mesa(struct xr_softc *sc)
{
	struct xr_gem_card card = { pci_get_device(sc->self), 0 };
	struct xr_atom a;
	const char *why;
	size_t size = 128 << 10;
	void *bios = sc->bios != NULL ? sc->bios : read_bios(sc, &size);

	if (bios != NULL && xr_atom_open(&a, bios, size, &why))
		card.ref_clock = a.ref_clock;
	if (bios != sc->bios)
		free(bios, M_DEVBUF);
	return (card);
}

/* ── The 3D engine ───────────────────────────────────────────────────── */

static void
page_loaded(void *arg, bus_dma_segment_t *segs, int nseg, int error)
{

	*(uint64_t *)arg = error == 0 && nseg == 1 ? segs[0].ds_addr : ~0ull;
}

static void
pages_free(struct xr_pages *p)
{
	unsigned i;

	for (i = 0; i < p->count; i++) {
		bus_dmamap_unload(p->tag, p->map[i]);
		bus_dmamem_free(p->tag, p->va[i], p->map[i]);
	}
	if (p->tag != NULL)
		bus_dma_tag_destroy(p->tag);
	free(p, M_DEVBUF);
}

/* One page each, anywhere the card's 40 bits of address reach. */
static struct xr_pages *
pages_alloc(device_t dev)
{
	struct xr_pages *p;
	unsigned i;

	p = malloc(sizeof(*p), M_DEVBUF, M_WAITOK | M_ZERO);
	if (bus_dma_tag_create(bus_get_dma_tag(dev), PAGE_SIZE, 0,
	    (bus_addr_t)((1ull << 40) - 1), BUS_SPACE_MAXADDR, NULL, NULL,
	    PAGE_SIZE, 1, PAGE_SIZE, 0, NULL, NULL, &p->tag) != 0) {
		p->tag = NULL;
		pages_free(p);
		return (NULL);
	}
	for (i = 0; i < XR_GT_PAGES; i++) {
		if (bus_dmamem_alloc(p->tag, &p->va[i], BUS_DMA_WAITOK |
		    BUS_DMA_ZERO, &p->map[i]) != 0)
			break;
		if (bus_dmamap_load(p->tag, p->map[i], p->va[i], PAGE_SIZE,
		    page_loaded, &p->bus[i], BUS_DMA_NOWAIT) != 0 ||
		    p->bus[i] == ~0ull) {
			bus_dmamem_free(p->tag, p->va[i], p->map[i]);
			break;
		}
		p->count++;
	}
	if (p->count == XR_GT_PAGES)
		return (p);
	pages_free(p);
	return (NULL);
}

static unsigned
xr_irqs(void *arg)
{
	struct xr_softc *sc = arg;

	return (atomic_load_acq_int(&sc->irqs));
}

static void
xr_irq_wait(void *arg, unsigned seen, unsigned us)
{
	struct xr_softc *sc = arg;

	mtx_lock(&sc->irq_lock);
	if (sc->irqs == seen)
		(void)msleep_sbt(__DEVOLATILE(void *, &sc->irqs),
		    &sc->irq_lock, 0, "xrgpu", us * SBT_1US, 0, 0);
	mtx_unlock(&sc->irq_lock);
}

static void
xr_intr(void *arg)
{
	struct xr_softc *sc = arg;

	if (!xr_gt_irq(&sc->gt)) {
		if (++sc->strays == 1000)
			device_printf(sc->self, "interrupts for nothing\n");
		return;
	}
	mtx_lock(&sc->irq_lock);
	atomic_add_rel_int(&sc->irqs, 1);
	wakeup(__DEVOLATILE(void *, &sc->irqs));
	mtx_unlock(&sc->irq_lock);
}

static void
xr_irq_free(struct xr_softc *sc)
{

	if (sc->irq == NULL)
		return;
	if (sc->intr != NULL)
		bus_teardown_intr(sc->self, sc->irq, sc->intr);
	sc->intr = NULL;
	bus_release_resource(sc->self, SYS_RES_IRQ, 1, sc->irq);
	sc->irq = NULL;
	pci_release_msi(sc->self);
}

/* A message-signalled one: a line may be shared. Without, we poll. */
static bool
xr_irq_alloc(struct xr_softc *sc)
{
	int count = 1, rid = 1, on = 1;

	TUNABLE_INT_FETCH("hw.xdrm_radeon.irq", &on);
	if (on == 0 || pci_alloc_msi(sc->self, &count) != 0)
		return (false);
	sc->irq = bus_alloc_resource_any(sc->self, SYS_RES_IRQ, &rid,
	    RF_ACTIVE);
	if (sc->irq == NULL) {
		pci_release_msi(sc->self);
		return (false);
	}
	if (bus_setup_intr(sc->self, sc->irq, INTR_TYPE_MISC | INTR_MPSAFE,
	    NULL, xr_intr, sc, &sc->intr) != 0) {
		sc->intr = NULL;
		xr_irq_free(sc);
		return (false);
	}
	return (true);
}

static void
xr_fw_put(struct xr_softc *sc)
{
	int i;

	for (i = 0; i < FW_COUNT; i++) {
		if (sc->fw[i] != NULL)
			firmware_put(sc->fw[i], FIRMWARE_UNLOAD);
		sc->fw[i] = NULL;
	}
}

/* From gpu-firmware-radeon-kmod-turks and -btc; firmware(9) loads the modules
 * if it can. */
static bool
xr_fw_get(struct xr_softc *sc)
{
	static const char *const names[FW_COUNT] = { "radeon_TURKS_pfp_bin",
	    "radeon_TURKS_me_bin", "radeon_BTC_rlc_bin" };
	int i;

	for (i = 0; i < FW_COUNT; i++) {
		sc->fw[i] = firmware_get(names[i]);
		if (sc->fw[i] == NULL && i != FW_RLC) {
			device_printf(sc->self, "no 3D: no %s (package "
			    "gpu-firmware-radeon-kmod-turks)\n", names[i]);
			xr_fw_put(sc);
			return (false);
		}
	}
	sc->gt.fw.pfp = sc->fw[FW_PFP]->data;
	sc->gt.fw.pfp_size = sc->fw[FW_PFP]->datasize;
	sc->gt.fw.me = sc->fw[FW_ME]->data;
	sc->gt.fw.me_size = sc->fw[FW_ME]->datasize;
	if (sc->fw[FW_RLC] != NULL) {
		sc->gt.rlc = sc->fw[FW_RLC]->data;
		sc->gt.rlc_size = sc->fw[FW_RLC]->datasize;
	} else
		device_printf(sc->self, "no %s (package gpu-firmware-radeon-"
		    "kmod-btc): no interrupts\n", names[FW_RLC]);
	return (true);
}

/* Whatever is left of it. The card is told to forget the pages first; if it
 * can't be, it may write to them at any time: they are nobody else's until
 * the machine restarts, and it is kept from memory. */
static void
xr_gt_off(struct xr_softc *sc)
{

	sx_assert(&gt_lock, SA_XLOCKED);
	if (sc->pages == NULL)
		return;
	xr_gt_irqs(&sc->gt, false);
	xr_irq_free(sc);
	xr_gt_stop(&sc->gt);
	if (sc->gt.dirty) {
		pci_disable_busmaster(sc->self);
		device_printf(sc->self, "the 3D engine was not left as it was "
		    "found: %u pages are lost, and no 3D until the machine "
		    "restarts\n", sc->pages->count);
		sc->gt_gone = true;
	} else {
		if (!sc->master_was)
			pci_disable_busmaster(sc->self);
		pages_free(sc->pages);
	}
	sc->pages = NULL;
	xr_fw_put(sc);
}

static int
xr_gt_on(struct xr_softc *sc)
{
	struct xr_gt *g = &sc->gt;
	int error;

	sx_assert(&gt_lock, SA_XLOCKED);
	if (g->on)
		return (0);
	xr_gt_off(sc);		/* (one that turned itself off) */
	if (sc->gt_gone)
		return (EIO);
	memset(g, 0, sizeof(*g));
	sc->test_error = -1;
	if (!xr_fw_get(sc))
		return (ENOENT);
	if ((sc->pages = pages_alloc(sc->self)) == NULL) {
		xr_fw_put(sc);
		return (ENOMEM);
	}
	g->hw.arg = sc;
	g->hw.rd = xr_rd;
	g->hw.wr = xr_wr;
	g->hw.rd_far = xr_rd_far;
	g->hw.wr_far = xr_wr_far;
	g->hw.delay_us = xr_delay;
	g->hw.now_ns = xr_now;
	g->hw.log = xr_log;
	g->hw.vram = sc->map;
	g->hw.vram_size = VRAM_MAPPED;
	g->hw.scratch = XR_VRAM_NOT_DISPLAY;
	g->hw.scratch_size = XR_GT_VRAM;
	g->pages.count = XR_GT_PAGES;
	g->pages.cpu = sc->pages->va;
	g->pages.bus = sc->pages->bus;
	g->irqs = xr_irqs;
	g->irq_wait = xr_irq_wait;
	sc->master_was = (pci_read_config(sc->self, PCIR_COMMAND, 2) &
	    PCIM_CMD_BUSMASTEREN) != 0;
	pci_enable_busmaster(sc->self);
	error = xr_gt_start(g);
	if (error != 0) {
		xr_gt_off(sc);
		return (error);
	}
	if (g->rlc != NULL && xr_irq_alloc(sc))
		xr_gt_irqs(g, true);
	else
		device_printf(sc->self, "no interrupt: polling\n");
	return (0);
}

static int
xr_gt_try(struct xr_softc *sc, bool hang)
{
	int error;

	if ((error = xr_gt_on(sc)) != 0)
		return (error);
	sc->test_error = xr_gt_test(&sc->gt, hang, &sc->tested);
	device_printf(sc->self, "3D test%s: %s%s\n", hang ?
	    " with a hang" : "", sc->test_error == 0 ? "PASSED" : "NOT PASSED",
	    sc->tested.interrupts ? "" : ", without interrupts");
	if (sc->test_error != 0)
		xr_gt_off(sc);
	return (sc->test_error);
}

/* Video memory for buffers: from after the engine's own to the end, less a bit
 * the firmware may use. False: none. */
static bool
xr_vram_for_buffers(struct xr_softc *sc, uint64_t *first, uint64_t *end)
{
	const uint32_t loc = xr_rd(sc, 0x2024);	/* MC_VM_FB_LOCATION */
	const uint64_t size = ((uint64_t)(loc >> 16) + 1 - (loc & 0xffff)) << 24;

	*first = XR_VRAM_NOT_DISPLAY + XR_GT_VRAM;
	*end = size - (1 << 20);
	return (loc >> 16 >= (loc & 0xffff) && size > *first + (32 << 20));
}

static uint64_t
xr_page_bus(void *pages, size_t i)
{

	return (xdrm_mem_paddr(pages, i));
}

/* Buffers to the card and back, the engine being on. */
static int
xr_buffers_try(struct xr_softc *sc)
{
	struct xdrm_mem *mem[3] = { NULL, NULL, NULL };
	struct xr_mem_report r;
	struct xr_mem *m;
	void *kva[3];
	uint64_t first, end;
	int error = 0, i;

	if (!xr_vram_for_buffers(sc, &first, &end))
		return (ENXIO);
	m = malloc(sizeof(*m), M_DEVBUF, M_WAITOK | M_ZERO);
	memset(&r, 0, sizeof(r));
	for (i = 0; i < 3; i++)
		if ((mem[i] = xdrm_mem_alloc(BUFFERS_TRY, false,
		    &kva[i])) == NULL)
			error = ENOMEM;
	if (error == 0) {
		xr_mem_init(m, &sc->gt, first, end, xr_page_bus);
		error = xr_mem_test(m, (void *const *)mem,
		    (uint32_t *const *)kva, BUFFERS_TRY, &r);
	}
	device_printf(sc->self, "buffers, %u MB of video memory for them: %s "
	    "(%d); %u KB to the card in %u us, back in %u us; %u words "
	    "wrong\n", (unsigned)((end - first) >> 20), error == 0 ? "PASSED" :
	    "NOT PASSED", error, BUFFERS_TRY >> 10, r.in_us, r.out_us, r.wrong);
	/* An engine that is lost may still write to them: they are kept. */
	if (sc->gt.on)
		for (i = 0; i < 3; i++)
			xdrm_mem_free(mem[i]);
	free(m, M_DEVBUF);
	return (error);
}

static int
xr_sysctl_gpu(SYSCTL_HANDLER_ARGS)
{
	struct xr_softc *sc = arg1;
	int error, val;

	sx_xlock(&gt_lock);
	val = sc->gt.on;
	sx_xunlock(&gt_lock);
	error = sysctl_handle_int(oidp, &val, 0, req);
	if (error != 0 || req->newptr == NULL)
		return (error);
	if (val < 0 || val > 3)
		return (EINVAL);
	sx_xlock(&gt_lock);
	if (sc->dev == NULL)
		error = ENXIO;
	else if (sc->dev->gpu != NULL)
		error = EBUSY;		/* it is the programs' */
	else if (val == 0)
		xr_gt_off(sc);
	else
		error = xr_gt_try(sc, val == 2);
	if (error == 0 && val == 3)
		error = xr_buffers_try(sc);
	sx_xunlock(&gt_lock);
	return (error);
}

static int
xr_sysctl_gpu_status(SYSCTL_HANDLER_ARGS)
{
	struct xr_softc *sc = arg1;
	const struct xr_gt *g = &sc->gt;
	char line[240];

	sx_xlock(&gt_lock);
	snprintf(line, sizeof(line), "%s; test %s; drew in %u us; recovered "
	    "in %u us; signals %u, interrupts %u, others %u, lost %u; resets %u; "
	    "accesses refused %u",
	    g->on ? "on" : "off", sc->test_error < 0 ? "not run" :
	    sc->test_error == 0 ? "passed" : "NOT passed", sc->tested.draw_us,
	    sc->tested.recover_us, g->seq, g->done_irqs, g->other_irqs,
	    g->lost_irqs, g->resets, g->refusals);
	sx_xunlock(&gt_lock);
	return (sysctl_handle_string(oidp, line, sizeof(line), req));
}

/*
 * How fast the card runs, as it was left: nothing here sets its clocks or its
 * link. Only read. The engine's clock by what Linux's cypress_dpm.c writes
 * (reference x feedback / 16384 / (1 + reference divider) / post divider); the
 * registers themselves too, as that is not tried on this card.
 */
#define CG_SPLL_FUNC_CNTL	0x600u	/* bit 3 bypass; 4-9 ref div; 20-26 post div */
#define CG_SPLL_FUNC_CNTL_2	0x604u
#define CG_SPLL_FUNC_CNTL_3	0x608u	/* bits 0-25: the feedback divider */
#define MPLL_AD_FUNC_CNTL	0x624u
#define MPLL_AD_FUNC_CNTL_2	0x628u
#define GENERAL_PWRMGT		0x63cu

static int
xr_sysctl_gpu_clocks(SYSCTL_HANDLER_ARGS)
{
	struct xr_softc *sc = arg1;
	struct xr_atom a;
	const char *why;
	size_t size = 128 << 10;
	void *bios;
	uint32_t ref = 0, def_s = 0, def_m = 0, r0, r2, r3, m0, m1, pm;
	uint32_t refdiv, pdiv, fb, sta = 0, cap = 0;
	uint64_t sclk = 0;
	char line[400];
	int off;

	sx_xlock(&gt_lock);
	bios = sc->bios != NULL ? sc->bios : read_bios(sc, &size);
	if (bios != NULL && xr_atom_open(&a, bios, size, &why)) {
		ref = a.ref_clock;
		def_s = a.default_sclk;
		def_m = a.default_mclk;
	}
	if (bios != sc->bios)
		free(bios, M_DEVBUF);
	r0 = xr_rd(sc, CG_SPLL_FUNC_CNTL);
	r2 = xr_rd(sc, CG_SPLL_FUNC_CNTL_2);
	r3 = xr_rd(sc, CG_SPLL_FUNC_CNTL_3);
	m0 = xr_rd(sc, MPLL_AD_FUNC_CNTL);
	m1 = xr_rd(sc, MPLL_AD_FUNC_CNTL_2);
	pm = xr_rd(sc, GENERAL_PWRMGT);
	sx_xunlock(&gt_lock);
	refdiv = (r0 >> 4) & 0x3f;
	pdiv = (r0 >> 20) & 0x7f;
	fb = r3 & 0x3ffffff;
	if ((r0 & (1u << 3)) != 0)
		sclk = ref;		/* bypassed: the reference itself */
	else if (pdiv != 0)
		sclk = (uint64_t)ref * fb / 16384 / (1 + refdiv) / pdiv;
	if (pci_find_cap(sc->self, PCIY_EXPRESS, &off) == 0) {
		sta = pci_read_config(sc->self, off + PCIER_LINK_STA, 2);
		cap = pci_read_config(sc->self, off + PCIER_LINK_CAP, 4);
	}
	snprintf(line, sizeof(line), "engine about %u.%02u MHz%s (the firmware "
	    "means %u.%02u; reference %u.%02u, feedback 0x%x, dividers %u and "
	    "%u); memory meant to be %u.%02u MHz; link generation %u of %u, "
	    "%u lanes of %u; registers 0x600: 0x%08x 0x%08x 0x%08x, 0x624: "
	    "0x%08x 0x%08x, 0x63c: 0x%08x",
	    (unsigned)(sclk / 100), (unsigned)(sclk % 100),
	    (r0 & (1u << 3)) != 0 ? " (bypassed)" : "", def_s / 100,
	    def_s % 100, ref / 100, ref % 100, fb, refdiv, pdiv, def_m / 100,
	    def_m % 100, sta & 0xf, cap & 0xf, (sta >> 4) & 0x3f,
	    (cap >> 4) & 0x3f, r0, r2, r3, m0, m1, pm);
	return (sysctl_handle_string(oidp, line, sizeof(line), req));
}

/* The engine's clock as the registers have it, in 10 kHz; 0 if they make
 * no sense. */
static uint32_t
engine_clock(struct xr_softc *sc, uint32_t ref)
{
	uint32_t r0 = xr_rd(sc, CG_SPLL_FUNC_CNTL);
	uint32_t fb = xr_rd(sc, CG_SPLL_FUNC_CNTL_3) & 0x3ffffff;
	uint32_t refdiv = (r0 >> 4) & 0x3f, pdiv = (r0 >> 20) & 0x7f;

	if ((r0 & (1u << 3)) != 0)
		return (ref);
	if (pdiv == 0)
		return (0);
	return ((uint32_t)((uint64_t)ref * fb / 16384 / (1 + refdiv) / pdiv));
}

/* The card's own thermometer, in degrees C (as Linux's evergreen_get_temp
 * reads it for all of these but Juniper). */
#define CG_MULT_THERMAL_STATUS	0x740u	/* bits 16-26: half degrees */

static int
card_temp(struct xr_softc *sc)
{
	uint32_t t = (xr_rd(sc, CG_MULT_THERMAL_STATUS) >> 16) & 0x7ff;

	if ((t & 0x400) != 0)
		return (-128);
	if ((t & 0x200) != 0)
		return (127);
	if ((t & 0x100) != 0)
		return (-(int)((0x200 - (t & 0x1ff)) / 2));
	return ((int)(t & 0xff) / 2);
}

/*
 * The registers the firmware's SetMemoryClock reads on this kind of card (seen
 * by running it on made-up ones), and the memory PLL's and the memory
 * controller's sequencer's around them: "register value" a line, in hex.
 * Only read, none of them through an index register; nothing is written.
 */
static const uint16_t mem_regs[] = {
	0x0600, 0x0604, 0x0608, 0x060c, 0x061c, 0x0620, 0x0624, 0x0628,
	0x062c, 0x0630, 0x0634, 0x0638, 0x063c, 0x0648, 0x064c, 0x0740,
	0x0e50, 0x1734, 0x2000, 0x20ac, 0x2740, 0x2760, 0x2774, 0x2778,
	0x27ac, 0x27cc, 0x2804, 0x2808, 0x2878, 0x2898, 0x289c, 0x28b4,
	0x28b8, 0x28bc, 0x28c0, 0x28c8, 0x28e8, 0x2924, 0x2928, 0x292c,
	0x2930, 0x2934, 0x293c, 0x2940, 0x2944, 0x2948, 0x294c, 0x2954,
	0x2958, 0x295c, 0x297c, 0x29cc, 0x29d0, 0x29d4, 0x2a00, 0x2a04,
	0x2a08, 0x2a0c, 0x2a10, 0x2a14, 0x2a18, 0x2a1c, 0x2a20, 0x2a24,
	0x2a28, 0x2a2c, 0x2a30, 0x2a34, 0x2a38, 0x2a3c, 0x2a64, 0x2a68,
	0x2aac, 0x2ad4, 0x2af0, 0x2b38, 0x5490,
};

static int
xr_sysctl_gpu_mem_regs(SYSCTL_HANDLER_ARGS)
{
	struct xr_softc *sc = arg1;
	const size_t size = nitems(mem_regs) * 14 + 1;
	char *text;
	size_t at = 0;
	unsigned i;
	int error;

	text = malloc(size, M_DEVBUF, M_WAITOK | M_ZERO);
	sx_xlock(&gt_lock);
	for (i = 0; i < nitems(mem_regs) && at + 14 < size; i++) {
		if ((rman_res_t)mem_regs[i] + 4 > rman_get_size(sc->regs))
			continue;
		at += snprintf(text + at, size - at, "%04x %08x\n", mem_regs[i],
		    xr_rd(sc, mem_regs[i]));
	}
	sx_xunlock(&gt_lock);
	error = sysctl_handle_string(oidp, text, at + 1, req);
	free(text, M_DEVBUF);
	return (error);
}

/*
 * The memory controller's program (GDDR5 memory needs one to run at more than
 * its slowest; this iMac's firmware leaves the card without). As Linux's
 * ni_mc_load_microcode() does it, and with its table for this kind of card
 * (ni.c: Copyright 2010 Advanced Micro Devices, Inc., under the MIT licence).
 * The program is the package's (gpu-firmware-radeon-kmod-turks), not ours.
 * Only when asked (dev.drmn.N.gpu_mem_program=1), only with the 3D engine off,
 * only if the memory is GDDR5 and no program runs.
 */
#define MC_SEQ_SUP_CNTL		0x28c8u		/* bit 0: runs */
#define MC_SEQ_SUP_PGM		0x28ccu
#define MC_IO_PAD_CNTL_D0	0x29d0u		/* bit 8: trained */
#define MC_SEQ_MISC0		0x2a00u		/* bits 28-31: 5 is GDDR5 */
#define MC_SEQ_IO_DEBUG_INDEX	0x2a44u
#define MC_SEQ_IO_DEBUG_DATA	0x2a48u
#define XR_MC_WORDS		6024

static const uint32_t turks_io_mc_regs[][2] = {
	{ 0x00000077, 0xff010100 },
	{ 0x00000078, 0x00000000 },
	{ 0x00000079, 0x00001434 },
	{ 0x0000007a, 0xcc08ec08 },
	{ 0x0000007b, 0x00040000 },
	{ 0x0000007c, 0x000080c0 },
	{ 0x0000007d, 0x09000000 },
	{ 0x0000007e, 0x00210404 },
	{ 0x00000081, 0x08a8e800 },
	{ 0x00000082, 0x00030444 },
	{ 0x00000083, 0x00000000 },
	{ 0x00000085, 0x00000001 },
	{ 0x00000086, 0x00000002 },
	{ 0x00000087, 0x48490000 },
	{ 0x00000088, 0x20244647 },
	{ 0x00000089, 0x00000005 },
	{ 0x0000008b, 0x66030000 },
	{ 0x0000008c, 0x00006603 },
	{ 0x0000008d, 0x00000100 },
	{ 0x0000008f, 0x00001c0a },
	{ 0x00000090, 0xff000001 },
	{ 0x00000094, 0x00101101 },
	{ 0x00000095, 0x00000fff },
	{ 0x00000096, 0x00116fff },
	{ 0x00000097, 0x60010000 },
	{ 0x00000098, 0x10010000 },
	{ 0x00000099, 0x00006000 },
	{ 0x0000009a, 0x00001000 },
	{ 0x0000009f, 0x00936a00 },
};

/* The sum of 4 MB of the card's memory as the processor sees it, 64 MB in:
 * beyond the screen's picture, which the console changes as it prints. To see
 * whether the memory kept what it held. */
static uint32_t
xr_vram_sum(struct xr_softc *sc)
{
	const uint32_t *p = sc->map;
	size_t i, n = ((size_t)4 << 20) / 4;
	uint32_t sum = 0;

	if (p == NULL)
		return (0);
	p += ((size_t)64 << 20) / 4;
	for (i = 0; i < n; i++)
		sum = sum * 31 + p[i];
	return (sum);
}

/*
 * The display kept from reading the card's memory while that memory is
 * retrained or its clock changes. Nothing here sets a mode afterwards (the
 * firmware's stays), so a display that lost its place in the picture then
 * (seen on the iMac: the picture 640 pixels to the right, wrapped around,
 * with every register as it should be) keeps it lost until the next boot.
 * As the start of Linux's evergreen_mc_stop() and the end of its
 * evergreen_mc_resume(): the read requests are turned off in the vertical
 * blank, and on again, with a frame waited after each. The timing goes on
 * all the while, so the panel stays in step; it shows black for a moment.
 */
#define XR_CRTC_STATUS_REG(c)	(0x6e8cu + XR_CRTC_OFF(c))	/* bit 0: in vblank */
#define XR_CRTC_UPDATE_LOCK(c)	(0x6ed4u + XR_CRTC_OFF(c))
#define XR_CRTC_ON		(1u << 0)
#define XR_CRTC_NO_READS	(1u << 24)

/* A whole frame, or 50 ms if the counter stands still. */
static void
xr_display_frame(struct xr_softc *sc, unsigned c)
{
	uint32_t was = xr_rd(sc, XR_CRTC_FRAMES(c));
	unsigned i;

	for (i = 0; i < 5000 && xr_rd(sc, XR_CRTC_FRAMES(c)) == was; i++)
		DELAY(10);
}

/* To the start of the next vertical blank; 50 ms at most. */
static void
xr_display_vblank(struct xr_softc *sc, unsigned c)
{
	unsigned i;

	for (i = 0; i < 2500 && (xr_rd(sc, XR_CRTC_STATUS_REG(c)) & 1) != 0; i++)
		DELAY(10);
	for (i = 0; i < 2500 && (xr_rd(sc, XR_CRTC_STATUS_REG(c)) & 1) == 0; i++)
		DELAY(10);
}

/* Which displays were reading: a bit each, for xr_display_reads(). */
static unsigned
xr_display_quiet(struct xr_softc *sc)
{
	uint32_t v;
	unsigned c, were = 0;

	for (c = 0; c < XR_CRTCS; c++) {
		v = xr_rd(sc, XR_CRTC_CONTROL(c));
		if (v == 0xffffffffu || (v & XR_CRTC_ON) == 0 ||
		    (v & XR_CRTC_NO_READS) != 0)
			continue;
		xr_display_vblank(sc, c);
		xr_wr(sc, XR_CRTC_UPDATE_LOCK(c), 1);
		xr_wr(sc, XR_CRTC_CONTROL(c), v | XR_CRTC_NO_READS);
		xr_wr(sc, XR_CRTC_UPDATE_LOCK(c), 0);
		xr_display_frame(sc, c);
		were |= 1u << c;
	}
	return (were);
}

static void
xr_display_reads(struct xr_softc *sc, unsigned were)
{
	unsigned c;

	for (c = 0; c < XR_CRTCS; c++) {
		if ((were & 1u << c) == 0)
			continue;
		xr_display_vblank(sc, c);
		xr_wr(sc, XR_CRTC_UPDATE_LOCK(c), 1);
		xr_wr(sc, XR_CRTC_CONTROL(c),
		    xr_rd(sc, XR_CRTC_CONTROL(c)) & ~XR_CRTC_NO_READS);
		xr_wr(sc, XR_CRTC_UPDATE_LOCK(c), 0);
		xr_display_frame(sc, c);
	}
}

static int
xr_mem_program(struct xr_softc *sc, char *said, size_t size)
{
	const struct firmware *fw;
	const uint8_t *w;
	uint32_t before, after, misc, sup;
	unsigned i, waited, reading;

	sx_assert(&gt_lock, SA_XLOCKED);
	if (sc->gt.on) {
		snprintf(said, size, "not done: the 3D engine is on");
		return (EBUSY);
	}
	misc = xr_rd(sc, MC_SEQ_MISC0);
	sup = xr_rd(sc, MC_SEQ_SUP_CNTL);
	if ((misc >> 28) != 5) {
		snprintf(said, size, "not done: the memory isn't GDDR5 "
		    "(0x2a00 is 0x%08x)", misc);
		return (ENODEV);
	}
	if ((sup & 1) != 0) {
		snprintf(said, size, "not done: a program runs already "
		    "(0x28c8 is 0x%08x)", sup);
		return (0);
	}
	fw = firmware_get("radeon_TURKS_mc_bin");
	if (fw == NULL || fw->datasize != XR_MC_WORDS * 4) {
		snprintf(said, size, "not done: %s", fw == NULL ?
		    "no radeon_TURKS_mc_bin (package gpu-firmware-radeon-"
		    "kmod-turks)" : "radeon_TURKS_mc_bin isn't 24096 bytes");
		if (fw != NULL)
			firmware_put(fw, FIRMWARE_UNLOAD);
		return (ENOENT);
	}
	before = xr_vram_sum(sc);
	reading = xr_display_quiet(sc);
	/* Stopped and made writable. */
	xr_wr(sc, MC_SEQ_SUP_CNTL, 0x00000008);
	xr_wr(sc, MC_SEQ_SUP_CNTL, 0x00000010);
	for (i = 0; i < nitems(turks_io_mc_regs); i++) {
		xr_wr(sc, MC_SEQ_IO_DEBUG_INDEX, turks_io_mc_regs[i][0]);
		xr_wr(sc, MC_SEQ_IO_DEBUG_DATA, turks_io_mc_regs[i][1]);
	}
	w = fw->data;
	for (i = 0; i < XR_MC_WORDS; i++, w += 4)
		xr_wr(sc, MC_SEQ_SUP_PGM, be32dec(w));
	/* Started. */
	xr_wr(sc, MC_SEQ_SUP_CNTL, 0x00000008);
	xr_wr(sc, MC_SEQ_SUP_CNTL, 0x00000004);
	xr_wr(sc, MC_SEQ_SUP_CNTL, 0x00000001);
	firmware_put(fw, FIRMWARE_UNLOAD);
	/* Until the memory says it is trained; 100 ms at most, as Linux. */
	for (waited = 0; waited < 100000; waited += 10) {
		if ((xr_rd(sc, MC_IO_PAD_CNTL_D0) & (1u << 8)) != 0)
			break;
		DELAY(10);
	}
	pause("xrmc", hz / 10);
	xr_display_reads(sc, reading);
	after = xr_vram_sum(sc);
	sup = xr_rd(sc, MC_SEQ_SUP_CNTL);
	snprintf(said, size, "loaded; %s (0x28c8 is 0x%08x); trained %s after "
	    "%u us (0x29d0 is 0x%08x); the memory reads %s",
	    (sup & 1) != 0 ? "it runs" : "it does NOT run", sup,
	    waited < 100000 ? "yes" : "NO", waited,
	    xr_rd(sc, MC_IO_PAD_CNTL_D0),
	    before == after ? "the same as before" : "DIFFERENT from before");
	device_printf(sc->self, "memory controller program: %s\n", said);
	return (0);
}

static int
xr_sysctl_gpu_mem_program(SYSCTL_HANDLER_ARGS)
{
	struct xr_softc *sc = arg1;
	int error, val = 0;

	error = sysctl_handle_int(oidp, &val, 0, req);
	if (error != 0 || req->newptr == NULL) {
		if (error == 0 && req->oldptr != NULL)
			return (0);
		return (error);
	}
	if (val != 1)
		return (EINVAL);
	sx_xlock(&gt_lock);
	error = xr_mem_program(sc, sc->mem_said, sizeof(sc->mem_said));
	sx_xunlock(&gt_lock);
	return (error);
}

static int
xr_sysctl_gpu_mem_said(SYSCTL_HANDLER_ARGS)
{
	struct xr_softc *sc = arg1;
	char line[sizeof(sc->mem_said)];

	sx_xlock(&gt_lock);
	strlcpy(line, sc->mem_said[0] != 0 ? sc->mem_said : "not asked",
	    sizeof(line));
	sx_xunlock(&gt_lock);
	return (sysctl_handle_string(oidp, line, sizeof(line), req));
}

/* The PLL can't make every clock: 398 MHz comes out as 397.96. Within 1 % is
 * that speed. */
static bool
same_speed(uint32_t is, uint32_t asked)
{
	uint32_t off = is > asked ? is - asked : asked - is;

	return (off <= asked / 100);
}

/*
 * The engine's speed, set to one of those the firmware's power table has
 * (mhz: its whole megahertz), by the video BIOS's own programs, as Linux's
 * radeon does without its "dpm": the voltage before a faster clock, after a
 * slower one, and the table's voltage for it, no other. Not while the engine
 * is the programs'. The memory's clock stays as it is. With gt_lock.
 */
static int
set_speed(struct xr_softc *sc, const struct xr_atom *a, int mhz)
{
	struct xr_speed sp[XR_SPEEDS];
	struct xr_table t;
	struct xr_exec *x;
	uint32_t p[8], now, got;
	unsigned n, i, step;
	bool volts;
	int error = 0;

	sx_assert(&gt_lock, SA_XLOCKED);
	n = xr_atom_speeds(a, sp, XR_SPEEDS);
	for (i = 0; i < n && (int)(sp[i].sclk / 100) != mhz; i++)
		;
	if (i == n)
		return (EINVAL);	/* not one of the table's */
	if (sc->dev != NULL && sc->dev->gpu != NULL)
		return (EBUSY);		/* it is the programs' */
	if (!xr_atom_command(a, XR_CMD_SET_VOLTAGE, &t) || t.major != 1 ||
	    t.minor != 2 || !xr_atom_command(a, XR_CMD_SET_ENGINE_CLOCK, &t)) {
		device_printf(sc->self, "engine speed: the video BIOS has no "
		    "way we know of setting it\n");
		return (EOPNOTSUPP);
	}
	now = engine_clock(sc, a->ref_clock);
	if (now == 0)
		return (EIO);
	if (same_speed(now, sp[i].sclk))
		return (0);
	x = malloc(sizeof(*x) + XR_SCRATCH * sizeof(uint32_t), M_DEVBUF,
	    M_WAITOK | M_ZERO);
	x->atom = a;
	x->arg = sc;
	x->rd = xr_rd;
	x->wr = xr_wr;
	x->delay_us = xr_delay;
	x->scratch = (uint32_t *)(x + 1);
	for (step = 0; step < 2 && error == 0; step++) {
		volts = (step == 0) == (sp[i].sclk > now);
		memset(p, 0, sizeof(p));
		if (volts) {
			/* The core's (type 1), set (mode 0), in mV. */
			p[0] = 1u | (uint32_t)sp[i].vddc << 16;
			if (!xr_exec(x, XR_CMD_SET_VOLTAGE, p, 8))
				error = EIO;
			xr_delay(sc, 2000);
		} else {
			p[0] = sp[i].sclk;	/* 10 kHz */
			if (!xr_exec(x, XR_CMD_SET_ENGINE_CLOCK, p, 8))
				error = EIO;
		}
		if (error != 0)
			device_printf(sc->self, "engine speed: video BIOS, "
			    "%s: %s at 0x%x\n", volts ? "voltage" : "clock",
			    x->why, x->where);
	}
	got = engine_clock(sc, a->ref_clock);
	device_printf(sc->self, "engine speed: %u.%02u MHz at %u mV asked; it "
	    "was about %u.%02u and is about %u.%02u\n", sp[i].sclk / 100,
	    sp[i].sclk % 100, sp[i].vddc, now / 100, now % 100, got / 100,
	    got % 100);
	if (error == 0 && !same_speed(got, sp[i].sclk))
		error = EIO;
	free(x, M_DEVBUF);
	return (error);
}

/*
 * The card's memory written and read back: 1 MB of it, 72 MB in (beyond the
 * screen's picture and what xr_vram_sum() reads), with two patterns; what it
 * held is put back. How many words came back wrong.
 */
static unsigned
xr_vram_test(struct xr_softc *sc)
{
	volatile uint32_t *p;
	uint32_t *kept;
	const size_t n = ((size_t)1 << 20) / 4;
	size_t i;
	unsigned wrong = 0, pass;

	if (sc->map == NULL)
		return (0);
	p = (volatile uint32_t *)sc->map + ((size_t)72 << 20) / 4;
	kept = malloc(n * 4, M_DEVBUF, M_WAITOK);
	for (i = 0; i < n; i++)
		kept[i] = p[i];
	for (pass = 0; pass < 2; pass++) {
		for (i = 0; i < n; i++)
			p[i] = (uint32_t)(i * 2654435761u) ^
			    (pass != 0 ? 0xffffffffu : 0);
		for (i = 0; i < n; i++)
			if (p[i] != ((uint32_t)(i * 2654435761u) ^
			    (pass != 0 ? 0xffffffffu : 0)))
				wrong++;
	}
	for (i = 0; i < n; i++)
		p[i] = kept[i];
	free(kept, M_DEVBUF);
	return (wrong);
}

/*
 * The memory's clock, set to what the firmware's table has beside the speed
 * the engine runs at now (on this iMac 149 MHz with 100, 900 MHz with 398 and
 * 725), by the video BIOS's own SetMemoryClock, as Linux does without its
 * power management: the engine's speed and voltage are set first, going up
 * and going down, then this. Only with the 3D engine off and the memory
 * controller's program running. What it came to is left in sc->mem_said.
 */
static int
set_mem_speed(struct xr_softc *sc, const struct xr_atom *a)
{
	struct xr_speed sp[XR_SPEEDS];
	struct xr_table t;
	struct xr_exec *x;
	uint32_t p[8], now, before, after;
	unsigned n, i, wrong, reading;
	bool ok;

	sx_assert(&gt_lock, SA_XLOCKED);
	if (sc->gt.on || (sc->dev != NULL && sc->dev->gpu != NULL)) {
		snprintf(sc->mem_said, sizeof(sc->mem_said),
		    "clock not set: the 3D engine is on");
		return (EBUSY);
	}
	if ((xr_rd(sc, MC_SEQ_SUP_CNTL) & 1) == 0) {
		snprintf(sc->mem_said, sizeof(sc->mem_said), "clock not set: "
		    "the memory controller has no program (gpu_mem_program)");
		return (ENXIO);
	}
	if (!xr_atom_command(a, XR_CMD_SET_MEMORY_CLOCK, &t) || t.major != 1 ||
	    t.minor != 1) {
		snprintf(sc->mem_said, sizeof(sc->mem_said), "clock not set: "
		    "the video BIOS has no way we know of setting it");
		return (EOPNOTSUPP);
	}
	now = engine_clock(sc, a->ref_clock);
	n = xr_atom_speeds(a, sp, XR_SPEEDS);
	for (i = 0; i < n && !same_speed(now, sp[i].sclk); i++)
		;
	if (i == n || sp[i].mclk < 10000 || sp[i].mclk > 100000) {
		snprintf(sc->mem_said, sizeof(sc->mem_said), "clock not set: "
		    "the table has none for the engine's %u.%02u MHz",
		    now / 100, now % 100);
		return (EINVAL);
	}
	x = malloc(sizeof(*x) + XR_SCRATCH * sizeof(uint32_t), M_DEVBUF,
	    M_WAITOK | M_ZERO);
	x->atom = a;
	x->arg = sc;
	x->rd = xr_rd;
	x->wr = xr_wr;
	x->delay_us = xr_delay;
	x->scratch = (uint32_t *)(x + 1);
	before = xr_vram_sum(sc);
	memset(p, 0, sizeof(p));
	p[0] = sp[i].mclk;		/* 10 kHz */
	reading = xr_display_quiet(sc);
	ok = xr_exec(x, XR_CMD_SET_MEMORY_CLOCK, p, 8);
	xr_delay(sc, 20000);
	xr_display_reads(sc, reading);
	after = xr_vram_sum(sc);
	wrong = xr_vram_test(sc);
	snprintf(sc->mem_said, sizeof(sc->mem_said), "memory clock %u.%02u "
	    "MHz (engine at %u.%02u): the video BIOS %s%s; what the memory "
	    "held reads %s; written and read back, %u of 524288 words wrong",
	    sp[i].mclk / 100, sp[i].mclk % 100, now / 100, now % 100,
	    ok ? "did it" : "STOPPED: ", ok ? "" : x->why,
	    before == after ? "the same" : "DIFFERENT", wrong);
	device_printf(sc->self, "%s\n", sc->mem_said);
	free(x, M_DEVBUF);
	return (ok && wrong == 0 ? 0 : EIO);
}

static int
xr_sysctl_gpu_mem_speed(SYSCTL_HANDLER_ARGS)
{
	struct xr_softc *sc = arg1;
	struct xr_atom a;
	const char *why;
	size_t size = 128 << 10;
	void *bios;
	int error, val = 0;

	error = sysctl_handle_int(oidp, &val, 0, req);
	if (error != 0 || req->newptr == NULL)
		return (error);
	if (val != 1)
		return (EINVAL);
	sx_xlock(&gt_lock);
	bios = sc->bios != NULL ? sc->bios : read_bios(sc, &size);
	if (bios == NULL || !xr_atom_open(&a, bios, size, &why))
		error = ENXIO;
	else
		error = set_mem_speed(sc, &a);
	if (bios != sc->bios)
		free(bios, M_DEVBUF);
	sx_xunlock(&gt_lock);
	return (error);
}

/* Written 1: the display stops reading the memory for a frame and starts
 * again, which puts a picture that lost its place back (if it does: a try). */
static int
xr_sysctl_display_again(SYSCTL_HANDLER_ARGS)
{
	struct xr_softc *sc = arg1;
	unsigned reading;
	int error, val = 0;

	error = sysctl_handle_int(oidp, &val, 0, req);
	if (error != 0 || req->newptr == NULL)
		return (error);
	if (val != 1)
		return (EINVAL);
	sx_xlock(&gt_lock);
	reading = xr_display_quiet(sc);
	pause("xrdsp", hz / 10);
	xr_display_reads(sc, reading);
	sx_xunlock(&gt_lock);
	device_printf(sc->self, "the display read anew (displays 0x%x)\n",
	    reading);
	return (0);
}

/* Read: the table's speeds, the one the engine runs at, and how warm the
 * card is. Written: one of them (its MHz), see set_speed(). */
static int
xr_sysctl_gpu_speed(SYSCTL_HANDLER_ARGS)
{
	struct xr_softc *sc = arg1;
	struct xr_atom a;
	struct xr_speed sp[XR_SPEEDS];
	const char *why = NULL;
	size_t size = 128 << 10;
	void *bios;
	uint32_t now;
	unsigned n, i, at = 0;
	char line[200];
	int error;

	sx_xlock(&gt_lock);
	bios = sc->bios != NULL ? sc->bios : read_bios(sc, &size);
	if (bios == NULL || !xr_atom_open(&a, bios, size, &why)) {
		sx_xunlock(&gt_lock);
		if (bios != NULL && bios != sc->bios)
			free(bios, M_DEVBUF);
		return (ENXIO);
	}
	n = xr_atom_speeds(&a, sp, XR_SPEEDS);
	now = engine_clock(sc, a.ref_clock);
	for (i = 0; i < n; i++)
		at += snprintf(line + at, sizeof(line) - at, "%u.%02u MHz at "
		    "%u mV; ", sp[i].sclk / 100, sp[i].sclk % 100, sp[i].vddc);
	snprintf(line + at, sizeof(line) - at, "now about %u.%02u MHz; the "
	    "card is at %d C", now / 100, now % 100, card_temp(sc));
	sx_xunlock(&gt_lock);
	error = sysctl_handle_string(oidp, line, sizeof(line), req);
	if (error == 0 && req->newptr != NULL) {
		sx_xlock(&gt_lock);
		error = set_speed(sc, &a, (int)strtol(line, NULL, 10));
		sx_xunlock(&gt_lock);
	}
	if (bios != sc->bios)
		free(bios, M_DEVBUF);
	return (error);
}

static void
xr_free(struct xr_softc *sc)
{

	free(sc->bios, M_DEVBUF);
	sc->bios = NULL;
	if (sc->map != NULL)
		pmap_unmapdev(sc->map, VRAM_MAPPED);
	sc->map = NULL;
	if (sc->vram != NULL)
		bus_release_resource(sc->self, SYS_RES_MEMORY, sc->vram_rid,
		    sc->vram);
	sc->vram = NULL;
	if (sc->regs != NULL)
		bus_release_resource(sc->self, SYS_RES_MEMORY, sc->regs_rid,
		    sc->regs);
	sc->regs = NULL;
	mtx_destroy(&sc->irq_lock);
	mtx_destroy(&sc->far_lock);
}

/* The engine and the memory at the speeds asked for: as the driver starts,
 * and again after a sleep, which leaves the card at the firmware's. */
static void
xr_speeds(struct xr_softc *sc)
{
	device_t dev = sc->self;
	int speed = 0, not_set = 0, mem = 0;

	/* hw.xdrm_radeon.speed: the engine at that one of its table's
	 * speeds (MHz) from here on, before anything uses it. Untried on most
	 * cards: nothing is changed unless it is asked for. */
	TUNABLE_INT_FETCH("hw.xdrm_radeon.speed", &speed);
	if (speed > 0) {
		struct xr_atom a;
		const char *why = NULL;
		size_t size = 128 << 10;
		void *bios = sc->bios != NULL ? sc->bios : read_bios(sc, &size);

		sx_xlock(&gt_lock);
		if (bios == NULL || !xr_atom_open(&a, bios, size, &why))
			not_set = ENXIO;
		else
			not_set = set_speed(sc, &a, speed);
		if (not_set != 0)
			device_printf(dev, "engine speed: %d MHz not set "
			    "(error %d)\n", speed, not_set);
		sx_xunlock(&gt_lock);
		if (bios != sc->bios)
			free(bios, M_DEVBUF);
	}
	/* hw.xdrm_radeon.mem=1: the memory's clock too, at the table's for
	 * the engine's speed (see set_mem_speed()), the memory controller
	 * given its program first if it has none. Before anything uses the
	 * memory but the screen. Tried on one card only: not unless asked. */
	TUNABLE_INT_FETCH("hw.xdrm_radeon.mem", &mem);
	if (mem > 0 && not_set == 0) {
		struct xr_atom a;
		const char *why = NULL;
		size_t size = 128 << 10;
		void *bios = sc->bios != NULL ? sc->bios : read_bios(sc, &size);

		sx_xlock(&gt_lock);
		if (bios == NULL || !xr_atom_open(&a, bios, size, &why))
			device_printf(dev, "memory clock: no video BIOS\n");
		else if (xr_mem_program(sc, sc->mem_said,
		    sizeof(sc->mem_said)) != 0)
			device_printf(dev, "memory clock not set: %s\n",
			    sc->mem_said);
		else if (set_mem_speed(sc, &a) != 0)
			device_printf(dev, "memory clock: NOT as asked: %s\n",
			    sc->mem_said);
		sx_xunlock(&gt_lock);
		if (bios != sc->bios)
			free(bios, M_DEVBUF);
	}
}

static int
xr_attach(device_t dev)
{
	struct xr_softc *sc = device_get_softc(dev);
	struct xr_hw hw;
	struct xr_gem_card card;
	const char *why = NULL, *native;
	uint64_t first, end;
	int error, gt = 0, programs = 0;
	int compute = 0;

	if ((native = xdrm_native_driver()) != NULL) {
		device_printf(dev, "%s is loaded: not attaching\n", native);
		return (EBUSY);
	}
	sc->self = dev;
	sc->test_error = -1;
	mtx_init(&sc->far_lock, "xrfar", NULL, MTX_DEF);
	mtx_init(&sc->irq_lock, "xrgpu", NULL, MTX_DEF);
	sc->regs_rid = PCIR_BAR(2);
	sc->regs = bus_alloc_resource_any(dev, SYS_RES_MEMORY, &sc->regs_rid,
	    RF_ACTIVE | RF_SHAREABLE);
	/* Not activated: that would map it uncached. The console has it
	 * write-combining, and so must we. */
	sc->vram_rid = PCIR_BAR(0);
	sc->vram = bus_alloc_resource_any(dev, SYS_RES_MEMORY, &sc->vram_rid,
	    RF_SHAREABLE);
	if (sc->regs == NULL || sc->vram == NULL ||
	    rman_get_size(sc->regs) < XR_MMIO_SIZE ||
	    rman_get_size(sc->vram) < VRAM_MAPPED) {
		device_printf(dev, "no registers or video memory\n");
		error = ENXIO;
		goto fail;
	}
	if ((why = console_blocker(sc)) != NULL) {
		device_printf(dev, "cannot take over the screen: %s\n", why);
		error = ENXIO;
		goto fail;
	}
	sc->map = pmap_mapdev_attr(rman_get_start(sc->vram), VRAM_MAPPED,
	    VM_MEMATTR_WRITE_COMBINING);
	if (sc->map == NULL) {
		error = ENOMEM;
		goto fail;
	}

	memset(&hw, 0, sizeof(hw));
	hw.arg = sc;
	hw.rd = xr_rd;
	hw.wr = xr_wr;
	hw.wr_far = xr_wr_far;
	hw.delay_us = xr_delay;
	hw.vram = sc->map;
	hw.vram_size = VRAM_MAPPED;
	/* Apple's 6740: how it lights the panel is read from its video BIOS. */
	hw.light = pci_get_subvendor(dev) == 0x106b &&
	    pci_get_subdevice(dev) == 0x6740;
	TUNABLE_BOOL_FETCH("hw.xdrm_radeon.backlight", &hw.light);
	hw.console_restore = xdrm_console_restore;
	hw.log = xr_log;
	/* Waking the card has only been tried on a simulated one. */
	TUNABLE_BOOL_FETCH("hw.xdrm_radeon.sleep", &sc->sleeps);
	if (sc->sleeps)
		hw.bios = sc->bios = read_bios(sc, &hw.bios_size);
	error = xr_create(&hw, &sc->dev, &why);
	if (error != 0) {
		device_printf(dev, "cannot take over the screen: %s\n",
		    why != NULL ? why : "error");
		goto fail;
	}
	snprintf(sc->dev->busid, sizeof(sc->dev->busid), "pci:%04x:%02x:%02x.%u",
	    pci_get_domain(dev), pci_get_bus(dev), pci_get_slot(dev),
	    pci_get_function(dev));
	xr_speeds(sc);
	/* Not for use yet: programs would find an engine that takes no
	 * commands. (Known before anyone can open the device.) */
	/* hw.xdrm_radeon.compute=1: programs' compute is let through. To try
	 * it among trusted programs only: see struct xr_cs_card. */
	TUNABLE_INT_FETCH("hw.xdrm_radeon.compute", &compute);
	xr_gem_let_compute(compute > 0);
	if (compute > 0)
		device_printf(dev, "compute is let through (hw.xdrm_radeon."
		    "compute): for trying, among trusted programs\n");
	TUNABLE_INT_FETCH("hw.xdrm_radeon.programs", &programs);
	if (programs > 0) {
		sx_xlock(&gt_lock);
		/* (Without the interrupt, who waits for a program's commands
		 * would keep a processor busy.) */
		card = card_for_mesa(sc);
		if (xr_gt_try(sc, false) != 0 || !sc->gt.irq_on ||
		    !xr_vram_for_buffers(sc, &first, &end) ||
		    xr_gem_attach(sc->dev, &sc->gt, first, end, 40,
		    &card) != 0)
			device_printf(dev, "the 3D engine is not offered to "
			    "programs\n");
		sx_xunlock(&gt_lock);
	}
	error = xdrm_device_register(sc->dev);
	if (error != 0) {
		xdrm_device_free(sc->dev);
		sc->dev = NULL;
		sx_xlock(&gt_lock);
		xr_gt_off(sc);
		sx_xunlock(&gt_lock);
		goto fail;
	}
	if (xdrm_brightness(sc->dev) >= 0)
		sc->light = backlight_register("radeon_backlight", dev);
	SYSCTL_ADD_PROC(device_get_sysctl_ctx(dev),
	    SYSCTL_CHILDREN(device_get_sysctl_tree(dev)), OID_AUTO, "gpu",
	    CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_MPSAFE, sc, 0, xr_sysctl_gpu, "I",
	    "The 3D engine: 0 off, 1 on and tested, 2 with a hang on purpose, "
	    "3 with buffers moved");
	SYSCTL_ADD_PROC(device_get_sysctl_ctx(dev),
	    SYSCTL_CHILDREN(device_get_sysctl_tree(dev)), OID_AUTO,
	    "gpu_status", CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_MPSAFE, sc, 0,
	    xr_sysctl_gpu_status, "A", "The 3D engine");
	SYSCTL_ADD_PROC(device_get_sysctl_ctx(dev),
	    SYSCTL_CHILDREN(device_get_sysctl_tree(dev)), OID_AUTO,
	    "gpu_clocks", CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_MPSAFE, sc, 0,
	    xr_sysctl_gpu_clocks, "A",
	    "How fast the card runs as it was left: engine clock, link");
	SYSCTL_ADD_PROC(device_get_sysctl_ctx(dev),
	    SYSCTL_CHILDREN(device_get_sysctl_tree(dev)), OID_AUTO,
	    "gpu_speed", CTLTYPE_STRING | CTLFLAG_RW | CTLFLAG_MPSAFE, sc, 0,
	    xr_sysctl_gpu_speed, "A",
	    "The engine's speeds in the firmware's table; write one's MHz");
	SYSCTL_ADD_PROC(device_get_sysctl_ctx(dev),
	    SYSCTL_CHILDREN(device_get_sysctl_tree(dev)), OID_AUTO,
	    "gpu_mem_regs", CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_MPSAFE, sc, 0,
	    xr_sysctl_gpu_mem_regs, "A",
	    "The memory clock's and the memory controller's registers, read");
	SYSCTL_ADD_PROC(device_get_sysctl_ctx(dev),
	    SYSCTL_CHILDREN(device_get_sysctl_tree(dev)), OID_AUTO,
	    "gpu_mem_program", CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_MPSAFE, sc, 0,
	    xr_sysctl_gpu_mem_program, "I",
	    "Write 1: the memory controller's program is loaded, if none runs");
	SYSCTL_ADD_PROC(device_get_sysctl_ctx(dev),
	    SYSCTL_CHILDREN(device_get_sysctl_tree(dev)), OID_AUTO,
	    "gpu_mem_speed", CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_MPSAFE, sc, 0,
	    xr_sysctl_gpu_mem_speed, "I",
	    "Write 1: the memory's clock is set to the table's for the "
	    "engine's speed");
	SYSCTL_ADD_PROC(device_get_sysctl_ctx(dev),
	    SYSCTL_CHILDREN(device_get_sysctl_tree(dev)), OID_AUTO,
	    "gpu_mem_said", CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_MPSAFE, sc, 0,
	    xr_sysctl_gpu_mem_said, "A",
	    "What loading the memory controller's program came to");
	SYSCTL_ADD_PROC(device_get_sysctl_ctx(dev),
	    SYSCTL_CHILDREN(device_get_sysctl_tree(dev)), OID_AUTO,
	    "display_again", CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_MPSAFE, sc, 0,
	    xr_sysctl_display_again, "I",
	    "Write 1: the display stops reading the memory and starts again");
	TUNABLE_INT_FETCH("hw.xdrm_radeon.gt", &gt);
	if (gt > 0 && !sc->gt.on) {
		sx_xlock(&gt_lock);
		(void)xr_gt_try(sc, false);	/* (the log says; the display
						 * doesn't need it) */
		sx_xunlock(&gt_lock);
	}
	return (0);
fail:
	xr_free(sc);
	return (error);
}

static int
xr_detach(device_t dev)
{
	struct xr_softc *sc = device_get_softc(dev);
	struct xdrm_device *dev_gone;

	if (sc->dev != NULL) {
		if (!xdrm_device_retire(sc->dev))
			return (EBUSY);
		if (sc->light != NULL)
			backlight_destroy(sc->light);
		sc->light = NULL;
		sx_xlock(&gt_lock);
		/* (No files are open: only what is shown may be placed.) */
		(void)xr_gem_suspend(sc->dev);
		xr_gt_off(sc);
		dev_gone = sc->dev;
		sc->dev = NULL;		/* no more of it */
		sx_xunlock(&gt_lock);
		xdrm_device_unregister(dev_gone);
		xdrm_device_free(dev_gone);	/* the console's again */
	}
	xr_free(sc);
	return (0);
}

/* The bus keeps the PCI configuration and puts it back. */
static int
xr_suspend(device_t dev)
{
	struct xr_softc *sc = device_get_softc(dev);
	int error;

	if (sc->dev == NULL)
		return (0);
	if (!sc->sleeps) {
		device_printf(dev, "sleep refused: bringing the screen back is "
		    "untried (hw.xdrm_radeon.sleep)\n");
		return (EOPNOTSUPP);
	}
	sx_xlock(&gt_lock);
	sc->gt_slept = sc->gt.on;
	if (xr_gem_suspend(sc->dev) != 0)
		device_printf(dev, "the 3D engine is lost, and pictures with "
		    "it\n");
	xr_gt_off(sc);
	error = xr_display_suspend(sc->dev);
	if (error != 0 && sc->gt_slept && xr_gt_on(sc) == 0)
		xr_gem_resume(sc->dev);
	sx_xunlock(&gt_lock);
	return (error);
}

static int
xr_resume(device_t dev)
{
	struct xr_softc *sc = device_get_softc(dev);

	/* (The log says why; the rest of the machine goes on.) */
	if (sc->dev == NULL)
		return (0);
	/* The firmware's speeds again, if the screen came back: with the faster
	 * ones the display is kept from reading meanwhile, as at the start. */
	if (xr_display_resume(sc->dev) == 0)
		xr_speeds(sc);
	sx_xlock(&gt_lock);
	if (sc->gt_slept && xr_gt_on(sc) == 0)
		xr_gem_resume(sc->dev);
	sc->gt_slept = false;
	sx_xunlock(&gt_lock);
	return (0);
}

static int
xr_light_get(device_t dev, struct backlight_props *props)
{
	struct xr_softc *sc = device_get_softc(dev);
	int percent = xdrm_brightness(sc->dev);

	if (percent < 0)
		return (ENXIO);
	props->brightness = (uint32_t)percent;
	props->nlevels = 0;
	return (0);
}

static int
xr_light_set(device_t dev, struct backlight_props *props)
{
	struct xr_softc *sc = device_get_softc(dev);

	return (xdrm_set_brightness(sc->dev, props->brightness));
}

static int
xr_light_info(device_t dev, struct backlight_info *info)
{

	(void)dev;
	info->type = BACKLIGHT_TYPE_PANEL;
	strlcpy(info->name, "Radeon panel", sizeof(info->name));
	return (0);
}

static device_method_t xr_methods[] = {
	DEVMETHOD(device_probe, xr_probe),
	DEVMETHOD(device_attach, xr_attach),
	DEVMETHOD(device_detach, xr_detach),
	DEVMETHOD(device_suspend, xr_suspend),
	DEVMETHOD(device_resume, xr_resume),
	DEVMETHOD(backlight_get_status, xr_light_get),
	DEVMETHOD(backlight_update_status, xr_light_set),
	DEVMETHOD(backlight_get_info, xr_light_info),
	DEVMETHOD_END
};

/* vgapci makes a "drmn" child for whichever driver claims it. */
static driver_t xr_pci_driver = {
	"drmn", xr_methods, sizeof(struct xr_softc),
};

DRIVER_MODULE(xdrm_radeon, vgapci, xr_pci_driver, NULL, NULL);
MODULE_DEPEND(xdrm_radeon, xdrm, 1, 1, 1);
MODULE_DEPEND(xdrm_radeon, backlight, 1, 1, 1);
MODULE_VERSION(xdrm_radeon, 1);
