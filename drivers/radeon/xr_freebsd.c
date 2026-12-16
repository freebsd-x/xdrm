/*
 * xdrm_radeon — FreeBSD module.
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The FreeBSD-X Project
 *
 * Attaches to the GPU under vgapci(4), where drm-kmod's radeonkms would;
 * refuses while that is loaded. Nothing on the card is written until a
 * client turns the display on.
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/bus.h>
#include <sys/conf.h>
#include <sys/kernel.h>
#include <sys/linker.h>
#include <sys/malloc.h>
#include <sys/module.h>
#include <sys/rman.h>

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
#include "xr_atom.h"
#include "xr_readout.h"

/* As much of video memory as the driver uses, and some. */
#define VRAM_MAPPED	(128ul << 20)

struct xr_softc {
	device_t self;
	struct resource *regs, *vram;	/* BAR 2, BAR 0 */
	int regs_rid, vram_rid;
	void *map;			/* of vram, write-combining */
	struct xdrm_device *dev;
	void *bios;			/* a copy of the video BIOS */
	bool sleeps;
	struct cdev *light;		/* /dev/backlight */
};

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
}

static int
xr_attach(device_t dev)
{
	struct xr_softc *sc = device_get_softc(dev);
	struct xr_hw hw;
	const char *why = NULL, *native;
	int error;

	if ((native = xdrm_native_driver()) != NULL) {
		device_printf(dev, "%s is loaded: not attaching\n", native);
		return (EBUSY);
	}
	sc->self = dev;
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
	error = xdrm_device_register(sc->dev);
	if (error != 0) {
		xdrm_device_free(sc->dev);
		sc->dev = NULL;
		goto fail;
	}
	if (xdrm_brightness(sc->dev) >= 0)
		sc->light = backlight_register("radeon_backlight", dev);
	return (0);
fail:
	xr_free(sc);
	return (error);
}

static int
xr_detach(device_t dev)
{
	struct xr_softc *sc = device_get_softc(dev);

	if (sc->dev != NULL) {
		if (!xdrm_device_retire(sc->dev))
			return (EBUSY);
		if (sc->light != NULL)
			backlight_destroy(sc->light);
		sc->light = NULL;
		xdrm_device_unregister(sc->dev);
		xdrm_device_free(sc->dev);	/* the console's again */
		sc->dev = NULL;
	}
	xr_free(sc);
	return (0);
}

/* The bus keeps the PCI configuration and puts it back. */
static int
xr_suspend(device_t dev)
{
	struct xr_softc *sc = device_get_softc(dev);

	if (sc->dev == NULL)
		return (0);
	if (!sc->sleeps) {
		device_printf(dev, "sleep refused: bringing the screen back is "
		    "untried (hw.xdrm_radeon.sleep)\n");
		return (EOPNOTSUPP);
	}
	return (xr_display_suspend(sc->dev));
}

static int
xr_resume(device_t dev)
{
	struct xr_softc *sc = device_get_softc(dev);

	/* (The log says why; the rest of the machine goes on.) */
	if (sc->dev != NULL)
		(void)xr_display_resume(sc->dev);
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
