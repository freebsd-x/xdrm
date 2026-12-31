/*
 * xdrm_intel — the display driver.
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The FreeBSD-X Project
 */
#ifndef XI_DRV_H
#define XI_DRV_H

#include "xdrm/xdrm.h"
#include "xi_vbt.h"

#ifdef __cplusplus
extern "C" {
#endif

/* The machine. */
struct xi_hw {
	void *arg;
	uint32_t (*rd)(void *arg, uint32_t reg);
	void (*wr)(void *arg, uint32_t reg, uint32_t val);
	void (*wr64)(void *arg, uint32_t reg, uint64_t val);
	void (*delay_us)(void *arg, unsigned us);	/* may sleep */
	/* The render engine's interrupts so far; sleep until there are more
	 * than seen, at most so long. Optional: both or none. */
	unsigned (*irqs)(void *arg);
	void (*irq_wait)(void *arg, unsigned seen, unsigned us);
	uint64_t ggtt_size;		/* address space of the GGTT, bytes */
	/* The firmware's framebuffer, to blank it. Optional. */
	void *fw_fb;
	size_t fw_fb_size;
	/* The screen is the console's again: repaint it. Optional. */
	void (*console_restore)(void *arg);
	bool hw_cursor;
	void (*log)(void *arg, const char *line);	/* optional */
	bool stay_awake;		/* the GPU: no power saving */
	bool keep_clock;		/* the GPU's: as it is */
	/* The GPU wakes up (true) or goes to sleep. Optional; any context,
	 * its power locks held: must not sleep. */
	void (*gpu_awake)(void *arg, bool awake);
	bool pch_pwm;			/* its south display has XI_PWM_* */
	bool panel_off;			/* dark: the panel's power off too */
	bool psr;			/* panel self refresh, if it can */
	/* Deep sleeps when idle, with the DMC's program (the file, whole):
	 * 0 none, 5 up to DC5, 6 up to DC6. */
	unsigned dc;
	const void *dmc;
	size_t dmc_len;
	const struct xi_vbt *ports;	/* the machine's, or NULL */
};

/* Panel self refresh as it is now, in words. */
void xi_psr_status(struct xdrm_device *dev, char *buf, size_t len);
/* ...and the deep sleeps. */
void xi_dc_status(struct xdrm_device *dev, char *buf, size_t len);
/* The sockets for monitors and what is plugged in, looked at now: a
 * line for each. */
void xi_ports_status(struct xdrm_device *dev, char *buf, size_t len);
/* The HDMI sound settings of a lit monitor, as the display has them now (a test's look). */
void xi_sound_status(struct xdrm_device *dev, char *buf, size_t len);
/* No deep sleep while the GPU is awake, nor for a little after. Does
 * not sleep: for xi_hw.gpu_awake. */
void xi_dc_gpu(struct xdrm_device *dev, bool awake);
/*
 * The text console in a picture of the driver's, the size of the panel,
 * instead of the firmware's. Make it (black; 0 or an errno), let vt draw
 * into it, then use it: from then on the screen goes back to it whenever no
 * program has the display. Before the device goes: not used, vt let go of
 * it, freed. If vt will not let go it is kept, mapped, for good.
 */
struct xi_console {
	void *vaddr;			/* XRGB8888 */
	uint32_t width, height, stride;
};
int xi_console_make(struct xdrm_device *dev, struct xi_console *c);
void xi_console_use(struct xdrm_device *dev, bool on);
void xi_console_free(struct xdrm_device *dev, bool keep);
/*
 * The kernel has crashed with a program's picture on the screen: the
 * console's there, by writing registers alone. Takes no lock and waits for
 * nothing. A dark panel is left dark.
 */
void xi_console_crash(struct xdrm_device *dev);
/*
 * Suspend (the display about to lose its power) and resume (it had none):
 * 0, or EIO if it did not come back (the log says why). For now the display
 * core only: power well 1, its clock, its buffer (docs/suspend.md).
 */
int xi_display_suspend(struct xdrm_device *dev);
int xi_display_resume(struct xdrm_device *dev);

/*
 * Build the device around the screen the firmware lit; the picture
 * does not change until a client turns the display on (the panel is asked
 * what it is). On ENODEV, *why says
 * what stood in the way.
 */
int xi_create(const struct xi_hw *hw, struct xdrm_device **out,
    const char **why);

/*
 * The panel's brightness, 0 to 100: at 0 it can still be read. Off is the
 * display's business. -1 / ENXIO if it is not ours to change.
 */
int xi_brightness(struct xdrm_device *dev);
int xi_set_brightness(struct xdrm_device *dev, unsigned percent);
/* How many times the display was seen to run out of data (an underrun). */
unsigned xi_underruns(struct xdrm_device *dev);

#ifdef __cplusplus
}
#endif

#endif
