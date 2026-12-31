/*
 * xdrm_intel — FreeBSD module.
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The FreeBSD-X Project
 *
 * Attaches to the GPU under vgapci(4), where drm-kmod's i915kms would;
 * whichever is loaded first has it, so boot without i915kms.
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/bus.h>
#include <sys/firmware.h>
#include <sys/kernel.h>
#include <sys/lock.h>
#include <sys/module.h>
#include <sys/mutex.h>
#include <sys/rman.h>
#include <sys/sx.h>
#include <sys/sysctl.h>
#include <sys/cons.h>

#include <vm/vm.h>
#include <vm/pmap.h>

#include <machine/bus.h>
#include <machine/resource.h>

#include <dev/backlight/backlight.h>
#include <dev/pci/pcireg.h>
#include <dev/pci/pcivar.h>
#include <dev/vt/vt.h>

#include "backlight_if.h"

#include "xi_drv.h"
#include "xi_gem.h"
#include "xi_gt_regs.h"
#include "xi_regs.h"
#include "xi_vbt.h"

#define GEN9_GGC	0x50	/* PCI config: graphics control */

struct xi_softc {
	device_t self;
	struct resource *bar;
	int rid;
	struct xdrm_device *dev;
	struct xi_gt *gt;		/* or NULL; dev's */
	struct cdev *light;		/* /dev/backlight */
	struct xdrm_fbcon *con;		/* the console on our picture */
	/* The render engine's interrupt. */
	struct resource *irq;
	void *intr;
	struct mtx irq_lock;
	volatile u_int irqs;
	struct sysctl_ctx_list sysctls;
	unsigned strays;		/* in a row; the handler's */
	const struct firmware *dmc;	/* the DMC's program, or NULL */
	struct xi_vbt ports;		/* the sockets for monitors */
};

static uint32_t
xi_rd(void *arg, uint32_t reg)
{
	struct xi_softc *sc = arg;

	return (bus_read_4(sc->bar, reg));
}

static void
xi_wr(void *arg, uint32_t reg, uint32_t val)
{
	struct xi_softc *sc = arg;

	bus_write_4(sc->bar, reg, val);
}

static void
xi_wr64(void *arg, uint32_t reg, uint64_t val)
{
	struct xi_softc *sc = arg;

	bus_write_8(sc->bar, reg, val);
}

static void
xi_delay(void *arg, unsigned us)
{

	(void)arg;
	pause_sbt("xiwait", us * SBT_1US, 0, 0);
}

static void
xi_gpu_awake(void *arg, bool awake)
{
	struct xi_softc *sc = arg;

	xi_dc_gpu(sc->dev, awake);
}

static unsigned
xi_irqs(void *arg)
{
	struct xi_softc *sc = arg;

	return (atomic_load_acq_int(&sc->irqs));
}

static void
xi_irq_wait(void *arg, unsigned seen, unsigned us)
{
	struct xi_softc *sc = arg;

	mtx_lock(&sc->irq_lock);
	if (sc->irqs == seen)
		(void)msleep_sbt(__DEVOLATILE(void *, &sc->irqs),
		    &sc->irq_lock, 0, "xigpu", us * SBT_1US, 0, 0);
	mtx_unlock(&sc->irq_lock);
}

#define STRAYS_MAX	1000

static void
xi_intr(void *arg)
{
	struct xi_softc *sc = arg;
	const struct xi_hw hw = { .arg = sc, .rd = xi_rd, .wr = xi_wr };

	if (!xi_gt_irq(&hw)) {
		if (++sc->strays == STRAYS_MAX)
			device_printf(sc->self, "interrupts for nothing\n");
		if (sc->strays >= STRAYS_MAX)
			xi_wr(sc, XI_IRQ_MASTER, 0);
		return;
	}
	sc->strays = 0;
	mtx_lock(&sc->irq_lock);
	atomic_add_rel_int(&sc->irqs, 1);
	wakeup(__DEVOLATILE(void *, &sc->irqs));
	mtx_unlock(&sc->irq_lock);
}

static void
xi_irq_free(struct xi_softc *sc)
{

	if (sc->irq == NULL)
		return;
	if (sc->intr != NULL)
		bus_teardown_intr(sc->self, sc->irq, sc->intr);
	sc->intr = NULL;
	bus_release_resource(sc->self, SYS_RES_IRQ, 1, sc->irq);
	sc->irq = NULL;
	pci_release_msi(sc->self);
	mtx_destroy(&sc->irq_lock);
}

