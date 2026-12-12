/*
 * xdrm_intel — the render engine: running commands on the GPU.
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The FreeBSD-X Project
 *
 * Callers do one thing at a time (they hold a lock, if there may be two).
 */
#ifndef XI_GT_H
#define XI_GT_H

#include "xi_drv.h"

#ifdef __cplusplus
extern "C" {
#endif

struct xi_gt;
struct xi_vm;		/* an address space, 48 bits */
struct xi_ctx;		/* a thread of commands, in one */

/* Wake and set up the engine; [start, end) of the GGTT is ours to use. */
int xi_gt_create(const struct xi_hw *hw, uint32_t start, uint32_t end,
    struct xi_gt **out, const char **why);
void xi_gt_destroy(struct xi_gt *gt);	/* its contexts and VMs first */

/*
 * The GPU interrupts: see to it. Was it the render engine? (Then count it, and
 * wake who sleeps in irq_wait.) Needs no lock.
 */
bool xi_gt_irq(const struct xi_hw *hw);

/*
 * Suspend: its power may go, nothing being run (the caller sees to that,
 * and runs nothing until resume). Resume: set up again, as it was. EIO:
 * it is lost.
 */
void xi_gt_suspend(struct xi_gt *gt);
int xi_gt_resume(struct xi_gt *gt);

/* It cannot be stopped: memory it was ever given must not be freed. */
bool xi_gt_lost(const struct xi_gt *gt);

struct xi_vm *xi_vm_create(struct xi_gt *gt);
void xi_vm_destroy(struct xi_vm *vm);	/* its contexts first */
/* Pages first.. of mem at va. Unmapped addresses lead to a scratch page. */
int xi_vm_map(struct xi_vm *vm, uint64_t va, struct xdrm_mem *mem,
    size_t first, size_t pages, bool cached);
void xi_vm_unmap(struct xi_vm *vm, uint64_t va, size_t pages);

struct xi_ctx *xi_ctx_create(struct xi_gt *gt, struct xi_vm *vm);
void xi_ctx_destroy(struct xi_ctx *c);
/*
 * Run the batch at va to its end. ETIMEDOUT: it did not get there, the
 * engine was reset, and the context is no more good: EIO from then on.
 */
int xi_ctx_run(struct xi_ctx *c, uint64_t va, unsigned timeout_ms);

void xi_gt_info(const struct xi_gt *gt, uint32_t *slices, uint32_t *subslices,
    unsigned *eus);
uint64_t xi_gt_timestamp(struct xi_gt *gt);
/* A line on whether it sleeps, or why not. Any time; wakes nothing. */
void xi_gt_status(struct xi_gt *gt, char *line, size_t size);
unsigned xi_gt_resets(const struct xi_gt *gt);

/* Try it all. hang: with a batch that never ends, too. Logs; 0 or errno. */
int xi_gt_selftest(struct xi_gt *gt, bool hang);

#ifdef __cplusplus
}
#endif

#endif
