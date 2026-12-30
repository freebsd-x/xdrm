/*
 * xdrm_intel — a monitor next to the panel: the second screen.
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The FreeBSD-X Project
 */
#ifndef XI_MON_H
#define XI_MON_H

#include "xi_hdmi.h"
#include "xi_plane.h"
#include "xi_ports.h"
#include "xi_wm.h"

/* GGTT addresses of its pictures, above the GPU's; and where they end. */
#define XI_MON_BASE	0x31000000u
#define XI_MON_CUR_BASE	(XI_MON_BASE + XI_SURF_SLOTS * XI_SURF_SLOT_SIZE)
#define XI_MON_END	(XI_MON_CUR_BASE + XI_CUR_SLOTS * XI_CUR_SLOT_SIZE)

/* The least of the display buffer it can do with, blocks. */
#define XI_MON_MIN_BLOCKS 200

struct xi_mon {
	const struct xi_hw *hw;
	struct xi_ports *ports;
	struct xdrm_device *dev;
	const uint16_t *lat;		/* memory latencies */
	uint32_t blocks;		/* what it will get, at least */
	struct xdrm_crtc *crtc;		/* NULL: there is no second screen */
	struct xdrm_plane *primary, *cursor;
	/* The sockets it can be on: a connector each. */
	unsigned nconns;
	struct {
		struct xdrm_connector *conn;
		unsigned at;		/* in ports->at */
		size_t told;		/* length of the EDID it has */
	} conns[3];

	bool lit;
	bool failed;			/* the last try at this mode */
	struct xi_hdmi h;
	uint32_t aud_freq;		/* the firmware's XI_AUD_FREQ, read at the start */
	struct drm_mode_modeinfo mode;	/* the last tried */
	bool squeeze;			/* colours to 16 to 235 */
	uint32_t first, last;		/* its part of the display buffer */
	bool cursor_on, wm_set;
	uint64_t wm_mod;
	struct xi_slot surf[XI_SURF_SLOTS], cur[XI_CUR_SLOTS];
	unsigned surf_now, cur_now;
	unsigned underruns;
};

/*
 * Make the screen's objects, if there is a socket it can be on (m->hw,
 * ports, dev, lat, blocks are set). ENOMEM or 0; not yet touching anything.
 */
int xi_mon_create(struct xi_mon *m);
/* The sockets were looked at: tell the connectors. */
void xi_mon_seen(struct xi_mon *m);
/* Would this update do for it? 0 or EINVAL. */
int xi_mon_check(const struct xi_mon *m, const struct xdrm_atomic_state *st);
/* Is it to be lit, as the programs left it; and is what is lit not that? */
bool xi_mon_wanted(const struct xi_mon *m);
bool xi_mon_stale(const struct xi_mon *m);
/* The socket (ports index) of the monitor a program has switched off (DPMS),
 * or -1. */
int xi_mon_asleep_at(const struct xi_mon *m);
/* Does an update concern it? */
bool xi_mon_in(const struct xi_mon *m, const struct xdrm_atomic_state *st);

/*
 * On, black, with blocks first to last of the display buffer, which
 * nothing else uses any more. NULL or why not. Then its pictures: what the
 * update changes, or all (st NULL). Off gives the blocks back.
 */
const char *xi_mon_on(struct xi_mon *m, uint32_t first, uint32_t last);
void xi_mon_show(struct xi_mon *m, const struct xdrm_atomic_state *st);
/* Times its picture was seen to run out of data. */
unsigned xi_mon_underruns(struct xi_mon *m);
void xi_mon_off(struct xi_mon *m);
uint64_t xi_mon_vblank_elapsed(struct xi_mon *m);

#endif
