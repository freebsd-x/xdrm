/*
 * xdrm — FreeBSD-X's DRM framework.
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The FreeBSD-X Project
 *
 * Core-internal declarations shared by the files in core/.
 */
#ifndef XDRM_INTERNAL_H
#define XDRM_INTERNAL_H

#include "xdrm/xdrm.h"

struct xdrm_pending_event {
	TAILQ_ENTRY(xdrm_pending_event) link;	/* crtc wait list or file queue */
	struct xdrm_file *file;			/* NULL once the file closed */
	struct xdrm_crtc *crtc;
	uint64_t target;			/* vblank waits: deliver at this count */
	union {
		struct drm_event base;
		struct drm_event_vblank vbl;
		struct drm_event_crtc_sequence seq;
	} ev;
};

struct xdrm_file {
	struct xdrm_device *dev;
	TAILQ_ENTRY(xdrm_file) link;
	bool universal_planes, atomic, aspect_ratio, stereo, writeback;
	bool cursor_hotspot;
	bool authenticated, was_master;
	uint32_t magic;
	/* GEM handles: handles[h - 1] */
	struct xdrm_gem **handles;
	uint32_t nhandles;
	LIST_HEAD(, xdrm_framebuffer) fbs;
	LIST_HEAD(, xdrm_blob) blobs;
	/* events (dev->event_lock) */
	TAILQ_HEAD(, xdrm_pending_event) events;
	size_t event_space;
	struct xdrm_file_os *os;
	void *gpu_priv;
	bool render;			/* by the render node */
	struct xdrm_syncobj **syncobjs;	/* [handle - 1] */
	uint32_t nsyncobjs;
};

/* xdrm_mode.c */
int xdrm_object_register(struct xdrm_device *dev, struct xdrm_object *o,
    uint32_t type);
void xdrm_object_unregister(struct xdrm_device *dev, struct xdrm_object *o);
struct xdrm_object *xdrm_object_find(struct xdrm_device *dev, uint32_t id,
    uint32_t type);	/* type DRM_MODE_OBJECT_ANY: any */
void xdrm_object_attach(struct xdrm_object *o, struct xdrm_property *p,
    uint64_t init);
int xdrm_props_create(struct xdrm_device *dev);
struct xdrm_blob *xdrm_blob_create(struct xdrm_device *dev, const void *data,
    size_t len);
void xdrm_blob_get(struct xdrm_blob *b);
void xdrm_blob_put(struct xdrm_device *dev, struct xdrm_blob *b);
struct xdrm_blob *xdrm_blob_find(struct xdrm_device *dev, uint32_t id);
int xdrm_mode_validate(const struct drm_mode_modeinfo *m);
bool xdrm_mode_equal(const struct drm_mode_modeinfo *a,
    const struct drm_mode_modeinfo *b);
bool xdrm_plane_has_modifier(const struct xdrm_plane *p, uint64_t mod);
bool xdrm_modifier_known(const struct xdrm_device *dev, uint64_t mod);
int xdrm_copy_ids(uint64_t uptr, uint32_t ucount, const uint32_t *ids,
    uint32_t n);
int xdrm_prop_value_valid(struct xdrm_device *dev, struct xdrm_property *p,
    uint64_t v);

/* xdrm_fb.c */
void xdrm_fb_get(struct xdrm_framebuffer *fb);
void xdrm_fb_put(struct xdrm_device *dev, struct xdrm_framebuffer *fb);
struct xdrm_framebuffer *xdrm_fb_find(struct xdrm_device *dev, uint32_t id);
int xdrm_fb_create(struct xdrm_file *f, const struct drm_mode_fb_cmd2 *r,
    bool internal, struct xdrm_framebuffer **out);
void xdrm_fb_file_release(struct xdrm_file *f);

/* xdrm_gem.c */
int xdrm_gem_handle_create(struct xdrm_file *f, struct xdrm_gem *g,
    uint32_t *handle);
void xdrm_gem_file_release(struct xdrm_file *f);
bool xdrm_gem_home(struct xdrm_gem *g);	/* before the CPU reaches it */

