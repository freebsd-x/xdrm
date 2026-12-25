/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 The FreeBSD-X Project
 */

/*
 * OpRegion: "IntelGraphicsMem", its size in KB at 16, version at 22 (minor)
 * and 23 (major), which mailboxes it has at 88. The VBT is mailbox 4, at
 * 0x400, up to mailbox 5 at 0x1c00 if there is one. From version 2.0 a big
 * one may be elsewhere: mailbox 3 (at 0x300) has its address at 0xba and
 * size at 0xc2; 2.0 gives the address itself, 2.1 counts from the OpRegion.
 *
 * VBT: "$VBT" and a name, 20 bytes; at 22 its header's length, at 24 the
 * whole length, at 28 where the blocks (BDB) start. BDB: "BIOS_DATA_BLOCK ",
 * at 16 its version, 18 its header's length, 20 the length of it all; then
 * blocks: an id byte, a 16-bit length, the data.
 *
 * Block 2 has the ports: 5 bytes, the last the length of an entry, then
 * entries. Of an entry, by byte: 2 its type (0: not used), 7 the HDMI level
 * (5 bits), 16 which output, 19 the DDC pin, 23 flags, 25 the AUX channel,
 * 33 bit 0 USB-C. Which of these to believe depends on the BDB's version.
 *
 * Layout as in Linux's intel_vbt_defs.h and intel_opregion.c (MIT); the code
 * is our own.
 */

#ifdef _KERNEL
#include <sys/param.h>
#include <sys/systm.h>
#else
#include <stdio.h>
#include <string.h>
#endif

#include "xi_vbt.h"

#define OPR_MBOXES	88
#define OPR_ASLE	0x300
#define OPR_VBT		0x400
#define OPR_ASLE_EXT	0x1c00

#define VBT_HEADER	32	/* up to and with the blocks' offset */
#define BDB_HEADER	22
#define BLOCK_PORTS	2
#define PORTS_HEADER	5
#define ENTRY_MIN	33	/* as short as they came: up to version 194 */
#define ENTRY_TYPE_C	33

/* Bits of an entry's type. */
#define TYPE_INTERNAL	(1u << 12)
#define TYPE_NOT_HDMI	(1u << 11)
#define TYPE_TMDS	(1u << 4)
#define TYPE_DP		(1u << 2)

static uint32_t
le16(const uint8_t *p)
{

	return ((uint32_t)p[0] | (uint32_t)p[1] << 8);
}

static uint32_t
le32(const uint8_t *p)
{

	return (le16(p) | le16(p + 2) << 16);
}

const char *
xi_opregion_vbt(const void *region, uint64_t region_addr, size_t *off,
    uint64_t *addr, size_t *size)
{
	const uint8_t *r = region, *asle = r + OPR_ASLE;
	uint32_t boxes;
	uint64_t at;
	uint32_t len;

	if (memcmp(r, "IntelGraphicsMem", 16) != 0)
		return ("no OpRegion there");
	boxes = le32(r + OPR_MBOXES);
	*addr = 0;
	if (r[23] >= 2 && (boxes & 1u << 2) != 0) {
		at = le32(asle + 0xba) | (uint64_t)le32(asle + 0xbe) << 32;
		len = le32(asle + 0xc2);
		if (at != 0 && len != 0) {
			if (r[23] > 2 || r[22] >= 1) {
				if (at < XI_OPREGION_SIZE ||
				    at > UINT32_MAX)
					return ("a VBT inside the OpRegion's "
					    "mailboxes");
				at += region_addr;
			}
			if (len > XI_VBT_MAX_SIZE)
				len = XI_VBT_MAX_SIZE;
			*addr = at;
			*off = 0;
			*size = len;
			return (NULL);
		}
	}
	*off = OPR_VBT;
	*size = ((boxes & 1u << 4) != 0 ? OPR_ASLE_EXT : XI_OPREGION_SIZE) -
	    OPR_VBT;
	return (NULL);
}

/* The port for the table's number for it, HDMI's and DisplayPort's apart. */
static char
ddi_of(uint8_t output)
{

	switch (output) {
	case 0: case 10:
		return ('A');
	case 1: case 7:
		return ('B');
	case 2: case 8:
		return ('C');
	case 3: case 9:
		return ('D');
	case 12: case 11:
		return ('E');
	default:
		return (0);	/* LVDS, TV, VGA, MIPI: not on this driver */
	}
}

static char
aux_of(uint8_t v)
{

	switch (v) {
	case 0x40:
		return ('A');
	case 0x10:
		return ('B');
	case 0x20:
		return ('C');
	case 0x30:
		return ('D');
	case 0x50:
		return ('E');
	default:
		return (0);
	}
}

