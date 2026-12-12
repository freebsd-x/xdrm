/*
 * A simulated Gen9 render engine, for xdrm_intel's tests.
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The FreeBSD-X Project
 *
 * Loads contexts written to ELSP, walks their page tables, and runs the few
 * commands it knows. What real hardware would choke on, it counts as bad.
 */
#ifndef XI_GPU_SIM_H
#define XI_GPU_SIM_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct xi_hw;

enum { GPU_OK, GPU_ASLEEP, GPU_NO_RESET, GPU_ONLY_FULL_RESET, GPU_DEAF,
	GPU_NEVER_IDLE,
	GPU_SLOW,		/* takes 3 ms to start */
	GPU_SLOW_NO_IRQ,	/* ...and its interrupts get lost */
	GPU_LONG,		/* 30 ms */
	GPU_WAKES_LATE,		/* only answers when asked again */
	GPU_FORGETS };		/* what it was doing, in its sleep */

void gpu_reset(int mode);
void gpu_set_mode(int mode);
void gpu_power_loss(bool ggtt);	/* suspend to RAM; ggtt: that too */
void gpu_hw(struct xi_hw *hw);		/* an xi_hw that drives it */
int gpu_attach(void);	/* to the test's device */
void gpu_set_gem_limit(uint64_t bytes);
uint32_t gpu_reg(uint32_t reg);
uint32_t gpu_peek(uint32_t reg);	/* as the driver would read it */
void gpu_set_reg(uint32_t reg, uint32_t val);
void gpu_on_wait(void (*fn)(void));	/* once, when a batch is waited for */
uint64_t gpu_ggtt(uint32_t addr);	/* the entry for an address */
unsigned gpu_bad(void);
const char *gpu_bad_why(void);
unsigned gpu_denied(void);	/* things a batch may not do, and did not */
unsigned gpu_batches(void);
unsigned gpu_irqs(void);	/* that came */
unsigned gpu_waits(void);	/* for one, and delays */
/* The page table entry that a batch last stored something through. */
uint64_t gpu_store_pte(void);
const char *gpu_log(void);

#ifdef __cplusplus
}
#endif

#endif
