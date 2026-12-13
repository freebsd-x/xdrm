/*
 * xdrm — FreeBSD: the console and the drivers that may own the display
 * instead of xdrm's. Every display driver needs both.
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The FreeBSD-X Project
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

#include "xdrm/xdrm.h"

/* drm-kmod's: one of them loaded owns the display (or will). */
static const char *const native_drivers[] = {
	"drmn", "i915kms", "amdgpu", "radeonkms",
};

/* vt's device; vt.h does not declare it. */
extern struct vt_device *main_vd;

/*
 * The screen is the console's again: vt(4) repaints all of it at its next
 * flush, as after a window switch. A window in graphics mode (a session)
 * is left alone by vt; a text console comes back.
 */
void
xdrm_console_restore(void *arg)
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

const char *
xdrm_native_driver(void)
{
	unsigned i;
	bool loaded;

	for (i = 0; i < nitems(native_drivers); i++) {
		MOD_SLOCK;
		loaded = module_lookupbyname(native_drivers[i]) != NULL;
		MOD_SUNLOCK;
		if (loaded)
			return (native_drivers[i]);
	}
	return (NULL);
}
