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

/*
 * The power table (ATOM_PPLIB_POWERPLAYTABLE, as Linux 6.12's pptable.h has
 * it): states, each naming a few of the clock entries; an entry starts with
 * the engine's clock in three bytes, the memory's in three, and the core
 * voltage in two.
 */
unsigned
xr_atom_speeds(const struct xr_atom *a, struct xr_speed *out, unsigned max)
{
	struct xr_table pp;
	struct xr_speed s, t;
	size_t states, clocks, e, c;
	unsigned n_states, state_size, clock_size, n = 0, i, k, j;

	if (!xr_atom_data(a, XR_DATA_POWERPLAY, &pp) || pp.len < 15)
		return (0);
	n_states = u8(a, (size_t)pp.at + 5);
	state_size = u8(a, (size_t)pp.at + 6);
	clock_size = u8(a, (size_t)pp.at + 7);
	states = u16(a, (size_t)pp.at + 9);
	clocks = u16(a, (size_t)pp.at + 11);
	if (state_size < 2 || clock_size < 8)
		return (0);
	for (i = 0; i < n_states; i++) {
		e = states + (size_t)i * state_size;
		if (e + state_size > pp.len)
			break;
		for (k = 1; k < state_size; k++) {
			c = clocks + (size_t)u8(a, pp.at + e + k) * clock_size;
			if (c + clock_size > pp.len)
				continue;
			c += pp.at;
			s.sclk = u16(a, c) | (uint32_t)u8(a, c + 2) << 16;
			s.vddc = u16(a, c + 6);
			s.mclk = u16(a, c + 3) | (uint32_t)u8(a, c + 5) << 16;
			if (s.sclk < XR_SCLK_MIN || s.sclk > XR_SCLK_MAX ||
			    s.vddc < XR_VDDC_MIN || s.vddc > XR_VDDC_MAX)
				continue;
			for (j = 0; j < n && out[j].sclk != s.sclk; j++)
				;
			if (j < n) {
				if (s.vddc > out[j].vddc)
					out[j].vddc = s.vddc;
				if (s.mclk > out[j].mclk)
					out[j].mclk = s.mclk;
				continue;
			}
			if (n == max)
				continue;
			/* In its place, the slowest first. */
			for (j = n++; j > 0 && out[j - 1].sclk > s.sclk; j--) {
				t = out[j - 1];
				out[j] = t;
			}
			out[j] = s;
		}
	}
	return (n);
}
