/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 The FreeBSD-X Project
 */

/*
 * The file is three headers and the program:
 *
 *   CSS header, 128 bytes: module type 9, its length in words (32), the
 *     whole file's length in words at byte 24, the version at byte 88.
 *   Package header: its length in words, its version (1 for gen9), at byte
 *     12 how many entries are used; then room for 20 entries of 12 bytes:
 *     byte 2 the stepping, byte 3 the sub-stepping ('*' for any), at byte
 *     4 where that program's header is, in words after the package header.
 *   Program header, version 1, 128 bytes: signature 0x40403e3e, its length
 *     in bytes, its version; at byte 12 the program's length in words; at
 *     byte 20 how many register writes follow it, at 24 their addresses
 *     and at 56 their values, 8 of each. Then the program itself.
 *
 * Gen9 only: later chips have other program headers and more programs.
 */

#include "xi_dmc.h"

#define CSS_LEN		128
#define CSS_TYPE_DMC	9
#define PKG_FIXED	16
#define PKG_ENTRY	12
#define PKG_V1_ENTRIES	20
#define DMC_SIG		0x40403e3eu
#define DMC_V1_LEN	128
#define DMC_MMIO_LO	0x80000u	/* its writes stay in its own range */
#define DMC_MMIO_HI	0x8ffffu

static uint32_t
le32(const uint8_t *p)
{

	return ((uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 |
	    (uint32_t)p[3] << 24);
}

static int
fits(char want, char have)
{

	return (have == '*' || (want != 0 && want == have));
}

const char *
xi_dmc_parse(const void *img, size_t len, char stepping, char substepping,
    struct xi_dmc *out)
{
	const uint8_t *f = img, *pkg, *h, *e = NULL;
	uint32_t total, n, i, at, words, version;
	size_t pkg_len, off;

	if (len < CSS_LEN)
		return ("too short");
	if (le32(f) != CSS_TYPE_DMC || le32(f + 4) * 4 != CSS_LEN)
		return ("not a DMC program");
	total = le32(f + 24);
	if (total > len / 4)
		return ("shorter than it says");
	len = (size_t)total * 4;
	version = le32(f + 88);

	pkg = f + CSS_LEN;
	if (len - CSS_LEN < PKG_FIXED)
		return ("too short");
	if (pkg[1] != 1)
		return ("not a gen9 package");
	pkg_len = (size_t)pkg[0] * 4;
	if (pkg_len != PKG_FIXED + PKG_V1_ENTRIES * PKG_ENTRY ||
	    len - CSS_LEN < pkg_len)
		return ("a package header of the wrong length");
	n = le32(pkg + 12);
	if (n > PKG_V1_ENTRIES)
		n = PKG_V1_ENTRIES;
	/* The more particular entries come first. */
	for (i = 0; i < n && e == NULL; i++) {
		const uint8_t *c = pkg + PKG_FIXED + i * PKG_ENTRY;

		if (fits(stepping, (char)c[2]) && fits(substepping, (char)c[3]))
			e = c;
	}
	if (e == NULL)
		return ("nothing for this stepping");

	at = le32(e + 4);
	off = CSS_LEN + pkg_len;
	if (at > (len - off) / 4)
		return ("a program past the end");
	off += (size_t)at * 4;
	h = f + off;
	if (len - off < DMC_V1_LEN)
		return ("too short");
	if (le32(h) != DMC_SIG)
		return ("no program signature");
	if (h[5] != 1 || h[4] != DMC_V1_LEN)
		return ("not a gen9 program");
	words = le32(h + 12);
	if (words == 0 || words > XI_DMC_MAX_WORDS)
		return ("a program of the wrong size");
	if (words > (len - off - DMC_V1_LEN) / 4)
		return ("shorter than it says");
	out->nmmio = le32(h + 20);
	if (out->nmmio == 0 || out->nmmio > XI_DMC_MAX_MMIO)
		return ("the wrong number of register writes");
	for (i = 0; i < out->nmmio; i++) {
		out->addr[i] = le32(h + 24 + i * 4);
		out->val[i] = le32(h + 56 + i * 4);
		if (out->addr[i] < DMC_MMIO_LO || out->addr[i] > DMC_MMIO_HI ||
		    (out->addr[i] & 3) != 0)
			return ("a register write outside its range");
	}
	out->prog = h + DMC_V1_LEN;
	out->words = words;
	out->major = version >> 16;
	out->minor = version & 0xffff;
	return (NULL);
}

uint32_t
xi_dmc_word(const struct xi_dmc *d, uint32_t i)
{

	return (le32(d->prog + (size_t)i * 4));
}
