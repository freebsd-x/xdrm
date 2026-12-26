/*
 * xdrm_radeon — the display driver.
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The FreeBSD-X Project
 */
#ifndef XR_DRV_H
#define XR_DRV_H

#include "xdrm/xdrm.h"

#ifdef __cplusplus
extern "C" {
#endif

/* The machine. */
struct xr_hw {
	void *arg;
	uint32_t (*rd)(void *arg, uint32_t reg);
	void (*wr)(void *arg, uint32_t reg, uint32_t val);
	void (*delay_us)(void *arg, unsigned us);	/* may sleep */
	/* Write a register through the index and data pair. For a machine
	 * where something else uses the pair too, and has a lock. Optional. */
	void (*wr_far)(void *arg, uint32_t reg, uint32_t val);
	/* Video memory from its start, as far as the CPU sees it (BAR 0),
	 * mapped write-combining. */
	void *vram;
	uint64_t vram_size;
	/* The video BIOS, kept for as long as the device is: to wake the card
	 * after sleep. Optional. */
	const void *bios;
	size_t bios_size;
	/* A card whose video BIOS is known to light the panel through the
	 * registers we know (xr_regs.h). They are still looked at first. */
	bool light;
	/* The screen is the console's again: repaint it. Optional. */
	void (*console_restore)(void *arg);
	void (*log)(void *arg, const char *line);	/* optional */
};

/* Of video memory, all the display uses is below this. */
#define XR_VRAM_NOT_DISPLAY	0x6200000u

/*
 * Build the device around the screen the firmware lit; nothing is written
 * until a client turns the display on. On ENODEV, *why says what stood in
 * the way.
 */
int xr_create(const struct xr_hw *hw, struct xdrm_device **out,
    const char **why);

/*
 * Before the card loses its power, and after. Down refuses (EOPNOTSUPP, and
 * the log says why) if it could not be woken; up is EIO if it was not.
 */
int xr_display_suspend(struct xdrm_device *dev);
int xr_display_resume(struct xdrm_device *dev);

#ifdef __cplusplus
}
#endif

#endif