/* A message-signalled one: a line may be shared. Without, we poll. */
static bool
xi_irq_alloc(struct xi_softc *sc)
{
	int count = 1, rid = 1, on = 1;

	TUNABLE_INT_FETCH("hw.xdrm_intel.irq", &on);
	if (on == 0 || pci_alloc_msi(sc->self, &count) != 0)
		return (false);
	sc->irq = bus_alloc_resource_any(sc->self, SYS_RES_IRQ, &rid,
	    RF_ACTIVE);
	if (sc->irq == NULL) {
		pci_release_msi(sc->self);
		return (false);
	}
	mtx_init(&sc->irq_lock, "xigpu", NULL, MTX_DEF);
	if (bus_setup_intr(sc->self, sc->irq, INTR_TYPE_MISC | INTR_MPSAFE,
	    NULL, xi_intr, sc, &sc->intr) != 0) {
		sc->intr = NULL;
		xi_irq_free(sc);
		return (false);
	}
	return (true);
}

static void
xi_log(void *arg, const char *line)
{
	struct xi_softc *sc = arg;

	device_printf(sc->self, "%s\n", line);
}

static int
xi_probe(device_t dev)
{

	if (pci_get_vendor(dev) != 0x8086 || pci_get_class(dev) != PCIC_DISPLAY)
		return (ENXIO);
	/* Gen9 with a separate south display: Sky Lake to Comet Lake. */
	switch (pci_get_device(dev) >> 8) {
	case 0x19: case 0x59: case 0x3e: case 0x87: case 0x9b:
		break;
	default:
		return (ENXIO);
	}
	device_set_desc(dev, "Intel Gen9 display (xdrm)");
	return (BUS_PROBE_DEFAULT);
}

#define GT_GGTT		0x30000000u	/* above the display's buffers */
#define GT_GGTT_END	0x31000000u

/*
 * The render engine, for now only on request: hw.xdrm_intel.gt=1 sets it up
 * and tries it, 2 hangs it on purpose too; if it works, programs may use it.
 * The display does not need it.
 */
static void
xi_gt_start(struct xi_softc *sc, const struct xi_hw *machine)
{
	struct xi_hw hw = *machine;
	struct xi_gt *g;
	const char *why;
	int gt = 0, error;

	TUNABLE_INT_FETCH("hw.xdrm_intel.gt", &gt);
	/* Its workarounds are Kaby Lake's. */
	if (gt == 0 || pci_get_device(sc->self) >> 8 != 0x59 ||
	    hw.ggtt_size < GT_GGTT_END)
		return;
	TUNABLE_BOOL_FETCH("hw.xdrm_intel.stay_awake", &hw.stay_awake);
	TUNABLE_BOOL_FETCH("hw.xdrm_intel.keep_clock", &hw.keep_clock);
	hw.gpu_awake = xi_gpu_awake;
	if (xi_irq_alloc(sc)) {
		hw.irqs = xi_irqs;
		hw.irq_wait = xi_irq_wait;
	} else
		device_printf(sc->self, "no interrupt: polling\n");
	error = xi_gt_create(&hw, GT_GGTT, GT_GGTT_END, &g, &why);
	if (error != 0) {
		device_printf(sc->self, "no 3D: %s (%d)\n",
		    why != NULL ? why : "error", error);
		xi_irq_free(sc);
		return;
	}
	/* Half of memory, for all buffers there are. */
	sc->dev->gem_limit = ptoa((uint64_t)physmem) / 2;
	if (xi_gt_selftest(g, gt > 1) != 0 || xi_gem_attach(sc->dev, g,
	    pci_get_device(sc->self), pci_get_revid(sc->self)) != 0) {
		xi_gt_destroy(g);
		xi_irq_free(sc);
		return;
	}
	sc->gt = g;
}

/* How long the GPU has slept since it was turned on, ms (goes round after
 * an hour and a half). */
