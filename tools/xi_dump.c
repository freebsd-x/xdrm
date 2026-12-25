/*
 * xi_dump — show the Intel display state, read only.
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The FreeBSD-X Project
 *
 *   sudo xi_dump          (root: maps the GPU's registers read-only)
 *   sudo xi_dump --wait   wait until a screen is on (idle turns it off)
 *   sudo xi_dump --ports [FILE]   which monitor ports the firmware says the
 *                         machine has (docs/external.md); its table to FILE
 *
 * Safe next to a running i915: the mapping has no write permission, and
 * registers of unpowered pipes are not touched. Prints the decoded state,
 * then every register read, for use in tests.
 */
#include <sys/types.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/pciio.h>
#include <machine/specialreg.h>

#include <err.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "xi_readout.h"
#include "xi_regs.h"
#include "xi_vbt.h"

static const volatile uint8_t *mmio;
static struct { uint32_t reg, val; } seen[256];
static unsigned nseen;

static uint32_t
rd(void *arg, uint32_t reg)
{
	uint32_t v = *(const volatile uint32_t *)(mmio + reg);

	(void)arg;
	if (nseen < sizeof(seen) / sizeof(seen[0])) {
		seen[nseen].reg = reg;
		seen[nseen++].val = v;
	}
	return (v);
}

static bool
any_active(const struct xi_state *st)
{

	return (st->pipe[0].active || st->pipe[1].active ||
	    st->pipe[2].active);
}

/* Read only, too: the PCI config register that says where, and memory. */
static int
ports(int pci, const struct pcisel *sel, const char *file)
{
	static uint8_t region[XI_OPREGION_SIZE], vbt[XI_VBT_MAX_SIZE];
	struct pci_io io;
	struct xi_vbt v;
	uint64_t addr;
	size_t off, size;
	const char *why;
	char line[160];
	unsigned i;
	int mem, out;

	memset(&io, 0, sizeof(io));
	io.pi_sel = *sel;
	io.pi_reg = XI_OPREGION_PCI;
	io.pi_width = 4;
	if (ioctl(pci, PCIOCREAD, &io) != 0)
		err(1, "PCIOCREAD");
	if (io.pi_data == 0)
		errx(1, "the firmware left no OpRegion");
	if ((mem = open("/dev/mem", O_RDONLY)) < 0)
		err(1, "/dev/mem");
	if (pread(mem, region, sizeof(region), (off_t)io.pi_data) !=
	    (ssize_t)sizeof(region))
		err(1, "reading the OpRegion at 0x%08x", io.pi_data);
	why = xi_opregion_vbt(region, io.pi_data, &off, &addr, &size);
	if (why != NULL)
		errx(1, "%s (0x%08x)", why, io.pi_data);
	if (addr == 0)
		memcpy(vbt, region + off, size);
	else if (pread(mem, vbt, size, (off_t)addr) != (ssize_t)size)
		err(1, "reading the VBT at 0x%jx", (uintmax_t)addr);
	close(mem);
	printf("OpRegion %u.%u at 0x%08x, VBT %s, %zu bytes at most\n",
	    region[23], region[22], io.pi_data,
	    addr == 0 ? "in it" : "elsewhere", size);
	if (file != NULL) {
		if ((out = open(file, O_WRONLY | O_CREAT | O_EXCL, 0644)) < 0)
			err(1, "%s", file);
		if (write(out, vbt, size) != (ssize_t)size || close(out) != 0)
			err(1, "%s", file);
	}
	if ((why = xi_vbt_parse(vbt, size, &v)) != NULL)
		errx(1, "the VBT: %s", why);
	printf("version %u, %u ports\n", v.version, v.nports);
	for (i = 0; i < v.nports; i++) {
		xi_vbt_describe(&v.port[i], line, sizeof(line));
		printf("  %s\n", line);
	}
	return (0);
}

