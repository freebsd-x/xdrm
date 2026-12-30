/*
 * xdrm_intel — lighting an HDMI monitor.
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The FreeBSD-X Project
 */
#ifndef XI_HDMI_H
#define XI_HDMI_H

#include "xi_drv.h"

/* What a monitor's description says about HDMI. */
#define XI_ELD_MAX	84	/* the sound chip's buffer */
struct xi_hdmi_sink {
	bool hdmi;		/* false: DVI, by an adapter */
	bool range;		/* takes "full range" as it is told */
	uint8_t eld_len;	/* 0: it plays no sound */
	uint8_t eld[XI_ELD_MAX];
};
void xi_hdmi_sink(const uint8_t *edid, size_t len, struct xi_hdmi_sink *s);
/*
 * What the sound chip is told of a monitor that plays sound (ELD, version 2):
 * its name, the sounds it takes and its speakers, from its description. Its
 * length, a multiple of 4; 0 if it plays none.
 */
size_t xi_hdmi_eld(const uint8_t *edid, size_t len, uint8_t out[XI_ELD_MAX]);

#define XI_AVI_SIZE	17
/* The message that says what the picture is (AVI infoframe): its three
 * header bytes, the checksum, 13 of data. */
void xi_hdmi_avi(const struct drm_mode_modeinfo *m, bool range,
    uint8_t out[XI_AVI_SIZE]);

/* A pipe with its transcoder, a clock and a socket. */
struct xi_hdmi {
	unsigned pipe;		/* 1 or 2: B or C (A is the panel's) */
	unsigned pll;		/* 1 to 3 */
	unsigned port;		/* 1 to 3: DDI B to D */
	int level;		/* the firmware's, or -1 */
	struct xi_hdmi_sink sink;
	uint32_t aud_freq;	/* XI_AUD_FREQ as the firmware left it; 0 unknown */
};

/* NULL, or why this mode can't be. */
const char *xi_hdmi_check(const struct drm_mode_modeinfo *m);
/*
 * Power, clock, timings, port: a black picture of this mode comes out; the
 * pipe's planes are the caller's, after. NULL, or what went wrong (then all
 * of it is off again). Deep sleep has to be off before, and as long as it
 * is on. Both sleep.
 */
const char *xi_hdmi_on(const struct xi_hw *hw, const struct xi_hdmi *h,
    const struct drm_mode_modeinfo *m);
/* With a monitor that plays sound, the sound chip's part of the port is on
 * too, after the picture runs, and off before it stops. */
/* The planes are off already. False: something didn't stop in time. */
bool xi_hdmi_off(const struct xi_hw *hw, const struct xi_hdmi *h);

#endif