/* False if there is nothing in it for us. */
static bool
entry(const uint8_t *e, size_t len, unsigned version, struct xi_vbt_port *p)
{
	uint32_t type = le16(e + 2);
	uint8_t flags = e[23];

	memset(p, 0, sizeof(*p));
	p->hdmi_level = -1;
	p->type = (uint16_t)type;
	p->ddi = ddi_of(e[16]);
	if (type == 0 || p->ddi == 0)
		return (false);
	p->dp = (type & TYPE_DP) != 0;
	p->panel = p->dp && (type & TYPE_INTERNAL) != 0;
	if ((type & TYPE_TMDS) != 0) {
		p->hdmi = (type & TYPE_NOT_HDMI) == 0;
		p->dvi = !p->hdmi;
	}
	if (!p->dp && !p->hdmi && !p->dvi)
		return (false);
	/* GMBUS pins: 4 is DDI C's, 5 B's, 6 D's. */
	if ((p->hdmi || p->dvi) && e[19] >= 4 && e[19] <= 6)
		p->ddc_pin = e[19];
	if (p->dp)
		p->aux = aux_of(e[25]);
	if (version >= 158 && (p->hdmi || p->dvi))
		p->hdmi_level = e[7] & 0x1f;
	p->lanes_reversed = version >= 184 && (flags & 1u << 1) != 0;
	p->lspcon = version >= 192 && (flags & 1u << 2) != 0;
	p->hpd_invert = version >= 196 && (flags & 1u << 4) != 0;
	p->type_c = version >= 195 && len > ENTRY_TYPE_C &&
	    (e[ENTRY_TYPE_C] & 1) != 0;
	return (true);
}

const char *
xi_vbt_parse(const void *vbt, size_t size, struct xi_vbt *out)
{
	const uint8_t *v = vbt, *bdb, *b = NULL;
	size_t total, at, len = 0, step, i;
	struct xi_vbt_port p;
	unsigned j;

	memset(out, 0, sizeof(*out));
	if (size < VBT_HEADER)
		return ("too short");
	if (memcmp(v, "$VBT", 4) != 0)
		return ("not a VBT");
	total = le16(v + 24);
	at = le32(v + 28);
	if (total > size)
		return ("cut short");
	if (total < BDB_HEADER || at > total - BDB_HEADER)
		return ("its blocks are outside it");
	bdb = v + at;
	if (memcmp(bdb, "BIOS_DATA_BLOCK", 15) != 0)
		return ("no blocks where it says");
	out->version = le16(bdb + 16);
	if (le16(bdb + 20) > total - at)
		return ("its blocks are cut short");
	total = le16(bdb + 20);
	for (at = le16(bdb + 18); at + 3 <= total; at += 3 + len) {
		len = le16(bdb + at + 1);
		if (len > total - at - 3)
			return ("a block is cut short");
		if (bdb[at] == BLOCK_PORTS) {
			b = bdb + at + 3;
			break;
		}
	}
	if (b == NULL || len < PORTS_HEADER)
		return ("it has no ports");
	step = b[4];
	if (step < ENTRY_MIN)
		return ("its ports are in an older form");
	for (i = PORTS_HEADER; i + step <= len; i += step) {
		if (!entry(b + i, step, out->version, &p))
			continue;
		/* The first said about a port stands, as Linux has it. */
		for (j = 0; j < out->nports; j++)
			if (out->port[j].ddi == p.ddi)
				break;
		if (j == out->nports && j < XI_VBT_MAX_PORTS)
			out->port[out->nports++] = p;
	}
	return (NULL);
}

void
xi_vbt_describe(const struct xi_vbt_port *p, char *buf, size_t len)
{
	char ddc[16] = "", aux[16] = "", level[24] = "";

	if (p->ddc_pin != 0)
		snprintf(ddc, sizeof(ddc), ", DDC pin %u", p->ddc_pin);
	if (p->aux != 0)
		snprintf(aux, sizeof(aux), ", AUX %c", p->aux);
	if (p->hdmi_level >= 0)
		snprintf(level, sizeof(level), ", HDMI level %d", p->hdmi_level);
	snprintf(buf, len, "DDI %c: %s%s%s%s%s%s%s%s (type %04x)", p->ddi,
	    p->panel ? "the laptop's panel" :
	    p->dp && p->hdmi ? "DisplayPort and HDMI" :
	    p->dp && p->dvi ? "DisplayPort and DVI" :
	    p->dp ? "DisplayPort" : p->hdmi ? "HDMI" : "DVI",
	    p->type_c ? " on USB-C" : "", p->lspcon ? ", by a converter" : "",
	    p->hpd_invert ? ", hot-plug inverted" : "",
	    p->lanes_reversed ? ", lanes reversed" : "", ddc, aux, level,
	    p->type);
}
