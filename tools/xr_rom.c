/*
 * xr_rom — save a Radeon's video BIOS, and say what it says.
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The FreeBSD-X Project
 *
 *   sudo xr_rom FILE      read it from the card into FILE (a new one)
 *   xr_rom -f FILE        only show a saved one
 *
 * Nothing in the card is changed but this: its ROM is hidden until one bit
 * in its PCI configuration shows it, so that is set for the few
 * milliseconds the copy takes, then put back. Not with a desktop on the
 * screen: some cards answer for nothing else meanwhile.
 *
 *   cc -Idrivers/radeon tools/xr_rom.c drivers/radeon/xr_atom.c \
 *       drivers/radeon/xr_readout.c -o xr_rom
 */
#include <sys/types.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/pciio.h>
#include <sys/stat.h>

#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "xr_atom.h"
#include "xr_readout.h"

#define ROM_SIZE	(128u << 10)
#define ROM_BAR		0x30
#define ROM_SHOWN	1u
#define PCI_COMMAND	0x04
#define MEMORY_ON	2u

static union { uint8_t b[ROM_SIZE]; uint32_t w[ROM_SIZE / 4]; } rom;
static struct pci_conf conf[255];
static unsigned nconf;

static int
show(const void *image, size_t len)
{
	struct xr_atom a;
	struct xr_table t;
	const char *why;

	if (!xr_atom_open(&a, image, len, &why)) {
		printf("not usable: %s\n", why);
		return (1);
	}
	printf("video BIOS \"%s\" for %04x:%04x\n", a.name, a.vendor, a.device);
	printf("firmware flags 0x%04x: brightness is %s\n", a.fw_flags,
	    a.fw_flags & XR_FW_BL_BY_GPU ? "the card's to set" :
	    "NOT the card's to set");
	if (a.min_brightness != 0)
		printf("lowest brightness allowed: %u of 255\n",
		    a.min_brightness);
	if (xr_atom_command(&a, XR_CMD_DIG1_TRANSMITTER, &t))
		printf("link control table: %u.%u, %u bytes at 0x%x\n",
		    t.major, t.minor, t.len, t.at);
	if (xr_atom_command(&a, XR_CMD_LVTMA_OUTPUT, &t))
		printf("panel control table: %u.%u, %u bytes at 0x%x\n",
		    t.major, t.minor, t.len, t.at);
	if (xr_atom_data(&a, XR_DATA_LCD, &t))
		printf("panel information: %u.%u, %u bytes at 0x%x\n",
		    t.major, t.minor, t.len, t.at);
	return (0);
}

static uint32_t
config_read(int pci, const struct pcisel *sel, int reg, int width)
{
	struct pci_io io;

	memset(&io, 0, sizeof(io));
	io.pi_sel = *sel;
	io.pi_reg = reg;
	io.pi_width = width;
	if (ioctl(pci, PCIOCREAD, &io) != 0)
		err(1, "PCIOCREAD");
	return (io.pi_data);
}

static int
config_write(int pci, const struct pcisel *sel, int reg, uint32_t v)
{
	struct pci_io io;

	memset(&io, 0, sizeof(io));
	io.pi_sel = *sel;
	io.pi_reg = reg;
	io.pi_width = 4;
	io.pi_data = v;
	return (ioctl(pci, PCIOCWRITE, &io));
}

/* Does anything else answer where the ROM would show? */
static bool
taken(int pci, uint64_t base)
{
	struct pci_bar_io bar;
	uint64_t at;
	unsigned i;
	int reg;

	for (i = 0; i < nconf; i++)
		for (reg = 0x10; reg <= 0x24; reg += 4) {
			memset(&bar, 0, sizeof(bar));
			bar.pbi_sel = conf[i].pc_sel;
			bar.pbi_reg = reg;
			if (ioctl(pci, PCIOCGETBAR, &bar) != 0 ||
			    (bar.pbi_base & 1) != 0)	/* an I/O port */
				continue;
			at = bar.pbi_base & ~0xfull;
			if (at < base + ROM_SIZE && base < at + bar.pbi_length)
				return (true);
		}
	return (false);
}

static void
copy_in(const volatile void *from)
{
	const volatile uint32_t *p = from;
	unsigned i;

	for (i = 0; i < ROM_SIZE / 4; i++)
		rom.w[i] = p[i];
}

static bool
for_card(const struct pci_conf *gpu)
{
	struct xr_atom a;
	const char *why;

	if (!xr_atom_open(&a, rom.b, sizeof(rom.b), &why)) {
		printf("  %s\n", why);
		return (false);
	}
	if (a.vendor != gpu->pc_vendor || a.device != gpu->pc_device)
		printf("  for another card: %04x:%04x\n", a.vendor, a.device);
	return (a.vendor == gpu->pc_vendor && a.device == gpu->pc_device);
}

