/*
 * rtc_wake — wake the machine from sleep by its clock chip's alarm.
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The FreeBSD-X Project
 *
 *   rtc_wake show      what may wake it (the power button, the alarm)
 *   rtc_wake test      does the alarm ring at all? Awake, 3 s from now
 *   rtc_wake SECONDS   arm it to wake the machine then, 5 to 3600
 *   rtc_wake off
 *
 * As root. FreeBSD has nothing for it but efiwake, which asks the firmware.
 * Only for Intel 6-series chipsets ("Cougar Point", 2011) whose ACPI
 * registers are at 0x400: else it does nothing.
 */
#include <sys/types.h>
#include <sys/sysctl.h>
#include <machine/cpufunc.h>

#include <err.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#ifndef RTC_WAKE_TEST
#define in8(p)		inb(p)
#define out8(p, v)	outb(p, v)
#define in16(p)		inw(p)
#define out16(p, v)	outw(p, v)
#define nap(us)		usleep(us)
#endif

#define PM1_STS		0x400
#define PM1_EN		0x402
#define  PM1_BUTTON	(1u << 8)
#define  PM1_RTC	(1u << 10)

#define RTC_A		0x0a
#define  RTC_BUSY	0x80
#define RTC_B		0x0b
#define  RTC_24H	0x02
#define  RTC_BINARY	0x04
#define  RTC_ALARM	0x20
#define RTC_C		0x0c	/* what rang; reading it clears it */
#define RTC_D		0x0d	/* bits 5:0: the alarm's day, 0 any */

static uint8_t
get(unsigned reg)
{

	out8(0x70, (uint8_t)reg);
	return (in8(0x71));
}

static void
set(unsigned reg, uint8_t val)
{

	out8(0x70, (uint8_t)reg);
	out8(0x71, val);
}

static unsigned
from(uint8_t v, uint8_t b)
{

	return ((b & RTC_BINARY) ? v : (v >> 4) * 10u + (v & 15));
}

static uint8_t
to(unsigned v, uint8_t b)
{

	return ((uint8_t)((b & RTC_BINARY) ? v : v / 10 << 4 | v % 10));
}

static void
off(void)
{

	out16(PM1_EN, in16(PM1_EN) & ~PM1_RTC);
	set(RTC_B, get(RTC_B) & ~RTC_ALARM);
	(void)get(RTC_C);
	out16(PM1_STS, PM1_RTC);	/* only this bit is cleared */
}

/* Seconds since midnight by the chip, whatever its time zone; or -1. */
static int
now(uint8_t b)
{
	unsigned s, m, h, i;

	for (i = 0; i < 1000; i++) {
		if ((get(RTC_A) & RTC_BUSY) == 0) {
			s = from(get(0), b);
			m = from(get(2), b);
			h = from(get(4), b);
			if ((get(RTC_A) & RTC_BUSY) == 0 && s == from(get(0), b))
				return (h < 24 && m < 60 && s < 60 ?
				    (int)(h * 3600 + m * 60 + s) : -1);
		}
		nap(1000);
	}
	return (-1);
}

static int
arm(unsigned secs, int wake)
{
	uint8_t b = get(RTC_B);
	int t;

	off();
	if ((b & RTC_24H) == 0 || (t = now(b)) < 0)
		return (-1);
	t = (t + (int)secs) % 86400;
	set(1, to((unsigned)t % 60, b));
	set(3, to((unsigned)t / 60 % 60, b));
	set(5, to((unsigned)t / 3600, b));
	set(RTC_D, get(RTC_D) & ~0x3f);
	(void)get(RTC_C);
	set(RTC_B, get(RTC_B) | RTC_ALARM);
	if (wake)
		out16(PM1_EN, in16(PM1_EN) | PM1_RTC);
	return (t);
}

static void
show(void)
{
	uint16_t en = in16(PM1_EN);

	printf("PM1 status 0x%04x enable 0x%04x: power button %s, alarm %s\n",
	    in16(PM1_STS), en, (en & PM1_BUTTON) ? "armed" : "NOT armed",
	    (en & PM1_RTC) ? "armed" : "not armed");
	printf("clock: B 0x%02x, alarm 0x%02x:0x%02x:0x%02x\n", get(RTC_B),
	    get(5), get(3), get(1));
}

static int
test(void)
{
	int i, rang;

	/* (Not let through to the system: it has no use for it awake.) */
	if (arm(3, 0) < 0)
		return (-1);
	for (i = 0, rang = 0; i < 60 && !rang; i++) {
		nap(100000);
		rang = (in16(PM1_STS) & PM1_RTC) != 0;
	}
	off();
	return (rang ? i : 0);
}

#ifndef RTC_WAKE_TEST
int
main(int argc, char **argv)
{
	char buf[256];
	size_t len = sizeof(buf);
	const char *what = argc == 2 ? argv[1] : "";
	char *end;
	long secs = strtol(what, &end, 10);
	int r;

	if (strcmp(what, "show") != 0 && strcmp(what, "test") != 0 &&
	    strcmp(what, "off") != 0 &&
	    (*what == '\0' || *end != '\0' || secs < 5 || secs > 3600))
		errx(1, "usage: rtc_wake show | test | off | seconds (5-3600)");
	/* The registers are where we think if ACPI's timer is. */
	if (sysctlbyname("dev.isab.0.%pnpinfo", buf, &len, NULL, 0) != 0 ||
	    strstr(buf, "vendor=0x8086 device=0x1c4") == NULL)
		errx(1, "not a chipset we know");
	if (open("/dev/io", O_RDWR) < 0)
		err(1, "/dev/io");
	if ((in16(PM1_STS + 4) & 1) == 0 || in16(PM1_EN) == 0xffff)
		errx(1, "ACPI's registers are not where we know them");

	if (strcmp(what, "show") == 0)
		show();
	else if (strcmp(what, "off") == 0)
		off();
	else if (strcmp(what, "test") == 0) {
		if ((r = test()) <= 0)
			errx(1, r < 0 ? "the clock cannot be read" :
			    "the alarm did NOT ring");
		printf("the alarm rang after %d.%d s\n", r / 10, r % 10);
	} else {
		if ((r = arm((unsigned)secs, 1)) < 0)
			errx(1, "the clock cannot be read");
		printf("alarm at %02d:%02d:%02d by the clock chip\n", r / 3600,
		    r / 60 % 60, r % 60);
		show();
	}
	return (0);
}
#endif