int
main(int argc, char **argv)
{
	struct pci_conf conf;
	struct pci_match_conf pat;
	struct pci_conf_io pc;
	struct pci_bar_mmap bm;
	struct xi_state st;
	unsigned i;
	int fd, list, wait;

	wait = argc == 2 && strcmp(argv[1], "--wait") == 0;
	list = (argc == 2 || argc == 3) && strcmp(argv[1], "--ports") == 0;
	if (argc > 1 && !wait && !list)
		errx(1, "usage: xi_dump [--wait | --ports [FILE]]");
	if ((fd = open("/dev/pci", O_RDWR)) < 0)
		err(1, "/dev/pci (run as root)");
	memset(&pat, 0, sizeof(pat));
	pat.pc_sel.pc_dev = 2;		/* Intel graphics is always 0:0:2:0 */
	pat.flags = PCI_GETCONF_MATCH_DOMAIN | PCI_GETCONF_MATCH_BUS |
	    PCI_GETCONF_MATCH_DEV | PCI_GETCONF_MATCH_FUNC;
	memset(&pc, 0, sizeof(pc));
	pc.pat_buf_len = sizeof(pat);
	pc.num_patterns = 1;
	pc.patterns = &pat;
	pc.match_buf_len = sizeof(conf);
	pc.matches = &conf;
	if (ioctl(fd, PCIOCGETCONF, &pc) != 0)
		err(1, "PCIOCGETCONF");
	if (pc.num_matches != 1 || conf.pc_vendor != 0x8086 ||
	    conf.pc_class != 3)
		errx(1, "no Intel graphics at pci0:0:2:0");
	/* Only Gen9: elsewhere these offsets mean something else. */
	switch (conf.pc_device >> 8) {
	case 0x19: case 0x59: case 0x3e: case 0x87: case 0x9b:
		break;
	default:
		errx(1, "8086:%04x is not a Gen9 GPU", conf.pc_device);
	}

	if (list)
		return (ports(fd, &conf.pc_sel, argc == 3 ? argv[2] : NULL));

	memset(&bm, 0, sizeof(bm));
	bm.pbm_sel = conf.pc_sel;
	bm.pbm_reg = 0x10;
	bm.pbm_memattr = PAT_UNCACHEABLE;
	if (ioctl(fd, PCIOCBARMMAP, &bm) != 0)	/* no _RW: read only */
		err(1, "PCIOCBARMMAP");
	if (bm.pbm_bar_length < XI_MMIO_SIZE)
		errx(1, "BAR 0 is too small");
	mmio = (const volatile uint8_t *)bm.pbm_map_base + bm.pbm_bar_off;

	xi_readout(rd, NULL, &st);
	if (wait && !any_active(&st)) {
		fprintf(stderr, "all screens are off; waiting...\n");
		do {
			sleep(1);
			nseen = 0;
			xi_readout(rd, NULL, &st);
		} while (!any_active(&st));
		/* Let the mode set that turned it on finish. */
		sleep(3);
		nseen = 0;
		xi_readout(rd, NULL, &st);
	}
	printf("Intel 8086:%04x, power well 2 %s\n", conf.pc_device,
	    st.pw2 ? "on" : "off");
	/* For later: panel power sequencer, backlight (both in the south
	 * display, always powered), port A. */
	{
		static const uint32_t extra[] = {
			0xc7200, 0xc7204, 0xc7208, 0xc720c, 0xc7210,
			0xc8250, 0xc8254, 0xc8258, 0xc2014, 0x64000, 0x64010,
			/* Power well requesters; deep sleep; the DMC's
			 * program start and its sleep counts. */
			0x45400, 0x45408, 0x4540c, 0x45504, 0x45520, 0x46430,
			0x80000, 0x8002c, 0x80030,
		};

		for (i = 0; i < sizeof(extra) / sizeof(extra[0]); i++)
			(void)rd(NULL, extra[i]);
	}
	/* What the driver goes by besides: display buffer and watermarks. */
	for (i = 0; i < XI_PIPES; i++) {
		unsigned l;

		if (!st.pipe[i].active)
			continue;
		(void)rd(NULL, XI_PLANE_BUF_CFG(i));
		(void)rd(NULL, XI_CUR_BUF_CFG(i));
		for (l = 0; l < XI_WM_LEVELS; l++)
			(void)rd(NULL, XI_PLANE_WM(i, l));
		(void)rd(NULL, XI_PLANE_WM_TRANS(i));
		(void)rd(NULL, XI_PIPEDSL(i));
		(void)rd(NULL, XI_FRMCOUNT(i));
	}
	for (i = 0; i < XI_PIPES; i++) {
		const struct xi_pipe *p = &st.pipe[i];
		const char *why = xi_takeover_blocker(p);

		if (!p->active) {
			printf("pipe %c: off\n", 'A' + i);
			continue;
		}
		printf("pipe %c: %ux%u (total %ux%u) at %u.%03u Hz, "
		    "dot clock %u kHz\n", 'A' + i, p->hdisplay, p->vdisplay,
		    p->htotal, p->vtotal, p->refresh_mhz / 1000,
		    p->refresh_mhz % 1000, p->dotclock_khz);
		printf("  transcoder %s, DDI %c, mode %u, %u lanes at %u kHz, "
		    "%u bpc\n", p->trans == XI_TRANS_EDP ? "eDP" : "A-C",
		    'A' + p->port, p->mode, p->lanes, p->link_khz, p->bpc);
		printf("  plane ctl 0x%08x, %ux%u, stride %u, ggtt 0x%08x\n",
		    p->plane_ctl, p->plane_w, p->plane_h, p->stride, p->ggtt);
		printf("  takeover: %s\n", why != NULL ? why : "possible");
	}
	/*
	 * The GGTT's entries behind the firmware's picture and the driver's
	 * GPU area: compared before and after a suspend, they say whether S3
	 * keeps the GGTT.
	 */
	if (bm.pbm_bar_length >= 0x1000000) {
		const struct { const char *what; uint32_t at, pages; } r[] = {
			{ "picture", st.pipe[0].ggtt, (st.pipe[0].stride *
			    st.pipe[0].plane_h + 4095) / 4096 },
			{ "GPU", 0x30000000u, 4096 },
		};
		unsigned k, n;

		for (k = 0; k < 2; k++) {
			const volatile uint32_t *pte = (const volatile uint32_t *)
			    (mmio + 0x800000 + (size_t)(r[k].at / 4096) * 8);
			uint32_t sum = 0, used = 0;

			if (r[k].pages == 0 || r[k].at / 4096 + r[k].pages >
			    0x800000 / 8)
				continue;
			for (n = 0; n < r[k].pages * 2; n++)
				sum = sum * 31 + pte[n];
			for (n = 0; n < r[k].pages; n++)
				used += pte[n * 2] & 1;
			printf("ggtt %s 0x%08x: %u pages, %u mapped, first "
			    "0x%08x%08x, sum 0x%08x\n", r[k].what, r[k].at,
			    r[k].pages, used, pte[1], pte[0], sum);
		}
	}
	printf("registers:\n");
	for (i = 0; i < nseen; i++)
		printf("  0x%05x 0x%08x\n", seen[i].reg, seen[i].val);
	return (0);
}
