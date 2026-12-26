/* SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The FreeBSD-X Project */
#ifndef XR_GEM_SIM_H
#define XR_GEM_SIM_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct xr_gt;
struct xr_mem;

int gsim_attach(struct xr_gt *gt, uint64_t first, uint64_t end);
uint32_t gsim_newest(void);	/* the number of the buffer made last */
/* The card is to use it, until this "done" signal (0: not at all). */
int gsim_place(uint32_t gem, bool card, uint64_t *at, uint32_t seq);
int gsim_sleep(void);
void gsim_wake(void);
struct xr_mem *gsim_mem(void);

#ifdef __cplusplus
}
#endif

#endif
