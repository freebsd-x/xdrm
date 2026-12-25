/*
 * xr_engine — try the Radeon's copy engine, once (drivers/radeon/xr_engine.c).
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The FreeBSD-X Project
 *
 *   sudo xr_engine [result-file]
 *   sudo xr_engine cp TURKS_pfp.bin TURKS_me.bin [result-file]
 *   sudo xr_engine gart TURKS_pfp.bin TURKS_me.bin [result-file]
 *   sudo xr_engine pages
 *
 * The second: the 3D engine (drivers/radeon/xr_cp.c): its command processor
 * started, a rectangle and a triangle drawn in the same 32 MB and checked.
 *
 * The third: the card's page table (drivers/radeon/xr_gart.c), with pages of
 * the system's memory lent by xdrm_radeon_pages.ko, which is to be loaded.
 * The fourth only borrows such pages and checks them: it writes nothing of
 * the card, and may run beside a driver.
 *
 * With no graphics driver loaded: the screen is the firmware's, which this
 * leaves alone. It writes only the engine's own registers and 32 MB of video
 * memory 96 MB in, and refuses if the screen's picture is there. Each line is
 * on the disk before the next step.
 *
 *   cc -Idrivers/radeon tools/xr_engine.c drivers/radeon/xr_engine.c \
 *       drivers/radeon/xr_cp.c drivers/radeon/xr_gart.c \
 *       drivers/radeon/xr_readout.c -o xr_engine
 */
#include <sys/types.h>
#include <sys/ioctl.h>
#include <sys/linker.h>
#include <sys/mman.h>
#include <sys/pciio.h>
#include <machine/specialreg.h>

#include <err.h>
#include <fcntl.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "xr_cp.h"
#include "xr_engine.h"
#include "xr_gart.h"
#include "xr_pages.h"
#include "xr_readout.h"

#define SCRATCH_AT	(96ull << 20)

static volatile uint8_t *mmio;
static int result = -1;

static uint32_t
rd(void *arg, uint32_t reg)
{

	(void)arg;
	if (reg > XR_MMIO_SIZE - 4)
		return (0xffffffffu);	/* not mapped: never touched */
	return (*(volatile uint32_t *)(void *)(mmio + reg));
}

static void
wr(void *arg, uint32_t reg, uint32_t val)
{

	(void)arg;
	if (reg > XR_MMIO_SIZE - 4)
		return;
	*(volatile uint32_t *)(void *)(mmio + reg) = val;
}

static void
delay(void *arg, unsigned us)
{

	(void)arg;
	usleep(us);
}

