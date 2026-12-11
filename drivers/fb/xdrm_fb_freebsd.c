/*
 * xdrm_fb — the framebuffer driver, FreeBSD module.
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The FreeBSD-X Project
 *
 * Finds the framebuffer the loader recorded (UEFI GOP, or VESA on BIOS
 * boots), maps it write-combining and offers it as an xdrm device. Refuses
 * to load while drm-kmod drives the GPU: the native driver may already have
 * moved the screen elsewhere and reused that memory. Which stack drives the
 * display is chosen at boot (loader.conf), not at run time.
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/kernel.h>
#include <sys/linker.h>
#include <sys/lock.h>
#include <sys/module.h>
#include <sys/mutex.h>
#include <sys/sx.h>
#include <sys/cons.h>

#include <dev/vt/vt.h>

#include <vm/vm.h>
#include <vm/pmap.h>

#include <machine/metadata.h>

#include "xdrm/xdrm.h"
#include "xdrm_fbdrv.h"

static struct xdrm_device *fb_dev;
static void *fb_map;
static uint64_t fb_map_size;

static const char *const native_drivers[] = {
	"drmn", "i915kms", "amdgpu", "radeonkms",
};

/* vt's device; vt.h does not declare it. */
extern struct vt_device *main_vd;

/*
 * The screen is the console's again: make vt(4) repaint all of it at its
 * next flush, as it does after a window switch. A window in graphics mode
 * (a session) is left alone by vt; a text console comes back.
 */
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

static int
find_scanout(struct xdrm_fb_scanout *so)
{
	struct efi_fb *efi;
	struct vbe_fb *vbe;

	memset(so, 0, sizeof(*so));
	efi = (struct efi_fb *)preload_search_info(preload_kmdp,
	    MODINFO_METADATA | MODINFOMD_EFI_FB);
	if (efi != NULL) {
		so->paddr = efi->fb_addr;
		so->size = efi->fb_size;
		so->width = efi->fb_width;
		so->height = efi->fb_height;
		so->bpp = 32;
		so->stride = efi->fb_stride * 4;	/* in pixels */
		so->rmask = efi->fb_mask_red;
		so->gmask = efi->fb_mask_green;
		so->bmask = efi->fb_mask_blue;
		return (0);
	}
	vbe = (struct vbe_fb *)preload_search_info(preload_kmdp,
	    MODINFO_METADATA | MODINFOMD_VBE_FB);
	if (vbe != NULL) {
		so->paddr = vbe->fb_addr;
		so->size = vbe->fb_size;
		so->width = vbe->fb_width;
		so->height = vbe->fb_height;
		so->bpp = vbe->fb_bpp;
		so->stride = vbe->fb_stride * (vbe->fb_bpp / 8);
		so->rmask = vbe->fb_mask_red;
		so->gmask = vbe->fb_mask_green;
		so->bmask = vbe->fb_mask_blue;
		return (0);
	}
	return (ENXIO);
}

static int
xdrm_fb_load(void)
{
	struct xdrm_fb_scanout so;
	unsigned i;
	int error;

	for (i = 0; i < nitems(native_drivers); i++) {
		bool loaded;

		MOD_SLOCK;
		loaded = module_lookupbyname(native_drivers[i]) != NULL;
		MOD_SUNLOCK;
		if (loaded) {
			printf("xdrm_fb: %s is loaded and owns the display; "
			    "not attaching\n", native_drivers[i]);
			return (EBUSY);
		}
	}
	error = find_scanout(&so);
	if (error != 0) {
		printf("xdrm_fb: no framebuffer from the loader\n");
		return (error);
	}
	fb_map_size = round_page(so.size);
	fb_map = pmap_mapdev_attr(so.paddr, fb_map_size,
	    VM_MEMATTR_WRITE_COMBINING);
	if (fb_map == NULL)
		return (ENOMEM);
	so.vaddr = fb_map;
	so.console_restore = console_restore;
	error = xdrm_fbdrv_create(&so, &fb_dev);
	if (error == 0)
		error = xdrm_device_register(fb_dev);
	if (error != 0) {
		if (fb_dev != NULL)
			xdrm_device_free(fb_dev);
		fb_dev = NULL;
		pmap_unmapdev(fb_map, fb_map_size);
		fb_map = NULL;
		return (error);
	}
	printf("xdrm_fb: %ux%u, %u bpp, stride %u, at 0x%jx\n", so.width,
	    so.height, so.bpp, so.stride, (uintmax_t)so.paddr);
	return (0);
}

static int
xdrm_fb_unload(void)
{
	if (fb_dev == NULL)
		return (0);
	if (!xdrm_device_retire(fb_dev))
		return (EBUSY);
	xdrm_device_unregister(fb_dev);
	xdrm_device_free(fb_dev);
	fb_dev = NULL;
	pmap_unmapdev(fb_map, fb_map_size);
	fb_map = NULL;
	return (0);
}

static int
xdrm_fb_modevent(module_t mod, int type, void *data)
{
	switch (type) {
	case MOD_LOAD:
		return (xdrm_fb_load());
	case MOD_UNLOAD:
		return (xdrm_fb_unload());
	default:
		return (EOPNOTSUPP);
	}
}

static moduledata_t xdrm_fb_mod = { "xdrm_fb", xdrm_fb_modevent, NULL };
DECLARE_MODULE(xdrm_fb, xdrm_fb_mod, SI_SUB_DRIVERS, SI_ORDER_ANY);
MODULE_DEPEND(xdrm_fb, xdrm, 1, 1, 1);
MODULE_VERSION(xdrm_fb, 1);
