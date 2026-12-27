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
/* and in that of data tables */
#define XR_DATA_FIRMWARE	4
#define XR_DATA_LCD		6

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

/* False, and why, if this is no AtomBIOS image. */
bool xr_atom_open(struct xr_atom *a, const void *rom, size_t len,
    const char **why);
/* False if there is none, or not all of it is inside the image. */
bool xr_atom_command(const struct xr_atom *a, unsigned i, struct xr_table *t);
bool xr_atom_data(const struct xr_atom *a, unsigned i, struct xr_table *t);

#ifdef __cplusplus
}
#endif
#endif