static uint64_t
now(void *arg)
{
	struct timespec ts;

	(void)arg;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ((uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec);
}

static void
say(void *arg, const char *line)
{

	(void)arg;
	printf("%s\n", line);
	fflush(stdout);
	if (result >= 0) {
		(void)write(result, line, strlen(line));
		(void)write(result, "\n", 1);
		(void)fsync(result);
	}
}

/* A file, whole: one of the processor's programs. */
static const uint8_t *
whole(const char *path, size_t *size)
{
	static uint8_t buf[2][8192];
	static int n;
	ssize_t got;
	int fd;

	if ((fd = open(path, O_RDONLY)) < 0)
		err(1, "%s", path);
	if ((got = read(fd, buf[n], sizeof(buf[n]))) < 0)
		err(1, "%s", path);
	close(fd);
	*size = (size_t)got;
	return (buf[n++]);
}

static void *
map(int fd, const struct pci_conf *gpu, int reg, int attr, uint64_t least)
{
	struct pci_bar_mmap bm;

	memset(&bm, 0, sizeof(bm));
	bm.pbm_sel = gpu->pc_sel;
	bm.pbm_reg = reg;
	bm.pbm_flags = PCIIO_BAR_MMAP_RW;
	bm.pbm_memattr = attr;
	if (ioctl(fd, PCIOCBARMMAP, &bm) != 0)
		err(1, "PCIOCBARMMAP 0x%x", reg);
	if (bm.pbm_bar_length < least)
		errx(1, "BAR 0x%x is too small", reg);
	return ((uint8_t *)bm.pbm_map_base + bm.pbm_bar_off);
}

/* Pages of the system's memory, from xdrm_radeon_pages.ko. */
static struct xr_gart_pages lent;
static int lender = -1;

static void
borrow(const struct pci_conf *gpu, unsigned count)
{
	static void *cpu[XRP_MAX];
	static uint64_t bus[XRP_MAX];
	struct xrp_alloc a;
	struct xrp_bus b;
	uint8_t *base;
	unsigned i;

	if ((lender = open("/dev/xr_pages", O_RDWR)) < 0)
		err(1, "/dev/xr_pages (is xdrm_radeon_pages.ko loaded?)");
	memset(&a, 0, sizeof(a));
	a.domain = gpu->pc_sel.pc_domain;
	a.bus = gpu->pc_sel.pc_bus;
	a.slot = gpu->pc_sel.pc_dev;
	a.func = gpu->pc_sel.pc_func;
	a.count = count;
	if (ioctl(lender, XRP_ALLOC, &a) != 0)
		err(1, "XRP_ALLOC");
	base = mmap(NULL, (size_t)count * XRP_PAGE, PROT_READ | PROT_WRITE,
	    MAP_SHARED, lender, 0);
	if (base == MAP_FAILED)
		err(1, "mmap of the pages");
	memset(&b, 0, sizeof(b));
	b.count = count;
	b.bus = bus;
	if (ioctl(lender, XRP_BUS, &b) != 0)
		err(1, "XRP_BUS");
	for (i = 0; i < count; i++)
		cpu[i] = base + (size_t)i * XRP_PAGE;
	lent.count = count;
	lent.cpu = cpu;
	lent.bus = bus;
}

/* Only the pages: borrowed, looked at, written, given back. */
static int
pages_only(const struct pci_conf *gpu)
{
	const unsigned count = 256;
	uint64_t low = ~0ull, high = 0;
	uint32_t *again, *w;
	char line[200];
	unsigned i, j;

	borrow(gpu, count);
	for (i = 0; i < count; i++) {
		if ((lent.bus[i] & (XRP_PAGE - 1)) != 0 || lent.bus[i] >> 40 != 0)
			errx(1, "page %u: 0x%jx is no address for the card", i,
			    (uintmax_t)lent.bus[i]);
		for (j = 0; j < i; j++)
			if (lent.bus[j] == lent.bus[i])
				errx(1, "pages %u and %u are one", j, i);
		w = lent.cpu[i];
		for (j = 0; j < XRP_PAGE / 4; j++)
			if (w[j] != 0)
				errx(1, "page %u is not empty", i);
		for (j = 0; j < XRP_PAGE / 4; j++)
			w[j] = i << 16 | j;
		if (lent.bus[i] < low)
			low = lent.bus[i];
		if (lent.bus[i] > high)
			high = lent.bus[i];
	}
	/* Mapped once more, they are the same pages. */
	again = mmap(NULL, (size_t)count * XRP_PAGE, PROT_READ, MAP_SHARED,
	    lender, 0);
	if (again == MAP_FAILED)
		err(1, "mmap, again");
	for (i = 0; i < count; i++)
		for (j = 0; j < XRP_PAGE / 4; j++)
			if (again[i * (XRP_PAGE / 4) + j] != (i << 16 | j))
				errx(1, "page %u reads back wrong at %u", i, j);
	if (ioctl(lender, XRP_CLEAN) != 0)
		err(1, "XRP_CLEAN");
	snprintf(line, sizeof(line), "PASSED: %u pages, on the card's bus from"
	    " 0x%jx to 0x%jx; the first three 0x%jx 0x%jx 0x%jx", count,
	    (uintmax_t)low, (uintmax_t)high, (uintmax_t)lent.bus[0],
	    (uintmax_t)lent.bus[1], (uintmax_t)lent.bus[2]);
	say(NULL, line);
	return (0);
}

static int
gart(const struct pci_conf *gpu, const struct xr_engine_hw *hw,
    const struct xr_cp_fw *fw)
{
	static const char *const steps[] = { "the checks", "writing the table",
	    "turning it on", "a ring in the system's memory",
	    "the card writing to the system's memory", "nothing: all passed" };
	struct xr_gart_report rep;
	char line[200];
	int error, on = 1, off = 0;

	borrow(gpu, 256);
	if (ioctl(lender, XRP_MASTER, &on) != 0)
		err(1, "XRP_MASTER");
	error = xr_gart_try(hw, fw, &lent, &rep);
	/* Only a card that has forgotten the pages gets them taken away
	 * with the rest as before: otherwise the module keeps them from
	 * everything else and the card from memory. */
	if (rep.reached == XR_GART_CHECKS || rep.restored) {
		(void)ioctl(lender, XRP_MASTER, &off);
		(void)ioctl(lender, XRP_CLEAN);
	}
	snprintf(line, sizeof(line), "%s: stopped at %s%s", error == 0 ?
	    "PASSED" : rep.reached == XR_GART_CHECKS ? "NOT TRIED" : "FAILED",
	    steps[rep.reached], rep.reached == XR_GART_CHECKS || rep.restored ?
	    "" : "; THE CARD IS NOT AS IT WAS: restart before anything else");
	say(NULL, line);
	if (rep.reached > XR_GART_CHECKS) {
		snprintf(line, sizeof(line), "system aperture set by the try: "
		    "%s; one command through the ring: %u us", rep.set_aperture
		    ? "yes" : "no", rep.word_us);
		say(NULL, line);
	}
	if (rep.reached > XR_GART_RING) {
		snprintf(line, sizeof(line), "copied out to memory: read "
		    "pointer %s (%u), register %s; other pages %s",
		    rep.wb_rptr ? "yes" : "NO", rep.rptr_copy, rep.wb_scratch ?
		    "yes" : "NO", rep.others_kept ? "untouched" : "CHANGED");
		say(NULL, line);
	}
	if (rep.fault_status != 0 || rep.fault_addr != 0) {
		snprintf(line, sizeof(line), "refused accesses: status 0x%08x,"
		    " address 0x%08x", rep.fault_status, rep.fault_addr);
		say(NULL, line);
	}
	return (error == 0 ? 0 : 1);
}

int
main(int argc, char **argv)
{
	static const char *const drivers[] = { "xdrm_radeon", "xdrm",
	    "radeonkms", "amdgpu", "i915kms" };
	static const char *const steps[] = { "the checks", "starting it",
	    "writing a word", "filling a rectangle", "copying a rectangle",
	    "a screen's picture", "nothing: all passed" };
	static struct pci_conf conf[255];
	struct pci_match_conf pat;
	struct pci_conf_io pc;
	struct xr_engine_hw hw;
	static const char *const cpsteps[] = { "the checks",
	    "loading its programs", "starting it", "writing a register",
	    "the state a drawing begins with", "drawing a rectangle",
	    "drawing a triangle", "nothing: all passed" };
	static const char *const cplayouts[] = { "none", "row after row "
	    "(linear)", "tiles, rows within a tile (1D tiled)", "tiles, blocks "
	    "of 4x2 within a tile (1D tiled)" };
	struct xr_engine_report rep;
	struct xr_cp_report cprep;
	struct xr_cp_fw fw;
	const char *out;
	bool cp, table, pages;
	struct xr_state st;
	const struct pci_conf *gpu = NULL;
	char line[200];
	uint64_t end;
	unsigned i;
	int error, fd;

	/* "cp": the 3D engine's command processor, with its two programs. */
	table = argc >= 2 && strcmp(argv[1], "gart") == 0;
	pages = argc == 2 && strcmp(argv[1], "pages") == 0;
	cp = table || (argc >= 2 && strcmp(argv[1], "cp") == 0);
	if (cp ? argc != 4 && argc != 5 : argc > 2)
		errx(1, "usage: xr_engine [result-file]\n"
		    "       xr_engine cp TURKS_pfp.bin TURKS_me.bin [result-file]\n"
		    "       xr_engine gart TURKS_pfp.bin TURKS_me.bin [result-file]\n"
		    "       xr_engine pages");
	if (pages)
		out = NULL;
	else if (cp) {
		fw.pfp = whole(argv[2], &fw.pfp_size);
		fw.me = whole(argv[3], &fw.me_size);
		out = argc == 5 ? argv[4] : NULL;
	} else
		out = argc == 2 ? argv[1] : NULL;
	for (i = 0; !pages && i < sizeof(drivers) / sizeof(drivers[0]); i++) {
		snprintf(line, sizeof(line), "%s.ko", drivers[i]);
		if (kldfind(line) >= 0)
			errx(1, "%s is loaded: this is for a card nothing "
			    "drives", drivers[i]);
	}
	if ((fd = open("/dev/pci", O_RDWR)) < 0)
		err(1, "/dev/pci (run as root)");
	if (out != NULL && (result = open(out, O_WRONLY | O_CREAT | O_APPEND,
	    0644)) < 0)
		err(1, "%s", out);
	memset(&pat, 0, sizeof(pat));
	pat.pc_vendor = 0x1002;
	pat.pc_class = 3;
	pat.flags = PCI_GETCONF_MATCH_VENDOR | PCI_GETCONF_MATCH_CLASS;
	memset(&pc, 0, sizeof(pc));
	pc.pat_buf_len = sizeof(pat);
	pc.num_patterns = 1;
	pc.patterns = &pat;
	pc.match_buf_len = sizeof(conf);
	pc.matches = conf;
	if (ioctl(fd, PCIOCGETCONF, &pc) != 0)
		err(1, "PCIOCGETCONF");
	for (i = 0; i < pc.num_matches && gpu == NULL; i++)
		if (xr_supported(conf[i].pc_vendor, conf[i].pc_device))
			gpu = &conf[i];
	if (gpu == NULL)
		errx(1, "no supported Radeon found");
	if (pages)
		return (pages_only(gpu));

	mmio = map(fd, gpu, 0x18, PAT_UNCACHEABLE, XR_MMIO_SIZE);
	memset(&hw, 0, sizeof(hw));
	hw.rd = rd;
	hw.wr = wr;
	hw.delay_us = delay;
	hw.now_ns = now;
	hw.log = say;
	hw.scratch = SCRATCH_AT;
	hw.scratch_size = XR_ENGINE_SCRATCH;
	hw.vram_size = hw.scratch + hw.scratch_size;
	hw.width = 1920;
	hw.height = 1080;

	/* Nothing the card shows may be where the try writes. */
	xr_readout(rd, NULL, &st);
	if (!st.posted)
		errx(1, "the card is off or was never set up");
	for (i = 0; i < XR_CRTCS; i++) {
		if (!st.crtc[i].active || !st.crtc[i].plane_on)
			continue;
		end = st.crtc[i].vram_off + (uint64_t)st.crtc[i].pitch * 4 *
		    (st.crtc[i].plane_y + st.crtc[i].plane_h);
		snprintf(line, sizeof(line), "screen %u: %ux%u, its picture %ju"
		    " KB into video memory, to %ju KB", i, st.crtc[i].plane_w,
		    st.crtc[i].plane_h, (uintmax_t)st.crtc[i].vram_off >> 10,
		    (uintmax_t)end >> 10);
		say(NULL, line);
		if (!st.crtc[i].in_vram || end > hw.scratch)
			errx(1, "the screen's picture is where the try would "
			    "write: nothing done");
		if (st.crtc[i].plane_w != 0 && st.crtc[i].plane_w <= 2560 &&
		    st.crtc[i].plane_h != 0 && st.crtc[i].plane_h <= 1440) {
			hw.width = st.crtc[i].plane_w;
			hw.height = st.crtc[i].plane_h;
		}
	}
	hw.vram = map(fd, gpu, 0x10, PAT_WRITE_COMBINING, hw.vram_size);

	if (table)
		return (gart(gpu, &hw, &fw));
	if (cp) {
		error = xr_cp_try(&hw, &fw, &cprep);
		snprintf(line, sizeof(line), "%s: stopped at %s%s", error == 0 ?
		    "PASSED" : cprep.reached == XR_CP_CHECKS ? "NOT TRIED" :
		    "FAILED", cpsteps[cprep.reached], cprep.reached ==
		    XR_CP_CHECKS || cprep.restored ? "" :
		    "; THE PROCESSOR'S REGISTERS ARE NOT AS THEY WERE");
		say(NULL, line);
		if (cprep.attempts >= 1) {
			snprintf(line, sizeof(line), "without the one-time "
			    "set-up of the 3D engine: %s%s",
			    cprep.plain_reached == XR_CP_DONE ? "passed" :
			    "failed at ", cprep.plain_reached == XR_CP_DONE ?
			    "" : cpsteps[cprep.plain_reached]);
			say(NULL, line);
		}
		if (cprep.attempts == 1 && cprep.plain_reached != XR_CP_DONE)
			say(NULL, "the processor did not start again after "
			    "that: nothing tried with the set-up");
		if (cprep.attempts == 2) {
			snprintf(line, sizeof(line), "with the one-time set-up"
			    ": %s%s", cprep.with_setup ? "passed" :
			    "failed at ", cprep.with_setup ? "" :
			    cpsteps[cprep.reached]);
			say(NULL, line);
		}
		if (cprep.attempts >= 1 && cprep.reached > XR_CP_STATE) {
			snprintf(line, sizeof(line), "the layout it drew right "
			    "in: %s; both drawings in %u us",
			    cplayouts[cprep.layout], cprep.draw_us);
			say(NULL, line);
		}
		return (error == 0 ? 0 : 1);
	}
	error = xr_engine_try(&hw, &rep);
	snprintf(line, sizeof(line), "%s: stopped at %s%s", error == 0 ?
	    "PASSED" : rep.reached == XR_ENGINE_CHECKS ? "NOT TRIED" : "FAILED",
	    steps[rep.reached], rep.reached == XR_ENGINE_CHECKS || rep.restored ?
	    "" : "; THE ENGINE'S REGISTERS ARE NOT AS THEY WERE");
	say(NULL, line);
	return (error == 0 ? 0 : 1);
}
