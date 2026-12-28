/*
 * xdrm_radeon — where buffers are: in the machine's memory, or on the card.
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The FreeBSD-X Project
 *
 * Every buffer has pages of the machine's memory for as long as it lives. The
 * card reaches them through its page table, for which they are "bound"; or it
 * has the buffer in its own memory, and then what the pages hold is out of
 * date until it is moved back. Moves are done when the call returns.
 *
 * Callers do one thing at a time, and nobody else uses the engine meanwhile.
 */
#ifndef XR_MEM_H
#define XR_MEM_H

#ifdef _KERNEL
#include <sys/param.h>
#include <sys/queue.h>
#else
#include <sys/queue.h>
#endif
#include "xr_gt.h"

#ifdef __cplusplus
extern "C" {
#endif

/* A run of a space's addresses. */
struct xr_run {
	TAILQ_ENTRY(xr_run) link;
	uint64_t at, size;		/* size 0: none */
};

struct xr_space {
	TAILQ_HEAD(xr_runs, xr_run) runs;	/* in order */
	uint64_t start, end, used;
	uint32_t freed;			/* how many runs were given back */
	/* The last given back, for the log: [freed % XR_MEM_GONE] is next. */
#define XR_MEM_GONE	64u
#define XR_MEM_USES	4u
	struct {
		uint64_t at, size;
		uint32_t seq;
		uint32_t uses[XR_MEM_USES];	/* its buffer's, as they were */
	} gone[XR_MEM_GONE];
	const uint32_t *seq;		/* the last job given, or NULL */
};

struct xr_buf {
	/* The caller's: a multiple of 4096 each, and align a power of two. */
	uint64_t size, align;
	void *pages;			/* for xr_mem.bus() */
	/* NULL, or XR_MEM_USES words about it that are kept, for the log,
	 * with where it was when it is let go. */
	const uint32_t *uses;
	/* Someone reaches its pages with the CPU, at any time: it stays there. */
	bool at_home;

	/* xr_mem.c's own; all 0 at first. */
	TAILQ_ENTRY(xr_buf) link;	/* by when it was last wanted */
	bool listed;
	struct xr_run home, card;	/* as the card counts addresses */
	bool on_card;			/* that is where its contents are */
	uint32_t used;			/* the "done" signal after its last use */
	bool was_used;
	uint32_t group;
};

struct xr_mem {
	struct xr_gt *gt;
	/* The address on the bus of its i-th page of 4096 bytes. */
	uint64_t (*bus)(void *pages, size_t i);
	unsigned bus_bits;		/* the card's: 40 */
	struct xr_space table, vram;
	TAILQ_HEAD(xr_bufs, xr_buf) bufs;	/* the longest unwanted first */
	uint32_t group;
	uint64_t moved_in, moved_out;	/* bytes */
	unsigned evicted;
};

/* The engine is on. [first, end) of video memory, from its start, is for
 * buffers. */
void xr_mem_init(struct xr_mem *m, struct xr_gt *gt, uint64_t first,
    uint64_t end, uint64_t (*bus)(void *pages, size_t i));

/* For the log: the bound run this address is in, or else the last that ends
 * at or before it. False if there is neither. */
bool xr_mem_near(const struct xr_mem *m, uint64_t addr, uint64_t *at,
    uint64_t *size);
bool xr_mem_above(const struct xr_mem *m, uint64_t addr, uint64_t *at,
    uint64_t *size);
/* And the run last given back that it was in, with the last job given
 * then. */
/* What the buffer xr_mem_was() tells of had in its `uses` when it was let go
 * (XR_MEM_USES words), or NULL where xr_mem_was() is false. */
const uint32_t *xr_mem_was_uses(const struct xr_mem *m, uint64_t addr);
bool xr_mem_was(const struct xr_mem *m, uint64_t addr, uint64_t *at,
    uint64_t *size, uint32_t *seq);

/* What is placed from here on is wanted at the same time. */
void xr_mem_begin(struct xr_mem *m);
/*
 * Have the card reach it; *at is where. On the card if asked for, there is
 * room or can be made, and it may be there; else in the machine's memory.
 * ENOMEM: it can't have all at the same time. EIO: the engine is lost.
 */
int xr_mem_place(struct xr_mem *m, struct xr_buf *b, bool card, uint64_t *at);
/* The card uses it until this signal. */
void xr_mem_used(struct xr_mem *m, struct xr_buf *b, uint32_t seq);
bool xr_mem_busy(struct xr_mem *m, const struct xr_buf *b);
/* Until the card is done with it. An engine that hangs is reset. */
int xr_mem_wait(struct xr_mem *m, struct xr_buf *b);
/* Its contents in its pages, and the card done with it. */
int xr_mem_bring_home(struct xr_mem *m, struct xr_buf *b);
/* It goes: afterwards the card doesn't know its pages. */
void xr_mem_forget(struct xr_mem *m, struct xr_buf *b);
/* Everything home, and unknown to the card: before the engine is turned off
 * or video memory is lost. */
int xr_mem_empty(struct xr_mem *m);

/*
 * A try of all this with three buffers of the caller's, of so many bytes (a
 * multiple of 4096) at cpu[]: to the card, one made to leave for another, and
 * home, with their contents looked at. Nothing else may be placed. 0; EIO if
 * a word was wrong; or why not.
 */
struct xr_mem_report {
	unsigned in_us, out_us;		/* one move */
	uint32_t wrong;			/* words */
};
int xr_mem_test(struct xr_mem *m, void *const pages[3],
    uint32_t *const cpu[3], uint64_t size, struct xr_mem_report *r);

#ifdef __cplusplus
}
#endif

#endif