static int
xi_sysctl_slept(SYSCTL_HANDLER_ARGS)
{
	struct xi_softc *sc = arg1;
	u_int ms = (u_int)((uint64_t)xi_rd(sc, XI_RC6_TIME) * 1280 / 1000000);

	return (sysctl_handle_int(oidp, &ms, 0, req));
}

static int
xi_sysctl_status(SYSCTL_HANDLER_ARGS)
{
	struct xi_softc *sc = arg1;
	char line[320];

	xi_gt_status(sc->gt, line, sizeof(line));
	return (sysctl_handle_string(oidp, line, sizeof(line), req));
}

static int
xi_sysctl_underruns(SYSCTL_HANDLER_ARGS)
{
	struct xi_softc *sc = arg1;
	u_int n = xi_underruns(sc->dev);

	return (sysctl_handle_int(oidp, &n, 0, req));
}

static int
xi_sysctl_dc(SYSCTL_HANDLER_ARGS)
{
	struct xi_softc *sc = arg1;
	char buf[128];

	xi_dc_status(sc->dev, buf, sizeof(buf));
	return (sysctl_handle_string(oidp, buf, sizeof(buf), req));
}

/*
 * The DMC's program, from gpu-firmware-intel-kmod; firmware(9) loads the
 * module if it can. Sky Lake has its own, the rest of gen9 Kaby Lake's.
 */
static void
xi_dmc_get(struct xi_softc *sc, struct xi_hw *hw)
{
	const char *name = pci_get_device(sc->self) >> 8 == 0x19 ?
	    "i915_skl_dmc_ver1_27_bin" : "i915_kbl_dmc_ver1_04_bin";
	int dc = 0;

	/*
	 * None unless hw.xdrm_intel.dc asks for it (5 or 6). Deep sleep turns
	 * power well 2 off, and with it the HDMI sound chip loses the setup the
	 * firmware gave it at the start, which the sound driver (hdaa) never
	 * makes again: a TV plugged in later stays silent (2026-12-31).
	 */
	TUNABLE_INT_FETCH("hw.xdrm_intel.dc", &dc);
	if (dc <= 0)
		return;
	hw->dc = dc >= 6 ? 6 : 5;
	sc->dmc = firmware_get(name);
	if (sc->dmc == NULL) {
		device_printf(sc->self, "no %s: no deep sleep\n", name);
		return;
	}
	hw->dmc = sc->dmc->data;
	hw->dmc_len = sc->dmc->datasize;
}

/*
 * The sockets for monitors, from the firmware's table in memory. Without one
 * there are none. hw.xdrm_intel.ports=0: not looked for.
 */
static void
xi_ports_get(struct xi_softc *sc, struct xi_hw *hw)
{
	uint32_t at = pci_read_config(sc->self, XI_OPREGION_PCI, 4);
	const char *why = "the firmware left no table";
	uint64_t addr = 0;
	size_t off = 0, size = 0;
	void *region, *vbt = NULL;
	int on = 1;

	TUNABLE_INT_FETCH("hw.xdrm_intel.ports", &on);
	if (on == 0)
		return;
	if (at != 0 && at != 0xffffffff) {
		region = pmap_mapbios(at, XI_OPREGION_SIZE);
		why = xi_opregion_vbt(region, at, &off, &addr, &size);
		if (why == NULL && addr == 0)
			why = xi_vbt_parse((const char *)region + off, size,
			    &sc->ports);
		else if (why == NULL) {
			vbt = pmap_mapbios(addr, size);
			why = xi_vbt_parse(vbt, size, &sc->ports);
			pmap_unmapbios(vbt, size);
		}
		pmap_unmapbios(region, XI_OPREGION_SIZE);
	}
	if (why != NULL)
		device_printf(sc->self, "no sockets for monitors: %s\n", why);
	else
		hw->ports = &sc->ports;
}

static int
xi_sysctl_ports(SYSCTL_HANDLER_ARGS)
{
	struct xi_softc *sc = arg1;
	char buf[512];

	xi_ports_status(sc->dev, buf, sizeof(buf));
	return (sysctl_handle_string(oidp, buf, sizeof(buf), req));
}

static int
xi_sysctl_sound(SYSCTL_HANDLER_ARGS)
{
	struct xi_softc *sc = arg1;
	char buf[512];

	xi_sound_status(sc->dev, buf, sizeof(buf));
	return (sysctl_handle_string(oidp, buf, sizeof(buf), req));
}