static bool
from_memory(int mem, const struct pci_conf *gpu)
{
	void *p;

	/* Where a PC's firmware leaves a copy. */
	printf("the copy in memory at 0xc0000:\n");
	p = mmap(NULL, ROM_SIZE, PROT_READ, MAP_SHARED, mem, 0xc0000);
	if (p == MAP_FAILED) {
		printf("  %s\n", strerror(errno));
		return (false);
	}
	copy_in(p);
	munmap(p, ROM_SIZE);
	return (for_card(gpu));
}

static bool
from_card(int pci, int mem, const struct pci_conf *gpu)
{
	const struct pcisel *sel = &gpu->pc_sel;
	sigset_t all, old;
	uint32_t was, base;
	void *p;
	int failed, restored;

	printf("the card's own:\n");
	was = config_read(pci, sel, ROM_BAR, 4);
	base = was & 0xfffff800u;
	if ((config_read(pci, sel, PCI_COMMAND, 2) & MEMORY_ON) == 0 ||
	    base == 0 || base % ROM_SIZE != 0 || taken(pci, base)) {
		printf("  has no place of its own to show at (0x%08x)\n", was);
		return (false);
	}
	p = mmap(NULL, ROM_SIZE, PROT_READ, MAP_SHARED, mem, base);
	if (p == MAP_FAILED) {
		printf("  %s\n", strerror(errno));
		return (false);
	}
	/* Nothing may stop us between showing it and hiding it again. */
	sigfillset(&all);
	sigprocmask(SIG_BLOCK, &all, &old);
	failed = config_write(pci, sel, ROM_BAR, was | ROM_SHOWN);
	if (failed == 0)
		copy_in(p);
	restored = config_write(pci, sel, ROM_BAR, was);
	sigprocmask(SIG_SETMASK, &old, NULL);
	munmap(p, ROM_SIZE);
	if (restored != 0 || config_read(pci, sel, ROM_BAR, 4) != was)
		errx(1, "could not hide the ROM again; restart before "
		    "using the desktop");
	if (failed != 0) {
		printf("  could not be shown\n");
		return (false);
	}
	return (for_card(gpu));
}

int
main(int argc, char **argv)
{
	struct pci_conf_io pc;
	const struct pci_conf *gpu = NULL;
	ssize_t n;
	unsigned i;
	int fd, mem, pci;

	if (argc == 3 && strcmp(argv[1], "-f") == 0) {
		if ((fd = open(argv[2], O_RDONLY)) < 0 ||
		    (n = read(fd, rom.b, sizeof(rom.b))) < 0)
			err(1, "%s", argv[2]);
		return (show(rom.b, (size_t)n));
	}
	if (argc != 2 || argv[1][0] == '-')
		errx(1, "usage: xr_rom FILE | xr_rom -f FILE");

	if ((pci = open("/dev/pci", O_RDWR)) < 0)
		err(1, "/dev/pci (run as root)");
	if ((mem = open("/dev/mem", O_RDONLY)) < 0)
		err(1, "/dev/mem");
	memset(&pc, 0, sizeof(pc));
	pc.match_buf_len = sizeof(conf);
	pc.matches = conf;
	if (ioctl(pci, PCIOCGETCONF, &pc) != 0 ||
	    pc.status != PCI_GETCONF_LAST_DEVICE)
		err(1, "PCIOCGETCONF");
	nconf = pc.num_matches;
	for (i = 0; i < nconf && gpu == NULL; i++)
		if (conf[i].pc_class == 3 &&
		    xr_supported(conf[i].pc_vendor, conf[i].pc_device))
			gpu = &conf[i];
	if (gpu == NULL)
		errx(1, "no supported Radeon found");

	if (!from_memory(mem, gpu) && !from_card(pci, mem, gpu))
		errx(1, "the video BIOS could not be read; nothing saved");
	/* O_EXCL: never over another file, nor through a link. */
	if ((fd = open(argv[1], O_WRONLY | O_CREAT | O_EXCL, 0644)) < 0)
		err(1, "%s", argv[1]);
	if (write(fd, rom.b, sizeof(rom.b)) != (ssize_t)sizeof(rom.b) ||
	    close(fd) != 0)
		err(1, "%s", argv[1]);
	printf("saved to %s\n", argv[1]);
	return (show(rom.b, sizeof(rom.b)));
}