/* xdrm_sync.c */
void xdrm_syncobj_file_release(struct xdrm_file *f);
int xdrm_sync_file_create(int32_t *fd);
bool xdrm_is_sync_file(int32_t fd);
int xdrm_ioctl_syncobj_create(struct xdrm_file *f, void *data);
int xdrm_ioctl_syncobj_destroy(struct xdrm_file *f, void *data);
int xdrm_ioctl_syncobj_to_fd(struct xdrm_file *f, void *data);
int xdrm_ioctl_syncobj_from_fd(struct xdrm_file *f, void *data);
int xdrm_ioctl_syncobj_wait(struct xdrm_file *f, void *data);
int xdrm_ioctl_syncobj_timeline_wait(struct xdrm_file *f, void *data);
int xdrm_ioctl_syncobj_reset(struct xdrm_file *f, void *data);
int xdrm_ioctl_syncobj_signal(struct xdrm_file *f, void *data);
int xdrm_ioctl_syncobj_timeline_signal(struct xdrm_file *f, void *data);
int xdrm_ioctl_syncobj_query(struct xdrm_file *f, void *data);
int xdrm_ioctl_syncobj_transfer(struct xdrm_file *f, void *data);
int xdrm_ioctl_prime_to_fd(struct xdrm_file *f, void *data);
int xdrm_ioctl_prime_from_fd(struct xdrm_file *f, void *data);

/* xdrm_atomic.c */
struct xdrm_atomic_state *xdrm_atomic_state_alloc(struct xdrm_device *dev,
    struct xdrm_file *f);
void xdrm_atomic_state_free(struct xdrm_atomic_state *st);
struct xdrm_crtc_state *xdrm_atomic_crtc(struct xdrm_atomic_state *st,
    struct xdrm_crtc *c);
struct xdrm_plane_state *xdrm_atomic_plane(struct xdrm_atomic_state *st,
    struct xdrm_plane *p);
struct xdrm_connector_state *xdrm_atomic_conn(struct xdrm_atomic_state *st,
    struct xdrm_connector *c);
int xdrm_atomic_set_prop(struct xdrm_atomic_state *st, struct xdrm_object *o,
    struct xdrm_property *p, uint64_t v);
uint64_t xdrm_object_prop_value(struct xdrm_device *dev, struct xdrm_object *o,
    unsigned i);
int xdrm_atomic_set_mode(struct xdrm_atomic_state *st,
    struct xdrm_crtc_state *cs, const struct drm_mode_modeinfo *m);
int xdrm_plane_set_fb(struct xdrm_device *dev, struct xdrm_plane_state *ps,
    struct xdrm_framebuffer *fb);
/* Check and commit; takes over st (frees it on any outcome). */
int xdrm_atomic_commit(struct xdrm_atomic_state *st);
struct xdrm_crtc_state *xdrm_crtc_state_dup(struct xdrm_crtc_state *s);
struct xdrm_plane_state *xdrm_plane_state_dup(struct xdrm_plane_state *s);
struct xdrm_connector_state *xdrm_conn_state_dup(struct xdrm_connector_state *s);
void xdrm_crtc_state_free(struct xdrm_device *dev, struct xdrm_crtc_state *s);
void xdrm_plane_state_free(struct xdrm_device *dev, struct xdrm_plane_state *s);
void xdrm_run_cleanup(struct xdrm_device *dev);
/* Disable every plane showing fb (legacy RMFB / close). */
int xdrm_fb_disable_users(struct xdrm_device *dev, struct xdrm_framebuffer *fb);

/* xdrm_vblank.c */
uint64_t xdrm_vblank_count(struct xdrm_crtc *c, uint64_t now, uint64_t *ts);
void xdrm_vblank_on(struct xdrm_crtc *c, const struct drm_mode_modeinfo *m);
void xdrm_vblank_off(struct xdrm_crtc *c);
struct xdrm_pending_event *xdrm_event_alloc(struct xdrm_file *f, uint32_t type,
    size_t len);	/* reserves space; NULL: ENOMEM */
void xdrm_event_cancel(struct xdrm_pending_event *e);	/* never queued */
void xdrm_event_send(struct xdrm_device *dev, struct xdrm_pending_event *e,
    uint64_t seq, uint64_t ts);	/* event_lock held */
void xdrm_vblank_rearm(struct xdrm_device *dev);	/* event_lock held */
void xdrm_vblank_timer_fn(void *arg);
void xdrm_file_events_release(struct xdrm_file *f);
/* Flip bookkeeping after a commit (event_lock not held). */
void xdrm_vblank_commit(struct xdrm_device *dev, struct xdrm_atomic_state *st);
bool xdrm_flips_pending(struct xdrm_device *dev, uint32_t crtc_mask);
int xdrm_wait_flips(struct xdrm_device *dev, uint32_t crtc_mask);
int xdrm_ioctl_wait_vblank(struct xdrm_file *f, void *data);
int xdrm_ioctl_get_sequence(struct xdrm_file *f, void *data);
int xdrm_ioctl_queue_sequence(struct xdrm_file *f, void *data);

/* xdrm_ioctl.c helpers used by other files */
static inline bool
xdrm_is_master(struct xdrm_file *f)
{
	return (f->dev->master == f);
}


#endif