static void
xi_dmc_put(struct xi_softc *sc)
{

	if (sc->dmc != NULL)
		firmware_put(sc->dmc, FIRMWARE_UNLOAD);
	sc->dmc = NULL;
}

static int
xi_sysctl_psr(SYSCTL_HANDLER_ARGS)
{
	struct xi_softc *sc = arg1;
	char buf[96];

	xi_psr_status(sc->dev, buf, sizeof(buf));
	return (sysctl_handle_string(oidp, buf, sizeof(buf), req));
}

static void
xi_crash(void *arg)
{
	struct xi_softc *sc = arg;

	xi_console_crash(sc->dev);
}

/*
 * The text console on a picture of ours (unless hw.xdrm.fbcon=0): vt first, so that
 * there is something to see when the screen changes to it.
 */
static void
xi_console_start(struct xi_softc *sc)
{
	struct xdrm_fbcon_picture pic;
	struct xi_console c;

	if (!xdrm_fbcon_wanted())
		return;
	if (xi_console_make(sc->dev, &c) != 0) {
		device_printf(sc->self, "no memory for the console's picture\n");
		return;
	}
	memset(&pic, 0, sizeof(pic));
	pic.vaddr = c.vaddr;
	pic.width = c.width;
	pic.height = c.height;
	pic.stride = c.stride;
	pic.bpp = 32;
	pic.rmask = 0xff0000;
	pic.gmask = 0xff00;
	pic.bmask = 0xff;
	pic.crash = xi_crash;
	pic.arg = sc;
	sc->con = xdrm_fbcon_attach(&pic);
	if (sc->con == NULL) {
		xi_console_free(sc->dev, false);
		return;
	}
	xi_console_use(sc->dev, true);
}

static void
xi_console_stop(struct xi_softc *sc)
{

	if (sc->con == NULL)
		return;
	xi_console_free(sc->dev, !xdrm_fbcon_detach(sc->con));
	sc->con = NULL;
}

