/*
 * xdrm — FreeBSD-X's DRM framework.
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The FreeBSD-X Project
 *
 * The framework's object model and the interface between the core and the
 * drivers. It follows Linux's DRM: the same userspace ABI (contrib/drm, so
 * libdrm and every DRM client work unchanged) and the same model of mode
 * objects and atomic state, written natively for FreeBSD.
 *
 * Locking:
 *   dev->lock (sleep lock)  every mode object, atomic state, framebuffer,
 *                           blob, GEM object and per-file table; held for
 *                           the whole of each ioctl.
 *   dev->event_lock (spin)  vblank counters, pending flips, every file's
 *                           event queue; taken from the vblank timer.
 *   Order: lock → event_lock.
 */
#ifndef XDRM_H
#define XDRM_H

#include "xdrm/xdrm_os.h"
#include <drm/drm.h>
#include <drm/drm_mode.h>
#include <drm/drm_fourcc.h>

#ifdef __cplusplus
extern "C" {
#endif

#define XDRM_MAX_CRTCS		8
#define XDRM_MAX_PLANES		32
#define XDRM_MAX_ENCODERS	16
#define XDRM_MAX_CONNECTORS	16
#define XDRM_MAX_OBJ_PROPS	24
#define XDRM_MAX_MODES		64
#define XDRM_MAX_BLOB_SIZE	(256 * 1024)
#define XDRM_EVENT_SPACE	4096	/* bytes of undelivered events per file */

#define XDRM_ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))

/* Connector status and subpixel order (libdrm's drmModeConnection/
 * drmModeSubPixel values; the kernel headers have no names for them). */
#define XDRM_CONNECTED		1
#define XDRM_DISCONNECTED	2
#define XDRM_UNKNOWNCONNECTION	3
#define XDRM_SUBPIXEL_UNKNOWN	1

struct xdrm_device;
struct xdrm_file;
struct xdrm_crtc;
struct xdrm_plane;
struct xdrm_connector;
struct xdrm_atomic_state;

/* ── Mode objects ─────────────────────────────────────────────────────── */

struct xdrm_property;

struct xdrm_object {
	uint32_t id;			/* 0 until registered */
	uint32_t type;			/* DRM_MODE_OBJECT_* */
	uint32_t nprops;
	struct xdrm_property *props[XDRM_MAX_OBJ_PROPS];
	uint64_t values[XDRM_MAX_OBJ_PROPS];	/* non-atomic property values */
};

struct xdrm_prop_enum {
	uint64_t value;
	char name[DRM_PROP_NAME_LEN];
};

struct xdrm_property {
	struct xdrm_object base;
	uint32_t flags;			/* DRM_MODE_PROP_* (incl. extended type) */
	char name[DRM_PROP_NAME_LEN];
	uint64_t min, max;		/* RANGE; SIGNED_RANGE as int64 bits */
	uint32_t object_type;		/* OBJECT */
	uint32_t nenums;
	struct xdrm_prop_enum *enums;	/* ENUM, BITMASK */
};

struct xdrm_blob {
	struct xdrm_object base;
	int refcount;
	struct xdrm_file *owner;	/* created by userspace; NULL: kernel */
	LIST_ENTRY(xdrm_blob) file_link;
	size_t length;
	uint8_t data[];
};

/* ── GEM objects and framebuffers ─────────────────────────────────────── */

struct xdrm_gem {
	struct xdrm_device *dev;
	int refcount;			/* handles + framebuffers + lookups */
	size_t size;			/* page multiple */
	struct xdrm_mem *mem;
	void *kva;
	uint64_t id;
	uint64_t mmap_offset;		/* 0 until asked for */
	bool wc;			/* write-combining, not cached */
	bool scanout;			/* cached, but not by the GPU: what it
					 * draws is for the display */
	uint32_t tiling, stride;	/* a note for userland (the GPU's) */
	LIST_ENTRY(xdrm_gem) link;	/* dev->gems */
	uint64_t last_batch;		/* that uses it */
	void *gpu_priv;			/* the GPU driver's; gem_free frees it */
};

struct xdrm_framebuffer {
	struct xdrm_object base;
	int refcount;
	struct xdrm_file *owner;	/* NULL: internal (legacy cursor) */
	LIST_ENTRY(xdrm_framebuffer) file_link;
	uint32_t width, height, format;
	uint64_t modifier;
	uint32_t flags;			/* DRM_MODE_FB_* given by userspace */
	unsigned nplanes;
	uint32_t pitches[4], offsets[4];
	struct xdrm_gem *gem[4];
};

/* Bytes per pixel of a single-plane RGB format; 0 if not one we know. */
unsigned xdrm_format_cpp(uint32_t fourcc);

/* ── Atomic state ─────────────────────────────────────────────────────── */

struct xdrm_rect { int32_t x1, y1, x2, y2; };	/* x2/y2 exclusive */

struct xdrm_plane_state {
	struct xdrm_plane *plane;
	struct xdrm_crtc *crtc;
	struct xdrm_framebuffer *fb;
	int32_t crtc_x, crtc_y;
	uint32_t crtc_w, crtc_h;
	uint32_t src_x, src_y, src_w, src_h;	/* 16.16 fixed point */
	struct xdrm_blob *damage;		/* FB_DAMAGE_CLIPS (drm_mode_rect[]) */
	int32_t hotspot_x, hotspot_y;
	/* computed by the core check: */
	bool visible;
	struct xdrm_rect dst;			/* clipped to the CRTC */
	struct xdrm_rect src;			/* 16.16, matching dst */
};

struct xdrm_crtc_state {
	struct xdrm_crtc *crtc;
	bool enable;			/* has a mode */
	bool active;
	struct xdrm_blob *mode_blob;	/* MODE_ID */
	struct drm_mode_modeinfo mode;	/* valid if enable */
	uint32_t plane_mask;		/* computed: planes on this CRTC */
	uint32_t connector_mask;	/* computed: connectors on this CRTC */
	/* computed for the commit: */
	bool mode_changed, active_changed, connectors_changed, planes_changed;
};

struct xdrm_connector_state {
	struct xdrm_connector *connector;
	struct xdrm_crtc *crtc;
	uint32_t dpms;			/* legacy DRM_MODE_DPMS_* */
};

struct xdrm_pending_event;

struct xdrm_atomic_state {
	struct xdrm_device *dev;
	struct xdrm_file *file;		/* NULL: kernel-initiated */
	uint32_t flags;			/* DRM_MODE_ATOMIC_* / PAGE_FLIP_* */
	bool allow_modeset;
	bool legacy_cursor;		/* async cursor update, no flip tracking */
	bool committed;			/* objects now point at the new states */
	/* new state of each object in the update (NULL: untouched), and the
	 * state it replaces once committed: */
	struct xdrm_crtc_state *crtcs[XDRM_MAX_CRTCS], *old_crtcs[XDRM_MAX_CRTCS];
	struct xdrm_plane_state *planes[XDRM_MAX_PLANES], *old_planes[XDRM_MAX_PLANES];
	struct xdrm_connector_state *conns[XDRM_MAX_CONNECTORS],
	    *old_conns[XDRM_MAX_CONNECTORS];
	struct xdrm_pending_event *events[XDRM_MAX_CRTCS];
	uint64_t user_data;
	unsigned pending_crtcs;		/* flips still running (event_lock) */
	TAILQ_ENTRY(xdrm_atomic_state) cleanup_link;
};

/* ── CRTCs, planes, encoders, connectors ──────────────────────────────── */

struct xdrm_vblank {
	bool on;			/* counting (CRTC active) */
	uint64_t period_ns;
	uint64_t epoch_ns;		/* time of vblank number `base` */
	uint64_t base;
	bool flip_pending;
	uint64_t flip_seq;		/* completes at this vblank */
	uint64_t last_ts;		/* time of `base` while off */
	uint64_t retry_ns;		/* hardware was not there yet: when to look again */
	struct xdrm_atomic_state *flip_state;	/* freed when it completes */
	TAILQ_HEAD(, xdrm_pending_event) waiting;	/* by target sequence */
};

struct xdrm_crtc {
	struct xdrm_object base;
	unsigned index;
	struct xdrm_crtc_state *state;
	struct xdrm_plane *primary, *cursor;
	uint32_t gamma_size;
	int32_t cursor_x, cursor_y;	/* legacy cursor position */
	struct xdrm_vblank vbl;
	void *priv;
};

struct xdrm_plane {
	struct xdrm_object base;
	unsigned index;
	uint32_t type;			/* DRM_PLANE_TYPE_* */
	uint32_t possible_crtcs;
	const uint32_t *formats;
	unsigned nformats;
	/* Layouts besides linear, which every plane takes, for every format. */
	const uint64_t *modifiers;
	unsigned nmodifiers;
	uint32_t max_w, max_h;		/* cursor planes: largest image */
	struct xdrm_plane_state *state;
	void *priv;
};

#define DRM_PLANE_TYPE_OVERLAY	0
#define DRM_PLANE_TYPE_PRIMARY	1
#define DRM_PLANE_TYPE_CURSOR	2

struct xdrm_encoder {
	struct xdrm_object base;
	unsigned index;
	uint32_t type;			/* DRM_MODE_ENCODER_* */
	uint32_t possible_crtcs;
	uint32_t possible_clones;
};

struct xdrm_connector {
	struct xdrm_object base;
	unsigned index;
	uint32_t type, type_id;		/* DRM_MODE_CONNECTOR_*, 1-based */
	uint32_t status;		/* XDRM_CONNECTED / ... */
	uint32_t mm_width, mm_height;
	uint32_t subpixel;
	uint32_t possible_encoders;	/* mask of encoder indexes */
	unsigned nmodes;
	struct drm_mode_modeinfo modes[XDRM_MAX_MODES];
	struct xdrm_blob *edid;		/* or NULL */
	struct xdrm_connector_state *state;
	void *priv;
};

/* ── A GPU's ioctls ───────────────────────────────────────────────────── */

struct xdrm_ioctl_desc {
	unsigned long cmd;
	int flags;
#define XDRM_IOCTL_MASTER	0x1	/* only the current master */
#define XDRM_IOCTL_AUTH		0x2	/* authenticated clients (or root) */
#define XDRM_IOCTL_RENDER	0x4	/* on the render node too */
#define XDRM_IOCTL_SHOWS	0x8	/* what the file drew is to be done */
	int (*fn)(struct xdrm_file *f, void *data);	/* dev->lock held */
	const char *name;
};

/* For a device that renders too. All called with dev->lock held; all but
 * destroy may drop it for a while. */
struct xdrm_gpu {
	/* What the device calls itself: the driver userland knows. */
	const char *name;
	int major, minor;
	const struct xdrm_ioctl_desc *ioctls;
	unsigned nioctls;
	void (*file_close)(struct xdrm_file *f);
	/* The file no longer has this buffer. */
	void (*handle_close)(struct xdrm_file *f, struct xdrm_gem *g);
	/* The display is to show this cached buffer: see to it that what is
	 * drawn gets to memory (and set scanout). */
	void (*scanout)(struct xdrm_file *f, struct xdrm_gem *g);
	/*
	 * Optional, for a GPU with memory of its own. gem_free: the buffer
	 * goes, its pages next (only if it has a gpu_priv; must not drop the
	 * lock). gem_home: from now on anyone may reach its pages with the
	 * CPU, for as long as it lives. 0 or errno: then nobody gets to.
	 */
	void (*gem_free)(struct xdrm_gem *g);
	int (*gem_home)(struct xdrm_gem *g);
	/* The device goes: no files, lock not held. */
	void (*destroy)(struct xdrm_device *dev);
};

/* ── Driver interface ─────────────────────────────────────────────────── */

struct xdrm_driver {
	const char *name, *desc, *date;
	int major, minor, patchlevel;

	/* Optional: refresh connector status and modes (GETCONNECTOR probe). */
	void (*probe)(struct xdrm_device *dev, struct xdrm_connector *c);
	/*
	 * Optional: ADDFB2 with a layout besides linear that a plane lists.
	 * The core has checked the format, the handle and that the pixels
	 * would fit in the buffer were it linear; the driver checks the rest
	 * (stride, the size of whole tiles). Without it only linear is taken.
	 */
	int (*fb_check)(struct xdrm_device *dev,
	    const struct drm_mode_fb_cmd2 *r, const struct xdrm_gem *g);
	/* Optional: driver checks after the core's (new states in `st`). */
	int (*atomic_check)(struct xdrm_device *dev, struct xdrm_atomic_state *st);
	/*
	 * Apply the update; cannot fail. The objects already point at the new
	 * states; st->old_* hold the replaced ones. Called with dev->lock held.
	 * A driver without its own vblank interrupt (software vblank) is done
	 * when this returns; flips then complete at the next vblank.
	 */
	void (*atomic_commit)(struct xdrm_device *dev, struct xdrm_atomic_state *st);
	/*
	 * Optional: how long ago (ns) the CRTC's last vblank began, from the
	 * hardware; UINT64_MAX if it cannot tell. Keeps the software vblank
	 * in step with the screen. Called after a commit, event_lock held.
	 */
	uint64_t (*vblank_elapsed)(struct xdrm_device *dev, struct xdrm_crtc *c);
	/*
	 * Optional: the master gave it up or is gone, or a client asked to be
	 * it (again). Not called for one that is master by opening the device:
	 * it may only be looking. dev->lock held.
	 */
	void (*master_changed)(struct xdrm_device *dev, bool there);
	/* Optional: DIRTYFB on a visible framebuffer (rects clipped by caller). */
	void (*dirty)(struct xdrm_device *dev, struct xdrm_framebuffer *fb,
	    const struct drm_clip_rect *clips, unsigned nclips);
	/*
	 * Optional, both or neither: the panel's backlight, 0 to 100 (at 0
	 * it can still be read; off is the display's business). -1 / ENXIO
	 * if it is not the driver's to change. Not called with dev->lock.
	 * Use xdrm_brightness()/xdrm_set_brightness().
	 */
	int (*brightness)(struct xdrm_device *dev);
	int (*set_brightness)(struct xdrm_device *dev, unsigned percent);
	void (*release)(struct xdrm_device *dev);
};

struct xdrm_props {
	struct xdrm_property *crtc_id, *fb_id, *src_x, *src_y, *src_w, *src_h,
	    *crtc_x, *crtc_y, *crtc_w, *crtc_h, *type, *in_formats,
	    *damage_clips, *hotspot_x, *hotspot_y;
	struct xdrm_property *active, *mode_id;
	struct xdrm_property *dpms, *edid, *link_status;
};

struct xdrm_device {
	const struct xdrm_driver *driver;
	void *priv;
	struct xdrm_lock *lock;
	struct xdrm_lock *event_lock;
	struct xdrm_timer *vbl_timer;

	/* id → object (ids start at 1) */
	struct xdrm_object **objs;
	uint32_t objs_cap;

	unsigned ncrtcs, nplanes, nencoders, nconnectors;
	struct xdrm_crtc *crtcs[XDRM_MAX_CRTCS];
	struct xdrm_plane *planes[XDRM_MAX_PLANES];
	struct xdrm_encoder *encoders[XDRM_MAX_ENCODERS];
	struct xdrm_connector *connectors[XDRM_MAX_CONNECTORS];
	unsigned nproperties;
	struct xdrm_property *properties[64];
	struct xdrm_props p;

	uint32_t min_width, min_height, max_width, max_height;
	uint32_t cursor_width, cursor_height;
	uint32_t preferred_depth;
	bool wc_buffers;		/* the display scans buffers out of memory */

	TAILQ_HEAD(, xdrm_file) files;
	unsigned nfiles;
	struct xdrm_file *master;
	uint32_t next_magic;

	const struct xdrm_gpu *gpu;	/* or NULL */
	void *gpu_priv;

	LIST_HEAD(, xdrm_gem) gems;
	uint64_t gem_bytes, gem_limit;	/* limit 0: none */
	uint64_t next_mmap_offset, next_gem_id;
	char syncobjs;			/* (its address: waiting on any) */
	/* The GPU's batches, in order: how many there were, how many are done.
	 * Who waits sleeps on syncobjs. (All 0 without a GPU.) */
	uint64_t gpu_queued, gpu_done;
	unsigned nexports;		/* files that hold something of ours */

	/* Old states of completed flips, freed at the next ioctl (event_lock). */
	TAILQ_HEAD(, xdrm_atomic_state) cleanup;

	char busid[32];			/* "pci:0000:00:02.0", or empty */
	bool registered, retired;
	void *os, *os_render;		/* os glue (cdevs) */
	void *os_sysctl;
	int minor;
};

/* Building a device (drivers, during attach; dev->lock not needed yet). */
struct xdrm_device *xdrm_device_alloc(const struct xdrm_driver *drv, void *priv);
struct xdrm_crtc *xdrm_crtc_create(struct xdrm_device *dev,
    struct xdrm_plane *primary, struct xdrm_plane *cursor);
struct xdrm_plane *xdrm_plane_create(struct xdrm_device *dev, uint32_t type,
    uint32_t possible_crtcs, const uint32_t *formats, unsigned nformats);
struct xdrm_encoder *xdrm_encoder_create(struct xdrm_device *dev, uint32_t type,
    uint32_t possible_crtcs);
struct xdrm_connector *xdrm_connector_create(struct xdrm_device *dev,
    uint32_t type, uint32_t possible_encoders);
/* A mode with all timings filled from size and refresh (no real blanking). */
void xdrm_mode_simple(struct drm_mode_modeinfo *m, uint32_t w, uint32_t h,
    uint32_t refresh);
/*
 * EDID. fix: how much of it is sound (0: none of it), made consistent if
 * some is not. name: "DEL U2720Q", for people. The others want a sound one.
 * set_edid: the connector's EDID property and size; edid NULL: it has none
 * now.
 */
size_t xdrm_edid_fix(uint8_t *edid, size_t len);
void xdrm_edid_name(const uint8_t *edid, char *buf, size_t size);
/* modes: those with all their timings in it (progressive; the televisions'
 * by number too), the one it prefers first, none twice. How many. */
unsigned xdrm_edid_modes(const uint8_t *edid, size_t len,
    struct drm_mode_modeinfo *out, unsigned max);
/* The panel's backlight, through the driver: -1 / ENXIO if there is none
 * to change; above 100 is 100. */
int xdrm_brightness(struct xdrm_device *dev);
int xdrm_set_brightness(struct xdrm_device *dev, unsigned percent);

int xdrm_connector_set_edid(struct xdrm_device *dev, struct xdrm_connector *c,
    const uint8_t *edid, size_t len);
/* Finishes object setup (properties, initial state). 0 or errno. */
int xdrm_device_init(struct xdrm_device *dev);
/* Tear down (no files may be open). */
void xdrm_device_free(struct xdrm_device *dev);

/* Kernel only: publish as /dev/dri/cardN (first free N), and renderD(128+N)
 * if it has a GPU; withdraw, once retired. */
int xdrm_device_register(struct xdrm_device *dev);
/*
 * Whether a driver has the screen. Counted when it registers and withdraws,
 * and a driver registers only once it has taken the screen over: xdrm_intel
 * and xdrm_radeon attach in that order, and fail before it if they can't.
 */
bool xdrm_has_device(void);
void xdrm_device_counted(bool registered);	/* the two above only */
/* No more files. False: it is in use, and stays as it is. */
bool xdrm_device_retire(struct xdrm_device *dev);
void xdrm_device_unregister(struct xdrm_device *dev);

/* Files (os glue: open/close/ioctl/read/poll). */
int xdrm_file_open(struct xdrm_device *dev, bool render,
    struct xdrm_file **out);
void xdrm_file_close(struct xdrm_file *f);
/*
 * One ioctl. cmd is the full ioctl command; data points at a kernel copy of
 * IOCPARM_LEN(cmd) bytes (copied in/out by the caller per the cmd's
 * direction bits).
 */
int xdrm_ioctl(struct xdrm_file *f, unsigned long cmd, void *data);
/*
 * Move whole events into buf (up to len bytes). Returns the bytes moved;
 * 0 if none are waiting. With wait, sleeps until one arrives (EINTR/
 * ERESTART on a signal; EWOULDBLOCK if nothing could ever arrive in the
 * test build).
 */
int xdrm_file_read(struct xdrm_file *f, void *buf, size_t len, bool wait,
    size_t *done);
bool xdrm_file_readable(struct xdrm_file *f);	/* event_lock held */
/* GEM object behind an mmap offset this file may map (+1 ref), or NULL. */
struct xdrm_gem *xdrm_gem_lookup_mmap(struct xdrm_file *f, uint64_t offset,
    size_t size);
void xdrm_gem_get(struct xdrm_gem *g);	/* dev->lock held */
void xdrm_gem_put(struct xdrm_gem *g);	/* dev->lock held */
struct xdrm_mem *xdrm_gem_mem(struct xdrm_gem *g);
/* For ioctls: a new buffer, the caller's reference to one (or NULL), where
 * to mmap it. dev->lock held. */
int xdrm_gem_create(struct xdrm_file *f, uint64_t size, bool wc,
    uint32_t *handle, uint64_t *real_size);
struct xdrm_gem *xdrm_gem_lookup(struct xdrm_file *f, uint32_t handle);
uint64_t xdrm_gem_mmap_offset(struct xdrm_gem *g);
struct xdrm_device *xdrm_file_device(struct xdrm_file *f);
void **xdrm_file_gpu_priv(struct xdrm_file *f);

/* Sync objects. dev->lock held. */
struct xdrm_syncobj;
struct xdrm_syncobj *xdrm_syncobj_lookup(struct xdrm_file *f,
    uint32_t handle);	/* a reference, or NULL */
void xdrm_syncobj_put(struct xdrm_syncobj *s);
/* Point 0: it as a whole, not as a timeline. done: it has happened; coming:
 * it has, or the batch that does it is queued. */
bool xdrm_syncobj_done(struct xdrm_syncobj *s, uint64_t point);
bool xdrm_syncobj_coming(struct xdrm_syncobj *s, uint64_t point);
/* It happens when that many batches are done; 0: now. */
void xdrm_syncobj_signal(struct xdrm_syncobj *s, uint64_t point,
    uint64_t batch);
/* Until that many are. deadline as for xdrm_sleep: ETIMEDOUT after it. */
int xdrm_gpu_wait(struct xdrm_device *dev, uint64_t batch,
    uint64_t deadline_ns, bool interruptible);

/* os glue data per file (selinfo etc.) */
struct xdrm_file_os;

/* Helpers for drivers. */
const struct drm_mode_rect *xdrm_plane_damage(const struct xdrm_plane_state *s,
    unsigned *n);

#ifdef __cplusplus
}
#endif

#endif /* XDRM_H */
