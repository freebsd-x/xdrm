/*
 * xdrm — libFuzzer harness for the ioctl interface (review #6).
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The FreeBSD-X Project
 *
 * Each input runs on a fresh simulated Intel device (the GPU simulator the
 * unit tests use), opened as the master node or as a render node (what an
 * app gets), and is a run of ioctls:
 *
 *   byte 0   bit 0: render node; bits 1-7: arena length / 8
 *   arena    that many bytes: "user memory". A user address in an ioctl's
 *            struct is an offset into it; anything else faults, as in the
 *            kernel (os/user/xdrm_user.c, XDRM_FUZZ).
 *   then     per ioctl: number, length, that many argument bytes
 *
 * After the run the device is destroyed and every allocation must have been
 * freed: a leak aborts, as the unit tests' leak check fails.
 *
 *   sh kernel/xdrm/tests/fuzz/run-fuzz.sh [libFuzzer args]
 */
#include <sys/types.h>
#include <sys/ioccom.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "xdrm/xdrm.h"
#include "../../os/user/xdrm_test.h"
#include "../xi_gpu_sim.h"
#include "../xi_sim.h"

#ifndef DRM_IOCTL_BASE
#define DRM_IOCTL_BASE 'd'
#endif

extern uint8_t *xdrm_fuzz_arena;
extern uint64_t xdrm_fuzz_arena_len;

enum { MAX_IOCTLS = 48 };

int
LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
	static uint8_t arena[127 * 8];
	struct xdrm_file *f = NULL;
	const char *why = NULL;
	uint8_t arg[256];
	size_t at, alen;
	long before;
	bool render;
	int n;

	if (size < 1)
		return (0);
	render = data[0] & 1;
	alen = (size_t)(data[0] >> 1) * 8;
	at = 1;
	if (alen > size - at)
		alen = size - at;
	memset(arena, 0, sizeof(arena));
	memcpy(arena, data + at, alen);
	at += alen;
	xdrm_fuzz_arena = arena;
	xdrm_fuzz_arena_len = alen;

	before = xdrm_test_allocations();
	sim_reset();
	gpu_reset(GPU_OK);
	if (sim_create(&why) != 0 || gpu_attach() != 0) {
		fprintf(stderr, "xdrm_fuzz: no device: %s\n", why ? why : "?");
		abort();
	}
	xdrm_test_set_privileged(false);
	if (xdrm_file_open(xdrm_test_device(), render, &f) != 0)
		abort();

	for (n = 0; n < MAX_IOCTLS && size - at >= 2; n++) {
		const unsigned nr = data[at], len = data[at + 1];
		unsigned long cmd;

		at += 2;
		memset(arg, 0, sizeof(arg));
		memcpy(arg, data + at, len < size - at ? len : size - at);
		at += len < size - at ? len : size - at;
		cmd = _IOC(IOC_INOUT, DRM_IOCTL_BASE, nr, len);
		(void)xdrm_ioctl(f, cmd, arg);
	}

	xdrm_test_hold_workers(false);
	xdrm_file_close(f);
	xdrm_test_destroy_device();
	if (xdrm_test_allocations() != before) {
		fprintf(stderr, "xdrm_fuzz: %ld allocation(s) not freed\n",
		    xdrm_test_allocations() - before);
		abort();
	}
	return (0);
}
