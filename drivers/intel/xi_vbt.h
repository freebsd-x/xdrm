/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 The FreeBSD-X Project
 */

/*
 * Which monitor ports the machine has. Only its firmware knows: which of the
 * GPU's outputs is wired to a socket, HDMI or DisplayPort, and which wires
 * the monitor's description comes over. It says so in a table, the VBT, in
 * memory it shares with the driver, the ACPI OpRegion. This reads the ports
 * out of it, gen9 with a Sunrise Point south display, checking everything
 * before anything is believed.
 */
#ifndef XI_VBT_H
#define XI_VBT_H

#ifdef _KERNEL
#include <sys/param.h>
#include <sys/systm.h>
#else
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

#define XI_OPREGION_PCI		0xfc	/* config register: its address, or 0 */
#define XI_OPREGION_SIZE	0x2000
#define XI_VBT_MAX_SIZE		0x10000	/* its length is 16 bits */

/*
 * Where the VBT is, from the OpRegion (XI_OPREGION_SIZE bytes of it): inside
 * it (*addr 0), at *off; or elsewhere in memory, at *addr. *size: what there
 * is room for. NULL, or why not.
 */
const char *xi_opregion_vbt(const void *region, uint64_t region_addr,
    size_t *off, uint64_t *addr, size_t *size);

#define XI_VBT_MAX_PORTS 8

struct xi_vbt_port {
	char ddi;		/* 'A' to 'E' */
	bool panel;		/* the laptop's own (eDP) */
	bool dp;		/* DisplayPort; with hdmi, a socket for both */
	bool hdmi;
	bool dvi;		/* DVI only: no sound, no infoframes */
	bool type_c;		/* a USB-C socket */
	bool lspcon;		/* HDMI made of DisplayPort by a chip */
	bool hpd_invert;	/* "plugged in" is a low signal */
	bool lanes_reversed;
	uint8_t ddc_pin;	/* GMBUS pin for HDMI's EDID; 0: none */
	char aux;		/* AUX channel, 'A' to 'E'; 0: not said */
	int hdmi_level;		/* DDI_BUF_TRANS entry; -1: not said */
	uint16_t type;		/* as the table has it */
};

struct xi_vbt {
	unsigned version;	/* of the table's blocks (BDB) */
	unsigned nports;
	struct xi_vbt_port port[XI_VBT_MAX_PORTS];
};

/* The ports in the VBT at vbt. NULL, or why not. */
const char *xi_vbt_parse(const void *vbt, size_t size, struct xi_vbt *out);

/* A port in words, for the log and xi_dump. */
void xi_vbt_describe(const struct xi_vbt_port *p, char *buf, size_t len);

#ifdef __cplusplus
}
#endif

#endif
