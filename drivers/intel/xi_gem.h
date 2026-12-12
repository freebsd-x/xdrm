/*
 * xdrm_intel — the GPU, for userland: the i915 driver's ioctls.
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The FreeBSD-X Project
 */
#ifndef XI_GEM_H
#define XI_GEM_H

#include "xi_gt.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Let dev's files use gt, which is dev's from now on (on an error it is
 * still the caller's). chip, rev: PCI's. Before the device is registered.
 */
int xi_gem_attach(struct xdrm_device *dev, struct xi_gt *gt, unsigned chip,
    unsigned rev);

/*
 * Suspend: wait for the batches asked for to be run, then suspend the GPU,
 * and take no more until resume (ioctls that would wait meanwhile). The
 * same thread is to call both. Nothing if dev has no GPU. Resume: EIO if
 * the GPU did not come back (batches then fail).
 */
void xi_gem_suspend(struct xdrm_device *dev);
int xi_gem_resume(struct xdrm_device *dev);

#ifdef __cplusplus
}
#endif

#endif
