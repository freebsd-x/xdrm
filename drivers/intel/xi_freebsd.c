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
#include <sys/kernel.h>
#include <sys/lock.h>
#include <sys/module.h>
#include <sys/mutex.h>
#include <sys/rman.h>
#include <sys/sx.h>
#include <sys/cons.h>

#include <machine/bus.h>
#include <machine/resource.h>

#include <dev/backlight/backlight.h>
#include <dev/pci/pcireg.h>
#include <dev/pci/pcivar.h>
#include <dev/vt/vt.h>

#include "backlight_if.h"

#include "xi_drv.h"
#include "xi_gem.h"
#include "xi_regs.h"

#define GEN9_GGC	0x50	/* PCI config: graphics control */

struct xi_softc {
	device_t self;
	struct resource *bar;
	int rid;
	struct xdrm_device *dev;
	struct cdev *light;		/* /dev/backlight */
};

static const char *const native_drivers[] = {
	"i915kms", "amdgpu", "radeonkms",
};

/* vt's device; vt.h does not declare it. */
extern struct vt_device *main_vd;

/* As in xdrm_fb: the next flush repaints the whole console. */
static void
console_restore(void *arg)
{
	struct vt_device *vd = main_vd;

	(void)arg;
	if (!vty_enabled(VTY_VT) || vd == NULL || vd->vd_curwindow == NULL)
		return;
	VT_LOCK(vd);
	vd->vd_flags |= VDF_INVALID;
	VT_UNLOCK(vd);
	vt_resume_flush_timer(vd->vd_curwindow, 0);
}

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
xi_gt_start(struct xi_softc *sc, const struct xi_hw *hw)
{
	struct xi_gt *g;
	const char *why;
	int gt = 0, error;

	TUNABLE_INT_FETCH("hw.xdrm_intel.gt", &gt);
	/* Its workarounds are Kaby Lake's. */
	if (gt == 0 || pci_get_device(sc->self) >> 8 != 0x59 ||
	    hw->ggtt_size < GT_GGTT_END)
		return;
	error = xi_gt_create(hw, GT_GGTT, GT_GGTT_END, &g, &why);
	if (error != 0) {
		device_printf(sc->self, "no 3D: %s (%d)\n",
		    why != NULL ? why : "error", error);
		return;
	}
	/* Half of memory, for all buffers there are. */
	sc->dev->gem_limit = ptoa((uint64_t)physmem) / 2;
	if (xi_gt_selftest(g, gt > 1) != 0 || xi_gem_attach(sc->dev, g,
	    pci_get_device(sc->self), pci_get_revid(sc->self)) != 0)
		xi_gt_destroy(g);
}

static int
xi_attach(device_t dev)
{
	struct xi_softc *sc = device_get_softc(dev);
	struct xi_hw hw;
	const char *why = NULL;
	unsigned i, ggms;
	int dmar = 0, error;

	for (i = 0; i < nitems(native_drivers); i++) {
		bool loaded;

		MOD_SLOCK;
		loaded = module_lookupbyname(native_drivers[i]) != NULL;
		MOD_SUNLOCK;
		if (loaded) {
			device_printf(dev, "%s is loaded: not attaching\n",
			    native_drivers[i]);
			return (EBUSY);
		}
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
	hw.console_restore = console_restore;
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
		goto fail;
	}
	if (xi_brightness(sc->dev) >= 0)
		sc->light = backlight_register("intel_backlight", dev);
	return (0);
fail:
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
		if (sc->light != NULL)
			backlight_destroy(sc->light);
		sc->light = NULL;
		xdrm_device_unregister(sc->dev);
		xdrm_device_free(sc->dev);
		sc->dev = NULL;
	}
	if (sc->bar != NULL)
		bus_release_resource(dev, SYS_RES_MEMORY, sc->rid, sc->bar);
	sc->bar = NULL;
	return (0);
}

static int
xi_suspend(device_t dev)
{

	(void)dev;
	return (EOPNOTSUPP);	/* nothing could set the mode again */
}

static int
xi_light_get(device_t dev, struct backlight_props *props)
{
	struct xi_softc *sc = device_get_softc(dev);
	int percent = xi_brightness(sc->dev);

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

	return (xi_set_brightness(sc->dev, props->brightness));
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
