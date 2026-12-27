/*
 * xdrm_radeon — the card's video BIOS ("AtomBIOS"): what it says.
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The FreeBSD-X Project
 */
#if defined(__FreeBSD__) && defined(_KERNEL)
#include <sys/param.h>
#include <sys/systm.h>
#else
#include <string.h>
#endif

#include "xr_atom.h"

/* Past the end: 0, which is no table anywhere. */
static uint8_t
u8(const struct xr_atom *a, size_t at)
{

	return (at < a->len ? a->rom[at] : 0);
}

static uint16_t
u16(const struct xr_atom *a, size_t at)
{

	return ((uint16_t)(u8(a, at) | u8(a, at + 1) << 8));
}

static bool
is(const struct xr_atom *a, size_t at, const char *what)
{
	size_t n = strlen(what);

	return (at <= a->len && n <= a->len - at &&
	    memcmp(a->rom + at, what, n) == 0);
}

/* A list: its header (4 bytes, its whole size first), then where each is. */
static bool
table(const struct xr_atom *a, uint16_t list, unsigned i, struct xr_table *t)
{
	size_t entry = (size_t)list + 4 + 2 * (size_t)i;

	memset(t, 0, sizeof(*t));
	if (list == 0 || entry + 2 > (size_t)list + u16(a, list))
		return (false);
	t->at = u16(a, entry);
	if (t->at == 0)
		return (false);
	t->len = u16(a, t->at);
	t->major = u8(a, (size_t)t->at + 2);
	t->minor = u8(a, (size_t)t->at + 3);
	return (t->len >= 4 && (size_t)t->at + t->len <= a->len);
}

bool
xr_atom_command(const struct xr_atom *a, unsigned i, struct xr_table *t)
{

	return (table(a, a->cmds, i, t));
}

bool
xr_atom_data(const struct xr_atom *a, unsigned i, struct xr_table *t)
{

	return (table(a, a->datas, i, t));
}

bool
xr_atom_open(struct xr_atom *a, const void *rom, size_t len, const char **why)
{
	struct xr_table fw;
	size_t pcir, head, at;
	unsigned i;
	uint8_t c;

	memset(a, 0, sizeof(*a));
	a->rom = rom;
	a->len = len;
	if (u16(a, 0) != 0xaa55) {
		*why = "no expansion ROM (it doesn't start with 55 aa)";
		return (false);
	}
	pcir = u16(a, 0x18);
	if (!is(a, pcir, "PCIR")) {
		*why = "no PCI data in it";
		return (false);
	}
	a->vendor = u16(a, pcir + 4);
	a->device = u16(a, pcir + 6);
	if (u8(a, pcir + 0x14) != 0) {
		*why = "not a PC BIOS image (an EFI driver, say)";
		return (false);
	}
	head = u16(a, 0x48);
	if (!is(a, 0x30, " 761295520") || head == 0 ||
	    !is(a, head + 4, "ATOM")) {
		*why = "not an AtomBIOS";
		return (false);
	}
	a->cmds = u16(a, head + 0x1e);
	a->datas = u16(a, head + 0x20);
	at = u16(a, head + 0x10);
	while (at != 0 && (u8(a, at) == '\r' || u8(a, at) == '\n'))
		at++;
	for (i = 0; at != 0 && i < sizeof(a->name) - 1; i++) {
		c = u8(a, at + i);
		if (c < ' ' || c > '~')
			break;
		a->name[i] = (char)c;
	}
	if (!xr_atom_data(a, XR_DATA_FIRMWARE, &fw) || fw.len < 82) {
		*why = "its firmware information is missing";
		return (false);
	}
	a->fw_flags = u16(a, (size_t)fw.at + 80);
	a->ref_clock = fw.len >= 84 ? u16(a, (size_t)fw.at + 82) : 0;
	/* (After the table's four bytes and its revision's four.) */
	a->default_sclk = u16(a, (size_t)fw.at + 8) |
	    (uint32_t)u16(a, (size_t)fw.at + 10) << 16;
	a->default_mclk = u16(a, (size_t)fw.at + 12) |
	    (uint32_t)u16(a, (size_t)fw.at + 14) << 16;
	if (fw.major == 2 && fw.minor >= 2)
		a->min_brightness = u8(a, (size_t)fw.at + 45);
	return (true);
}