static int
xi_attach(device_t dev)
{
	struct xi_softc *sc = device_get_softc(dev);
	struct xi_hw hw;
	const char *why = NULL, *native;
	unsigned ggms;
	int dmar = 0, skip = 0, error;

	/*
	 * A start without this driver, on the firmware's text console: at the
	 * start-up menu, Esc, then "set xdrm_intel.skip=1" and "boot".
	 */
	TUNABLE_INT_FETCH("xdrm_intel.skip", &skip);
	if (skip != 0) {
		device_printf(dev, "skipped, as asked at the start-up menu\n");
		return (ENXIO);
	}
	if ((native = xdrm_native_driver()) != NULL) {
		device_printf(dev, "%s is loaded: not attaching\n", native);
		return (EBUSY);
	}
	/* The GGTT is given physical addresses. */
	TUNABLE_INT_FETCH("hw.dmar.enable", &dmar);
	if (dmar != 0) {
		device_printf(dev, "does not work with hw.dmar.enable yet\n");
		return (ENXIO);
	}
	sc->self = dev;
	sc->rid = PCIR_BAR(0);
	sc->bar = bus_alloc_resource_any(dev, SYS_RES_MEMORY, &sc->rid,
	    RF_ACTIVE | RF_SHAREABLE);
	if (sc->bar == NULL)
		return (ENXIO);
	if (rman_get_size(sc->bar) < 16 * 1024 * 1024) {
		error = ENXIO;
		goto fail;
	}
	(void)pci_enable_busmaster(dev);
	ggms = (pci_read_config(dev, GEN9_GGC, 2) >> 6) & 3;

	memset(&hw, 0, sizeof(hw));
	hw.arg = sc;
	hw.rd = xi_rd;
	hw.wr = xi_wr;
	hw.wr64 = xi_wr64;
	hw.delay_us = xi_delay;
	/* 2^ggms MB of 8-byte entries, one per 4 KB page. */
	hw.ggtt_size = ggms == 0 ? 0 : (uint64_t)(1u << ggms) << 29;
	hw.console_restore = xdrm_console_restore;
	hw.log = xi_log;
	hw.hw_cursor = true;
	TUNABLE_BOOL_FETCH("hw.xdrm_intel.hw_cursor", &hw.hw_cursor);
	/*
	 * Sunrise Point's PWM, found with Sky Lake and Kaby Lake. (Later ones
	 * can come with Cannon Point: those are left alone.)
	 */
	hw.pch_pwm = pci_get_device(dev) >> 8 == 0x19 ||
	    pci_get_device(dev) >> 8 == 0x59;
	TUNABLE_BOOL_FETCH("hw.xdrm_intel.backlight", &hw.pch_pwm);
	/* Not yet tried on enough machines to be the default. */
	TUNABLE_BOOL_FETCH("hw.xdrm_intel.panel_off", &hw.panel_off);
	/* Panel self refresh: on unless hw.xdrm_intel.psr=0. */
	hw.psr = true;
	TUNABLE_BOOL_FETCH("hw.xdrm_intel.psr", &hw.psr);
	xi_dmc_get(sc, &hw);
	xi_ports_get(sc, &hw);
	error = xi_create(&hw, &sc->dev, &why);
	if (error != 0) {
		device_printf(dev, "cannot take over the screen: %s\n",
		    why != NULL ? why : "error");
		goto fail;
	}
	snprintf(sc->dev->busid, sizeof(sc->dev->busid), "pci:%04x:%02x:%02x.%u",
	    pci_get_domain(dev), pci_get_bus(dev), pci_get_slot(dev),
	    pci_get_function(dev));
	xi_gt_start(sc, &hw);
	error = xdrm_device_register(sc->dev);
	if (error != 0) {
		xdrm_device_free(sc->dev);
		sc->dev = NULL;
		sc->gt = NULL;
		xi_irq_free(sc);
		goto fail;
	}
	sysctl_ctx_init(&sc->sysctls);
	SYSCTL_ADD_PROC(&sc->sysctls,
	    SYSCTL_CHILDREN(device_get_sysctl_tree(dev)), OID_AUTO,
	    "gpu_slept_ms", CTLTYPE_UINT | CTLFLAG_RD | CTLFLAG_MPSAFE, sc,
	    0, xi_sysctl_slept, "IU", "how long the GPU has slept");
	SYSCTL_ADD_PROC(&sc->sysctls,
	    SYSCTL_CHILDREN(device_get_sysctl_tree(dev)), OID_AUTO,
	    "underruns", CTLTYPE_UINT | CTLFLAG_RD | CTLFLAG_MPSAFE, sc,
	    0, xi_sysctl_underruns, "IU",
	    "times the display was seen to run out of data");
	SYSCTL_ADD_PROC(&sc->sysctls,
	    SYSCTL_CHILDREN(device_get_sysctl_tree(dev)), OID_AUTO,
	    "psr", CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_MPSAFE, sc, 0,
	    xi_sysctl_psr, "A", "panel self refresh");
	SYSCTL_ADD_PROC(&sc->sysctls,
	    SYSCTL_CHILDREN(device_get_sysctl_tree(dev)), OID_AUTO,
	    "dc", CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_MPSAFE, sc, 0,
	    xi_sysctl_dc, "A", "the display's deep sleeps");
	SYSCTL_ADD_PROC(&sc->sysctls,
	    SYSCTL_CHILDREN(device_get_sysctl_tree(dev)), OID_AUTO,
	    "ports", CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_MPSAFE, sc, 0,
	    xi_sysctl_ports, "A", "the sockets for monitors and what is in them");
	SYSCTL_ADD_PROC(&sc->sysctls,
	    SYSCTL_CHILDREN(device_get_sysctl_tree(dev)), OID_AUTO,
	    "sound", CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_MPSAFE, sc, 0,
	    xi_sysctl_sound, "A", "a lit monitor's HDMI sound settings");
	/* Batches run in the order they are asked for, whoever asks. */
	if (sc->gt != NULL)
		SYSCTL_ADD_INT(&sc->sysctls,
		    SYSCTL_CHILDREN(device_get_sysctl_tree(dev)), OID_AUTO,
		    "in_order", CTLFLAG_RD, SYSCTL_NULL_INT_PTR, 1,
		    "the GPU's work is done in the order it was asked for");
	if (sc->gt != NULL)
		SYSCTL_ADD_PROC(&sc->sysctls,
		    SYSCTL_CHILDREN(device_get_sysctl_tree(dev)), OID_AUTO,
		    "gpu_status", CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_MPSAFE,
		    sc, 0, xi_sysctl_status, "A", "what the GPU is up to");
	if (xdrm_brightness(sc->dev) >= 0)
		sc->light = backlight_register("intel_backlight", dev);
	xi_console_start(sc);
	return (0);
fail:
	xi_dmc_put(sc);
	bus_release_resource(dev, SYS_RES_MEMORY, sc->rid, sc->bar);
	sc->bar = NULL;
	return (error);
}

