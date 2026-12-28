/*
 * xdrm_radeon — the card's video BIOS ("AtomBIOS"): what it says.
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The FreeBSD-X Project
 *
 * Only reads the copy it is given, and never past its end. Layout as in
 * Linux 6.12 radeon/atom.h and atombios.h (MIT).
 */
#ifndef XR_ATOM_H
#define XR_ATOM_H

#if defined(__FreeBSD__) && defined(_KERNEL)
#include <sys/types.h>
#else
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* Places in the list of command tables */
#define XR_CMD_LVTMA_OUTPUT	51	/* LVTMAOutputControl */
#define XR_CMD_DIG1_TRANSMITTER	76	/* DIG1TransmitterControl */
#define XR_CMD_SET_ENGINE_CLOCK	10	/* SetEngineClock */
#define XR_CMD_SET_MEMORY_CLOCK	11	/* SetMemoryClock */
#define XR_CMD_SET_VOLTAGE	67	/* SetVoltage */
/* and in that of data tables */
#define XR_DATA_FIRMWARE	4
#define XR_DATA_LCD		6
#define XR_DATA_POWERPLAY	15

/* FirmwareInfo's flags */
#define XR_FW_POSTED		(1u << 0)
#define XR_FW_BL_BY_GPU		(1u << 5)	/* brightness is the card's to set */

struct xr_atom {
	const uint8_t *rom;
	size_t len;
	uint16_t vendor, device;	/* it says it is for */
	uint16_t cmds, datas;		/* the lists of tables */
	uint16_t fw_flags;
	uint16_t ref_clock;		/* the engine's reference, in 10 kHz */
	/* What the firmware means the engine and the memory to run at, in
	 * 10 kHz (0: not said). */
	uint32_t default_sclk, default_mclk;
	uint8_t min_brightness;		/* of 255; 0 if not said */
	char name[64];
};

struct xr_table {
	uint16_t at, len;
	uint8_t major, minor;
};

/* A speed the firmware's power table has the engine run at, and the core
 * voltage it needs for it. */
struct xr_speed {
	uint32_t sclk;			/* 10 kHz */
	uint16_t vddc;			/* mV */
	uint32_t mclk;			/* the memory's with it, 10 kHz */
};
#define XR_SPEEDS	8
/* Sane for these cards: what is outside is not offered. */
#define XR_SCLK_MIN	5000u		/* 50 MHz */
#define XR_SCLK_MAX	100000u		/* 1 GHz */
#define XR_VDDC_MIN	800u
#define XR_VDDC_MAX	1250u

/* False, and why, if this is no AtomBIOS image. */
bool xr_atom_open(struct xr_atom *a, const void *rom, size_t len,
    const char **why);
/* False if there is none, or not all of it is inside the image. */
bool xr_atom_command(const struct xr_atom *a, unsigned i, struct xr_table *t);
bool xr_atom_data(const struct xr_atom *a, unsigned i, struct xr_table *t);
/* The engine's speeds in the power table (as cards from the HD 5000s to the
 * HD 6000s have it), each once, the slowest first: how many, at most max.
 * One with no voltage in millivolts beside it, or outside XR_SCLK_* and
 * XR_VDDC_*, is left out; of two voltages for a speed, the higher. */
unsigned xr_atom_speeds(const struct xr_atom *a, struct xr_speed *out,
    unsigned max);

#ifdef __cplusplus
}
#endif
#endif