static int
xi_detach(device_t dev)
{
	struct xi_softc *sc = device_get_softc(dev);

	if (sc->dev != NULL) {
		if (!xdrm_device_retire(sc->dev))
			return (EBUSY);
		xi_console_stop(sc);
		(void)sysctl_ctx_free(&sc->sysctls);
		if (sc->light != NULL)
			backlight_destroy(sc->light);
		sc->light = NULL;
		xdrm_device_unregister(sc->dev);
		xdrm_device_free(sc->dev);
		sc->dev = NULL;
		sc->gt = NULL;
		xi_irq_free(sc);
	}
	xi_dmc_put(sc);
	if (sc->bar != NULL)
		bus_release_resource(dev, SYS_RES_MEMORY, sc->rid, sc->bar);
	sc->bar = NULL;
	return (0);
}

/*
 * The machine goes to sleep (S3): the GPU's work first, then the display.
 * Refused if the display could not be brought back (the log says why). The
 * PCI bus keeps and restores our config space, MSI included.
 */
static int
xi_suspend(device_t dev)
{
	struct xi_softc *sc = device_get_softc(dev);
	int error;

	if (sc->dev == NULL)
		return (0);
	if (sc->gt != NULL)
		xi_gem_suspend(sc->dev);
	error = xi_display_suspend(sc->dev);
	if (error != 0 && sc->gt != NULL)
		(void)xi_gem_resume(sc->dev);
	return (error);
}

static int
xi_resume(device_t dev)
{
	struct xi_softc *sc = device_get_softc(dev);
	int error;

	if (sc->dev == NULL)
		return (0);
	error = xi_display_resume(sc->dev);
	if (error != 0)
		device_printf(dev, "the screen did not come back (%d)\n",
		    error);
	if (sc->gt != NULL && xi_gem_resume(sc->dev) != 0)
		device_printf(dev, "the GPU did not come back: no 3D\n");
	return (0);
}

static int
xi_light_get(device_t dev, struct backlight_props *props)
{
	struct xi_softc *sc = device_get_softc(dev);
	int percent = xdrm_brightness(sc->dev);

	if (percent < 0)
		return (ENXIO);
	props->brightness = (uint32_t)percent;
	props->nlevels = 0;
	return (0);
}

static int
xi_light_set(device_t dev, struct backlight_props *props)
{
	struct xi_softc *sc = device_get_softc(dev);

	return (xdrm_set_brightness(sc->dev, props->brightness));
}

static int
xi_light_info(device_t dev, struct backlight_info *info)
{

	(void)dev;
	info->type = BACKLIGHT_TYPE_PANEL;
	strlcpy(info->name, "Intel panel", sizeof(info->name));
	return (0);
}

static device_method_t xi_methods[] = {
	DEVMETHOD(device_probe, xi_probe),
	DEVMETHOD(device_attach, xi_attach),
	DEVMETHOD(device_detach, xi_detach),
	DEVMETHOD(device_suspend, xi_suspend),
	DEVMETHOD(device_resume, xi_resume),
	DEVMETHOD(backlight_get_status, xi_light_get),
	DEVMETHOD(backlight_update_status, xi_light_set),
	DEVMETHOD(backlight_get_info, xi_light_info),
	DEVMETHOD_END
};

/* vgapci makes a "drmn" child for whichever driver claims it. */
static driver_t xi_pci_driver = {
	"drmn", xi_methods, sizeof(struct xi_softc),
};

DRIVER_MODULE(xdrm_intel, vgapci, xi_pci_driver, NULL, NULL);
MODULE_DEPEND(xdrm_intel, xdrm, 1, 1, 1);
MODULE_DEPEND(xdrm_intel, backlight, 1, 1, 1);
MODULE_VERSION(xdrm_intel, 1);
