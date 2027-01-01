/*
 * xdrm_radeon — the 3D engine, for userland: the radeon driver's ioctls.
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The FreeBSD-X Project
 *
 * Buffers, as Mesa's r600 driver uses them on a card without an address space
 * for each program. What a program asks for ("video memory", "the machine's")
 * is only a wish, as with Linux: the driver puts a buffer where it can be.
 *
 * One that a program maps, passes on or shows on the screen stays in the
 * machine's memory from then on: nothing moves under a mapping. Mesa maps
 * what it fills or reads with the CPU; what it draws to and most textures it
 * fills by copying from another, and those are the ones for video memory.
 *
 * Commands: a program's are copied to memory only the kernel has, looked
 * through there (xr_cs.c), and run by the engine in the order they came, each
 * after some that take away what those before left. A "job" keeps its buffers
 * until it is done, which a thread waits for. Jobs have numbers
 * (dev->gpu_queued, gpu_done), by which the core has the screen wait.
 *
 * Locks: whoever gives the engine a job holds gpu->lock throughout, taken
 * before dev->lock. All else, moves too, is under dev->lock, which is dropped
 * to wait for jobs: the desktop is not to stop for a program's drawing.
 */
#include "xr_gem.h"

#include "xr_cs.h"
#include "xr_dma.h"

#include <drm/radeon_drm.h>

#define PAGE		4096ull
#define DOMAINS		(RADEON_GEM_DOMAIN_CPU | RADEON_GEM_DOMAIN_GTT | \
			    RADEON_GEM_DOMAIN_VRAM)
#define ALIGN_MAX	(1ull << 20)

/* Jobs asked for and not done, at most; the commands of one, in words (Mesa's
 * are 16384 at most, Terakan's 32768: with less, its larger frames were
 * turned away). Those for the copy engine are Mesa's only. */
#define JOBS		16u
#define JOB_WORDS	32768u
#define COPY_JOB_WORDS	16384u
#define JOB_BUFS	8192u
/* Where in the kernel's own memory for commands. */
#define AT_JOB(n)	((uint64_t)(n) * JOB_WORDS * 4)
#define AT_CLEAN	AT_JOB(JOBS)		/* after another program */
#define AT_CLEAN_FEW	(AT_CLEAN + XR_CS_CLEAN_MAX * 4)
/* The copy engine's ring: room for its largest job twice over (as large as
 * Linux lets this ring be at most). */
#define AT_COPIES	AT_JOB(JOBS + 1)
#define COPIES_WORDS	(2 * COPY_JOB_WORDS)
#define COMMANDS_BYTES	AT_JOB(JOBS + 2)
/* One that takes longer hangs. A program is refused after so many. */
#define CG_CLKPIN_CNTL	0x0660u
#define  MUX_TCLK_TO_XCLK	(1u << 8)
#define  XTALIN_DIVIDE		(1u << 9)
#define TCLK		1000u		/* the bus's 100 MHz by 10, in 10 kHz */
#define MC_ARB_RAMCFG	0x2760u		/* its low 2 bits: the banks */
#define RLC_GPU_CLOCK_COUNT_LSB		0x3f38u
#define RLC_GPU_CLOCK_COUNT_MSB		0x3f3cu
#define RLC_CAPTURE_GPU_CLOCK_COUNT	0x3f40u
#define HANG_MS		5000u
#define COPIES_HANG_MS	1000u		/* (waited for with the lock held) */
#define HANGS_MAX	3u
#define REFUSED_LOGGED	20u

/* The only card this driver knows: a Turks (Linux: max_tile_pipes 4,
 * max_backends 2, and what GB_ADDR_CONFIG makes 256). */
static struct xr_cs_card turks = { 4, 256, 2, false };

void
xr_gem_let_compute(bool on)
{

	turks.compute = on;
}

/* A program's open file. */
struct client {
	unsigned hangs;
};

/* For the log, when the card is refused an access: whose the last jobs were,
 * and whose the buffers let go last. */
#define XR_WHO		24
#define XR_WHOS		6
struct whose {
	uint64_t at, size;		/* a buffer's place on the card */
	uint32_t seq;			/* a job's signal; the last when let go */
	bool all;			/* a job: every resource was cleared before it */
	char who[XR_WHO];
};

struct job {
	STAILQ_ENTRY(job) link;
	struct client *cl;		/* NULL: gone */
	uint64_t number;
	uint32_t seq;			/* its "done" signal */
	uint32_t n;
	char who[XR_WHO];		/* the program that gave it */
	struct xdrm_gem *gems[];
};

struct gpu {
	struct xr_mem mem;
	struct xdrm_device *dev;
	struct xdrm_lock *lock;
	struct xdrm_worker *worker;
	STAILQ_HEAD(, job) jobs;	/* the engine's */
	bool waiting;			/* the thread does, without the lock */
	bool asleep;
	unsigned refused;
	/* Memory for commands: made with the first job. */
	struct xdrm_mem *commands_mem;
	uint32_t *commands;
	struct xr_buf commands_buf;
	uint32_t clean_words, clean_few_words;
	struct xr_dma copies;		/* the copy engine */
	/* What was so at the last job: if it still is, what that left behind
	 * is this program's own. */
	struct client *last;
	uint32_t last_freed;
	struct whose jobs_by[XR_WHOS], gone[XR_WHOS];	/* rings */
	uint32_t slot_seq[JOBS], slot_words[JOBS];	/* the jobs' commands kept */
	unsigned jobs_n, gone_n;
	unsigned last_resets;
	unsigned resets_seen;		/* jobs_done()'s */
	uint64_t first, end;		/* of video memory, for buffers */
	unsigned bus_bits;
	uint32_t device;		/* its PCI number */
	uint32_t xclk;			/* its counter's clock, in 10 kHz */
	uint32_t tiling;		/* RADEON_INFO_TILING_CONFIG's word */
};

struct buffer {
	struct xr_buf b;
	uint32_t domain;		/* asked for */
	uint32_t uses[XR_CS_USES];	/* what jobs named it for; b.uses */
	char who[XR_WHO];		/* the program that first used it */
};
_Static_assert(XR_CS_USES == XR_MEM_USES, "one list of uses");

static struct gpu *
gpu_of(struct xdrm_device *dev)
{

	return (dev->gpu_priv);
}

struct xr_mem *
xr_gem_mem(struct xdrm_device *dev)
{

	return (&gpu_of(dev)->mem);
}

/* The driver's part of a buffer. Made when first needed: a "dumb" one has
 * none until a program draws with it. */
static struct buffer *
part_of(struct xdrm_gem *g)
{
	struct buffer *p = g->gpu_priv;

	if (p != NULL)
		return (p);
	p = xdrm_zalloc(sizeof(*p));
	if (p == NULL)
		return (NULL);
	p->b.size = g->size;
	p->b.align = PAGE;
	p->b.pages = xdrm_gem_mem(g);
	p->b.at_home = g->wc;		/* (the CPU's, by its kind) */
	p->b.uses = p->uses;
	p->domain = RADEON_GEM_DOMAIN_GTT;
	xdrm_whoami(p->who, sizeof(p->who));
	g->gpu_priv = p;
	return (p);
}

unsigned
xr_gem_refused(struct xdrm_device *dev)
{

	return (gpu_of(dev)->refused);
}

struct xr_buf *
xr_gem_buf(struct xdrm_gem *g)
{
	struct buffer *p = part_of(g);

	return (p != NULL ? &p->b : NULL);
}

int
xr_gem_place(struct xdrm_gem *g, bool card, uint64_t *at)
{
	struct buffer *p = part_of(g);

	if (p == NULL)
		return (ENOMEM);
	return (xr_mem_place(&gpu_of(g->dev)->mem, &p->b, card, at));
}

/* ── What the core asks ──────────────────────────────────────────────── */

static void
gem_free(struct xdrm_gem *g)
{
	struct buffer *p = g->gpu_priv;
	struct gpu *gpu = gpu_of(g->dev);
	struct whose *w;

	if (p->b.card.size != 0 || p->b.home.size != 0) {
		const struct xr_run *run = p->b.card.size != 0 ? &p->b.card :
		    &p->b.home;

		w = &gpu->gone[gpu->gone_n++ % XR_WHOS];
		w->at = run->at;
		w->size = run->size;
		w->seq = gpu->mem.gt->seq;
		memcpy(w->who, p->who, sizeof(w->who));
	}
	xr_mem_forget(&gpu->mem, &p->b);
	g->gpu_priv = NULL;
	xdrm_free(p);
}

static int
gem_home(struct xdrm_gem *g)
{
	struct buffer *p = part_of(g);
	int error;

	if (p == NULL)
		return (ENOMEM);
	if (p->b.at_home)
		return (0);
	/* (Not waited for if it is home already: the CPU and the card may
	 * share it, and programs wait by WAIT_IDLE.) */
	if (p->b.on_card &&
	    (error = xr_mem_bring_home(&gpu_of(g->dev)->mem, &p->b)) != 0)
		return (error);
	p->b.at_home = true;
	return (0);
}

static void
gem_scanout(struct xdrm_file *f, struct xdrm_gem *g)
{

	(void)f;		/* (it is home, and memory is coherent) */
	g->scanout = true;
}

static void
gem_file_close(struct xdrm_file *f)
{
	void **priv = xdrm_file_gpu_priv(f);
	struct gpu *gpu = gpu_of(xdrm_file_device(f));
	struct client *cl = *priv;
	struct job *j;

	if (cl == NULL)
		return;
	STAILQ_FOREACH(j, &gpu->jobs, link)	/* (they are run to the end) */
		if (j->cl == cl)
			j->cl = NULL;
	if (gpu->last == cl)
		gpu->last = NULL;
	*priv = NULL;
	xdrm_free(cl);
}

static void
gem_handle_close(struct xdrm_file *f, struct xdrm_gem *g)
{

	(void)f;
	(void)g;
}

static void
gem_destroy(struct xdrm_device *dev)
{
	struct gpu *gpu = gpu_of(dev);
	struct xdrm_gem *g;

	xdrm_worker_destroy(gpu->worker);	/* (it ends what there is) */
	xdrm_lock_lock(dev->lock);
	xr_dma_stop(&gpu->copies);	/* (its ring is memory given back below) */
	xr_mem_forget(&gpu->mem, &gpu->commands_buf);
	/* What is still shown outlives the engine. */
	LIST_FOREACH(g, &dev->gems, link)
		if (g->gpu_priv != NULL)
			gem_free(g);
	dev->gpu = NULL;
	dev->gpu_priv = NULL;
	xdrm_lock_unlock(dev->lock);
	if (gpu->commands_mem != NULL)
		xdrm_mem_free(gpu->commands_mem);
	xdrm_lock_destroy(gpu->lock);
	xdrm_free(gpu);
}

/* ── Jobs ────────────────────────────────────────────────────────────── */

/* Those done let go of their buffers, and who waits for them goes on. With
 * the engine off for good, all are. */
/* Where the commands still kept (the last jobs') name a place: as a buffer's or
 * a target's address (the word itself), or as a texture's (in units of 256
 * bytes). With the words around, to see as what. */
static void
named_in_commands(const struct gpu *gpu, const char *what, uint64_t at,
    uint64_t size)
{
	unsigned i, k, hits = 0;

	for (k = 0; k < JOBS && hits < 8; k++) {
		const uint32_t *cw = gpu->commands + AT_JOB(k) / 4;

		for (i = 0; i < gpu->slot_words[k] && hits < 8; i++) {
			const uint64_t v = cw[i];
			const bool plain = v >= at && v < at + size;
			const bool tex = (v << 8) >= at && (v << 8) < at + size;

			if (!plain && !tex)
				continue;
			hits++;
			xdrm_log("radeon:   %s, in job %u's commands, word %u: "
			    "0x%08x (%s); before it 0x%08x 0x%08x 0x%08x "
			    "0x%08x, after 0x%08x 0x%08x 0x%08x 0x%08x 0x%08x "
			    "0x%08x\n", what, gpu->slot_seq[k], i, cw[i],
			    plain ? "an address" : "a texture's",
			    i >= 4 ? cw[i - 4] : 0, i >= 3 ? cw[i - 3] : 0,
			    i >= 2 ? cw[i - 2] : 0, i >= 1 ? cw[i - 1] : 0,
			    cw[i + 1], cw[i + 2], cw[i + 3], cw[i + 4],
			    cw[i + 5], cw[i + 6]);
		}
	}
	xdrm_log("radeon:   %s: named %u times in the kept commands%s\n", what,
	    hits, hits >= 8 ? " (or more)" : "");
}

static void
jobs_done(struct gpu *gpu)
{
	struct xr_gt *gt = gpu->mem.gt;
	struct buffer *p;
	struct job *j;
	uint32_t i, page, refused;

	/* The card was kept from memory that is not there for it: by a job
	 * since the last look, or what one left set. The page table held, but
	 * the picture is not what was meant. */
	if (gt->on && (refused = xr_gart_refused_new(&gt->table, &page)) != 0 &&
	    gt->refusals++ < REFUSED_LOGGED) {
		uint64_t at = 0, size = 0, was = 0, was_size = 0;
		uint32_t was_seq = 0;
		const uint32_t *for_what;

		(void)xr_mem_near(&gpu->mem, (uint64_t)page << 12, &at, &size);
		(void)xr_mem_was(&gpu->mem, (uint64_t)page << 12, &was,
		    &was_size, &was_seq);
		xdrm_log("radeon: the page table refused the card an access: "
		    "status 0x%x, page 0x%x (job %u was the last given; the "
		    "buffer bound at or before it now: 0x%jx, of 0x%jx "
		    "bytes; the last let go there: 0x%jx, of 0x%jx bytes, "
		    "after job %u)\n", refused, page, gt->seq, (uintmax_t)at,
		    (uintmax_t)size, (uintmax_t)was, (uintmax_t)was_size,
		    was_seq);
		/* What jobs had named that one for, the newest first: a
		 * register, 0x8000_0000 with a packet, 0x4000_0000 with a
		 * resource's kind (xr_cs.h). */
		for_what = xr_mem_was_uses(&gpu->mem, (uint64_t)page << 12);
		if (for_what != NULL)
			xdrm_log("radeon: that buffer had been named for: "
			    "0x%x 0x%x 0x%x 0x%x\n", for_what[0], for_what[1],
			    for_what[2], for_what[3]);
		for (i = 0; i < XR_WHOS && i < gpu->jobs_n; i++) {
			const struct whose *w = &gpu->jobs_by[(gpu->jobs_n -
			    1 - i) % XR_WHOS];

			xdrm_log("radeon:   job %u was %s's%s%s\n", w->seq,
			    w->who, w->all ? ", after a full clean" : "",
			    xr_gt_done(gt, w->seq) ? "" : " (not done yet)");
		}
		{
			uint64_t up = 0, up_size = 0;

			if (xr_mem_above(&gpu->mem, (uint64_t)page << 12, &up,
			    &up_size)) {
				xdrm_log("radeon:   the next placed above that "
				    "page: 0x%jx, of 0x%jx bytes (%ju pages "
				    "above)\n", (uintmax_t)up,
				    (uintmax_t)up_size,
				    (uintmax_t)((up >> 12) - page));
				/* What is it to the programs? */
				if ((up >> 12) - page <= 2)
					named_in_commands(gpu, "the one above",
					    up, up_size);
			}
		}
		/* Do the commands still kept name that buffer's place? */
		if (was_size != 0)
			named_in_commands(gpu, "the one let go", was,
			    was_size);
		for (i = 0; i < XR_WHOS && i < gpu->gone_n; i++) {
			const struct whose *w = &gpu->gone[(gpu->gone_n - 1 -
			    i) % XR_WHOS];

			xdrm_log("radeon:   let go: 0x%jx, of 0x%jx bytes, %s's"
			    ", at job %u%s\n", (uintmax_t)w->at,
			    (uintmax_t)w->size, w->who, w->seq,
			    ((uint64_t)page << 12) >= w->at && ((uint64_t)page
			    << 12) < w->at + w->size ? "  <- the page is in "
			    "this one" : "");
		}
	}
	/* It was reset: the job it hung at is the first not done then. (If
	 * that was a move, nobody's.) */
	if (gt->resets != gpu->resets_seen) {
		gpu->resets_seen = gt->resets;
		STAILQ_FOREACH(j, &gpu->jobs, link)
			if (j->seq == gt->hung_after + 1 && j->cl != NULL)
				j->cl->hangs++;
	}
	while ((j = STAILQ_FIRST(&gpu->jobs)) != NULL && (!gt->on ||
	    xr_gt_done(gt, j->seq))) {
		STAILQ_REMOVE_HEAD(&gpu->jobs, link);
		gpu->dev->gpu_done = j->number;
		for (i = 0; i < j->n; i++) {
			/* (Signals are counted in 32 bits: one from long ago
			 * would look like one to come.) */
			p = j->gems[i]->gpu_priv;
			if (p != NULL && p->b.was_used && p->b.used == j->seq)
				p->b.was_used = false;
			xdrm_gem_put(j->gems[i]);
		}
		xdrm_free(j);
		xdrm_wakeup(&gpu->dev->syncobjs);
	}
}

/* The thread. */
static void
wait_for_jobs(void *arg)
{
	struct gpu *gpu = arg;
	struct xr_gt *gt = gpu->mem.gt;
	struct job *j;
	uint32_t seq;
	int error;

	xdrm_lock_lock(gpu->dev->lock);
	for (;;) {
		jobs_done(gpu);
		j = STAILQ_FIRST(&gpu->jobs);
		if (j == NULL)
			break;
		seq = j->seq;
		gpu->waiting = true;
		xdrm_lock_unlock(gpu->dev->lock);
		error = xr_gt_wait(gt, seq, HANG_MS);
		xdrm_lock_lock(gpu->dev->lock);
		gpu->waiting = false;
		/* (Meanwhile someone else may have found that it hangs.) */
		if (error == 0 || !gt->on || xr_gt_done(gt, seq))
			continue;
		(void)xr_gt_recover(gt);	/* (then all count as done) */
	}
	xdrm_wakeup(&gpu->dev->syncobjs);	/* (xr_gem_suspend()) */
	xdrm_lock_unlock(gpu->dev->lock);
}

/* The memory for commands, and in it those that clean up. */
static int
commands_make(struct gpu *gpu)
{
	void *kva = NULL;
	uint32_t n, sq[XR_CS_SQ_WORDS];

	if (gpu->commands_mem != NULL)
		return (0);
	gpu->commands_mem = xdrm_mem_alloc(COMMANDS_BYTES, false, &kva);
	if (gpu->commands_mem == NULL)
		return (ENOMEM);
	gpu->commands = kva;
	gpu->commands_buf.size = COMMANDS_BYTES;
	gpu->commands_buf.align = PAGE;
	gpu->commands_buf.pages = gpu->commands_mem;
	gpu->commands_buf.at_home = true;
	xr_cp_sq_defaults(sq);
	n = xr_cs_clean(gpu->commands + AT_CLEAN / 4, true, sq);
	for (; n % 8 != 0; n++)
		gpu->commands[AT_CLEAN / 4 + n] = XR_CS_FILLER;
	gpu->clean_words = n;
	n = xr_cs_clean(gpu->commands + AT_CLEAN_FEW / 4, false, NULL);
	for (; n % 8 != 0; n++)
		gpu->commands[AT_CLEAN_FEW / 4 + n] = XR_CS_FILLER;
	gpu->clean_few_words = n;
	return (0);
}

/* What a program handed in. */
struct request {
	struct drm_radeon_cs_chunk ib, relocs;
	bool copies;			/* for the copy engine */
};

static int
request_read(const struct drm_radeon_cs *cs, struct request *q)
{
	struct drm_radeon_cs_chunk c;
	uint32_t flags[2] = { 0, RADEON_CS_RING_GFX };
	uint64_t at;
	uint32_t i;
	int error;

	memset(q, 0, sizeof(*q));
	if (cs->num_chunks == 0 || cs->num_chunks > 8)
		return (EINVAL);
	for (i = 0; i < cs->num_chunks; i++) {
		error = xdrm_copyin(cs->chunks + i * sizeof(at), &at,
		    sizeof(at));
		if (error == 0)
			error = xdrm_copyin(at, &c, sizeof(c));
		if (error != 0)
			return (error);
		switch (c.chunk_id) {
		case RADEON_CHUNK_ID_IB:
			q->ib = c;
			break;
		case RADEON_CHUNK_ID_RELOCS:
			q->relocs = c;
			break;
		case RADEON_CHUNK_ID_FLAGS:
			if (c.length_dw == 0)
				return (EINVAL);
			error = xdrm_copyin(c.chunk_data, flags,
			    c.length_dw == 1 ? 4 : 8);
			if (error != 0)
				return (error);
			break;
		default:
			return (EINVAL);
		}
	}
	/* The layout of pictures is the one in the commands (as Mesa asks);
	 * and there is one engine for drawing and for computing. */
	q->copies = flags[1] == RADEON_CS_RING_DMA;
	if (q->ib.length_dw > (q->copies ? COPY_JOB_WORDS : JOB_WORDS)) {
		/* (Nothing a checked program does: said once.) */
		static bool said;

		if (!said)
			xdrm_log("radeon: a job of %u words is more than the "
			    "%u taken\n", q->ib.length_dw, q->copies ?
			    COPY_JOB_WORDS : JOB_WORDS);
		said = true;
		return (EINVAL);
	}
	if (q->ib.length_dw == 0 ||
	    q->relocs.length_dw % 4 != 0 ||
	    q->relocs.length_dw / 4 > JOB_BUFS ||
	    (!q->copies && (flags[0] & RADEON_CS_KEEP_TILING_FLAGS) == 0) ||
	    (flags[0] & RADEON_CS_USE_VM) != 0 ||
	    (flags[1] != RADEON_CS_RING_GFX &&
	    flags[1] != RADEON_CS_RING_COMPUTE && !q->copies))
		return (EINVAL);
	return (0);
}

static bool
wants_card(const struct drm_radeon_cs_reloc *r)
{

	return (((r->write_domain != 0 ? r->write_domain : r->read_domains) &
	    RADEON_GEM_DOMAIN_VRAM) != 0);
}

/* The job's buffers, by their handles; and whether one is to be moved. */
static int
job_buffers(struct xdrm_file *f, struct job *j,
    const struct drm_radeon_cs_reloc *relocs, uint32_t n, bool *moves)
{
	struct buffer *p;
	uint32_t i;

	*moves = false;
	for (i = 0; i < n; i++) {
		if (((relocs[i].read_domains | relocs[i].write_domain) &
		    RADEON_GEM_DOMAIN_CPU) != 0)
			return (EINVAL);
		j->gems[i] = xdrm_gem_lookup(f, relocs[i].handle);
		if (j->gems[i] == NULL)
			return (ENOENT);
		j->n = i + 1;
		if ((p = part_of(j->gems[i])) == NULL)
			return (ENOMEM);
		if (wants_card(&relocs[i]) && !p->b.at_home && !p->b.on_card)
			*moves = true;
	}
	return (0);
}

/* dev->lock is held, and not dropped in here: what is placed stays so until
 * the engine has been told. */
static int
job_run(struct gpu *gpu, struct client *cl, struct job *j,
    const struct drm_radeon_cs_reloc *relocs, struct xr_cs_buf *bufs,
    uint32_t words)
{
	struct xr_mem *m = &gpu->mem;
	const uint64_t slot = AT_JOB(gpu->dev->gpu_queued % JOBS);
	uint32_t *w = gpu->commands + slot / 4;
	struct xr_cs_why why;
	uint64_t commands;
	uint32_t i, freed;
	bool all;
	int error;

	if (!m->gt->on)
		return (EIO);
	xr_mem_begin(m);
	error = xr_mem_place(m, &gpu->commands_buf, false, &commands);
	for (i = 0; error == 0 && i < j->n; i++) {
		bufs[i].size = j->gems[i]->size;
		error = xr_gem_place(j->gems[i], wants_card(&relocs[i]),
		    &bufs[i].at);
		/* (Placed, it has its part.) */
		bufs[i].uses = error == 0 ?
		    ((struct buffer *)j->gems[i]->gpu_priv)->uses : NULL;
	}
	if (error != 0)
		return (error);
	if (!xr_cs_check(w, words, bufs, j->n, &turks, &why)) {
		/* (Not every time: any program can have it do this.) */
		if (gpu->refused++ < REFUSED_LOGGED)
			xdrm_log("radeon: a program's commands refused: %s, "
			    "at word %u (0x%x), in command 0x%02x\n", why.what,
			    why.word, why.value, why.op);
		return (EINVAL);
	}
	for (; words % 8 != 0; words++)
		w[words] = XR_CS_FILLER;
	error = xr_gt_room(m->gt, 2 * XR_CP_COMMANDS_WORDS);
	if (error != 0)		/* (not seen: the ring is large) */
		return (EIO);
	freed = m->table.freed + m->vram.freed;
	all = gpu->last != cl || gpu->last_freed != freed ||
	    gpu->last_resets != m->gt->resets;
	xr_cp_put_commands(&m->gt->cp, commands + (all ? AT_CLEAN :
	    AT_CLEAN_FEW), all ? gpu->clean_words : gpu->clean_few_words);
	xr_cp_put_commands(&m->gt->cp, commands + slot, words);
	j->seq = xr_gt_fence(m->gt);
	j->number = ++gpu->dev->gpu_queued;
	j->cl = cl;
	xdrm_whoami(j->who, sizeof(j->who));
	gpu->jobs_by[gpu->jobs_n % XR_WHOS].seq = j->seq;
	gpu->slot_seq[slot / AT_JOB(1)] = j->seq;
	gpu->slot_words[slot / AT_JOB(1)] = words;
	gpu->jobs_by[gpu->jobs_n % XR_WHOS].all = all;
	memcpy(gpu->jobs_by[gpu->jobs_n++ % XR_WHOS].who, j->who, sizeof(j->who));
	gpu->last = cl;
	gpu->last_freed = freed;
	gpu->last_resets = m->gt->resets;
	xr_mem_used(m, &gpu->commands_buf, j->seq);
	for (i = 0; i < j->n; i++) {
		xr_mem_used(m, xr_gem_buf(j->gems[i]), j->seq);
		j->gems[i]->last_batch = j->number;
	}
	STAILQ_INSERT_TAIL(&gpu->jobs, j, link);
	xdrm_worker_kick(gpu->worker);
	return (0);
}

/*
 * A job for the copy engine, run here and now: the 3D engine has done all it
 * was given, and nothing is given to either until this is done. So the two
 * need no order kept between them. dev->lock is held, and not dropped.
 */
static int
copies_run(struct gpu *gpu, struct client *cl, struct job *j,
    const struct drm_radeon_cs_reloc *relocs, struct xr_cs_buf *bufs,
    uint32_t *w, uint32_t words)
{
	struct xr_mem *m = &gpu->mem;
	struct xr_cs_why why;
	uint64_t commands;
	uint32_t i;
	int error;

	if (!m->gt->on)
		return (EIO);
	xr_mem_begin(m);
	error = xr_mem_place(m, &gpu->commands_buf, false, &commands);
	for (i = 0; error == 0 && i < j->n; i++) {
		bufs[i].size = j->gems[i]->size;
		error = xr_gem_place(j->gems[i], wants_card(&relocs[i]),
		    &bufs[i].at);
		/* (Placed, it has its part.) */
		bufs[i].uses = error == 0 ?
		    ((struct buffer *)j->gems[i]->gpu_priv)->uses : NULL;
	}
	if (error != 0)
		return (error);
	if (!xr_dma_check(w, words, bufs, j->n, &turks, &why)) {
		if (gpu->refused++ < REFUSED_LOGGED)
			xdrm_log("radeon: a program's copies refused: %s, "
			    "at word %u (0x%x)\n", why.what, why.word, why.value);
		return (EINVAL);
	}
	if (!gpu->copies.on || gpu->copies.at != commands + AT_COPIES) {
		xr_dma_stop(&gpu->copies);
		gpu->copies.hw = &m->gt->hw;
		gpu->copies.ring = gpu->commands + AT_COPIES / 4;
		gpu->copies.at = commands + AT_COPIES;
		gpu->copies.words = COPIES_WORDS;
		xr_dma_start(&gpu->copies);
	}
	if (xr_dma_run(&gpu->copies, w, words, COPIES_HANG_MS) != 0) {
		cl->hangs++;
		xdrm_log("radeon: the copy engine hung on a program's copies, "
		    "and was reset\n");
		return (EIO);
	}
	return (0);
}

static int
ioctl_cs(struct xdrm_file *f, void *data)
{
	const struct drm_radeon_cs *cs = data;
	struct xdrm_device *dev = xdrm_file_device(f);
	struct gpu *gpu = gpu_of(dev);
	struct client *cl = *xdrm_file_gpu_priv(f);
	struct drm_radeon_cs_reloc *relocs = NULL;
	struct xr_cs_buf *bufs = NULL;
	struct job *j = NULL;
	struct request q;
	uint32_t *copies = NULL;
	uint32_t i, n;
	bool moves;
	int error;

	if ((error = request_read(cs, &q)) != 0)
		return (error);
	if (cl == NULL) {
		if ((cl = xdrm_zalloc(sizeof(*cl))) == NULL)
			return (ENOMEM);
		*xdrm_file_gpu_priv(f) = cl;
	}
	n = q.relocs.length_dw / 4;
	j = xdrm_zalloc(sizeof(*j) + n * sizeof(j->gems[0]));
	/* (One more: none is not a size.) */
	relocs = xdrm_zalloc((n + 1) * sizeof(*relocs));
	bufs = xdrm_zalloc((n + 1) * sizeof(*bufs));
	if (q.copies)
		copies = xdrm_zalloc(q.ib.length_dw * sizeof(*copies));
	if (j == NULL || relocs == NULL || bufs == NULL ||
	    (q.copies && copies == NULL))
		error = ENOMEM;
	else if (n != 0)
		error = xdrm_copyin(q.relocs.chunk_data, relocs,
		    n * sizeof(*relocs));

	xdrm_lock_unlock(dev->lock);
	xdrm_lock_lock(gpu->lock);
	xdrm_lock_lock(dev->lock);
	while (error == 0 && gpu->asleep) {
		xdrm_lock_unlock(gpu->lock);
		error = xdrm_sleep(&gpu->asleep, dev->lock, 0, true);
		xdrm_lock_unlock(dev->lock);
		xdrm_lock_lock(gpu->lock);
		xdrm_lock_lock(dev->lock);
	}
	jobs_done(gpu);
	if (error == 0 && (cl->hangs >= HANGS_MAX || !gpu->mem.gt->on))
		error = EIO;
	if (error == 0)
		error = commands_make(gpu);
	if (error == 0)
		error = job_buffers(f, j, relocs, n, &moves);
	/* Its place among the commands is free once so many are done. A move
	 * comes after all jobs there are, and dev->lock is held for it: they
	 * are waited for here, where it isn't. */
	if (error == 0 && dev->gpu_queued >= JOBS && !q.copies)
		error = xdrm_gpu_wait(dev, dev->gpu_queued + 1 - JOBS, 0, true);
	if (error == 0 && (moves || q.copies))
		error = xdrm_gpu_wait(dev, dev->gpu_queued, 0, true);
	if (error == 0 && q.copies)
		error = xdrm_copyin(q.ib.chunk_data, copies,
		    q.ib.length_dw * 4);
	else if (error == 0)
		error = xdrm_copyin(q.ib.chunk_data, gpu->commands +
		    AT_JOB(dev->gpu_queued % JOBS) / 4, q.ib.length_dw * 4);
	if (error == 0 && q.copies)
		error = copies_run(gpu, cl, j, relocs, bufs, copies,
		    q.ib.length_dw);
	else if (error == 0)
		error = job_run(gpu, cl, j, relocs, bufs, q.ib.length_dw);
	/* (A job of copies is over; one of the 3D engine's keeps its.) */
	if ((error != 0 || q.copies) && j != NULL) {
		for (i = 0; i < j->n; i++)
			xdrm_gem_put(j->gems[i]);
		xdrm_free(j);
	}
	xdrm_lock_unlock(gpu->lock);
	xdrm_free(relocs);
	xdrm_free(bufs);
	xdrm_free(copies);
	return (error);
}

/* ── The ioctls ──────────────────────────────────────────────────────── */

static int
ioctl_info(struct xdrm_file *f, void *data)
{
	struct drm_radeon_gem_info *r = data;
	const struct xr_mem *m = xr_gem_mem(xdrm_file_device(f));

	r->vram_size = r->vram_visible = m->vram.end - m->vram.start;
	r->gart_size = m->table.end - m->table.start;
	return (0);
}

/* Registers a program may read (Linux: evergreen_get_allowed_info_register):
 * what the engine is busy with, for a load meter. */
static bool
info_register(uint32_t reg)
{

	return (reg == 0x8010 || reg == 0x8014 || reg == 0x8018 ||
	    reg == 0x0e50 || reg == 0x0ec4 || reg == 0xd034);
}

/*
 * What Mesa asks about the card, answered as Linux's radeon_info_ioctl does
 * for a Turks. What is not for this card, or not known here (the engine's
 * speed, the temperature, a second address space, video decoding), is EINVAL, which Mesa
 * takes for "no".
 */
static int
ioctl_card_info(struct xdrm_file *f, void *data)
{
	const struct drm_radeon_info *r = data;
	struct gpu *gpu = gpu_of(xdrm_file_device(f));
	const struct xr_mem *m = &gpu->mem;
	const struct xr_engine_hw *hw = &m->gt->hw;
	const bool on = m->gt->on && !gpu->asleep;
	uint64_t v = 0;
	uint32_t in = 0;
	size_t size = sizeof(uint32_t);
	int error;

	if (r->request == RADEON_INFO_RING_WORKING ||
	    r->request == RADEON_INFO_READ_REG) {
		error = xdrm_copyin(r->value, &in, sizeof(in));
		if (error != 0)
			return (error);
	}
	switch (r->request) {
	case RADEON_INFO_DEVICE_ID:
		v = gpu->device;
		break;
	case RADEON_INFO_ACCEL_WORKING:
	case RADEON_INFO_ACCEL_WORKING2:
		v = m->gt->on;
		break;
	case RADEON_INFO_TILING_CONFIG:
		v = gpu->tiling;
		break;
	case RADEON_INFO_CLOCK_CRYSTAL_FREQ:	/* kHz */
		v = gpu->xclk * 10;
		break;
	case RADEON_INFO_NUM_BACKENDS:
		v = turks.backends;
		break;
	case RADEON_INFO_NUM_TILE_PIPES:
	case RADEON_INFO_MAX_PIPES:
		v = turks.pipes;
		break;
	case RADEON_INFO_MAX_SE:
	case RADEON_INFO_FUSION_GART_WORKING:
		v = 1;
		break;
	case RADEON_INFO_BACKEND_MAP:		/* (Linux keeps none for it) */
	case RADEON_INFO_ACTIVE_CU_COUNT:
		break;
	case RADEON_INFO_RING_WORKING:
		/* The engines for video are not there. */
		if (in == RADEON_CS_RING_GFX || in == RADEON_CS_RING_COMPUTE ||
		    in == RADEON_CS_RING_DMA)
			v = on;
		else if (in != RADEON_CS_RING_UVD && in != RADEON_CS_RING_VCE)
			return (EINVAL);
		break;
	case RADEON_INFO_TIMESTAMP:
		if (!on)
			return (EBUSY);
		size = sizeof(uint64_t);
		hw->wr(hw->arg, RLC_CAPTURE_GPU_CLOCK_COUNT, 1);
		v = hw->rd(hw->arg, RLC_GPU_CLOCK_COUNT_LSB);
		v |= (uint64_t)hw->rd(hw->arg, RLC_GPU_CLOCK_COUNT_MSB) << 32;
		break;
	case RADEON_INFO_NUM_BYTES_MOVED:
		size = sizeof(uint64_t);
		v = m->moved_in + m->moved_out;
		break;
	case RADEON_INFO_VRAM_USAGE:
		size = sizeof(uint64_t);
		v = m->vram.used;
		break;
	case RADEON_INFO_GTT_USAGE:
		size = sizeof(uint64_t);
		v = m->table.used;
		break;
	case RADEON_INFO_GPU_RESET_COUNTER:
		v = m->gt->resets;
		break;
	case RADEON_INFO_READ_REG:
		if (!info_register(in))
			return (EINVAL);
		if (!on)
			return (EBUSY);
		v = hw->rd(hw->arg, in);
		break;
	default:
		return (EINVAL);
	}
	return (xdrm_copyout(&v, r->value, size));
}

static int
ioctl_create(struct xdrm_file *f, void *data)
{
	struct drm_radeon_gem_create *r = data;
	const struct xr_mem *m = xr_gem_mem(xdrm_file_device(f));
	struct xdrm_gem *g;
	struct buffer *p;
	uint64_t size;
	int error;

	if (r->size == 0 || (r->initial_domain & ~DOMAINS) != 0 ||
	    (r->alignment & (r->alignment - 1)) != 0 ||
	    r->alignment > ALIGN_MAX ||
	    (r->flags & ~(uint32_t)(RADEON_GEM_NO_BACKING_STORE |
	    RADEON_GEM_GTT_UC | RADEON_GEM_GTT_WC | RADEON_GEM_CPU_ACCESS |
	    RADEON_GEM_NO_CPU_ACCESS)) != 0)
		return (EINVAL);
	/* It must be able to pass through the page table. */
	if (r->size > m->table.end - m->table.start)
		return (ENOMEM);
	error = xdrm_gem_create(f, r->size, false, &r->handle, &size);
	if (error != 0)
		return (error);
	g = xdrm_gem_lookup(f, r->handle);
	p = part_of(g);
	if (p == NULL) {	/* (its handle goes with the file) */
		xdrm_gem_put(g);
		return (ENOMEM);
	}
	if (r->alignment > PAGE)
		p->b.align = r->alignment;
	if (r->initial_domain != 0)
		p->domain = r->initial_domain;
	r->size = size;
	xdrm_gem_put(g);
	return (0);
}

/* (Mapped at the "address" it gives, of the device. The buffer comes home
 * when it is mapped, not now.) */
static int
ioctl_mmap(struct xdrm_file *f, void *data)
{
	struct drm_radeon_gem_mmap *r = data;
	struct xdrm_gem *g = xdrm_gem_lookup(f, r->handle);

	const struct buffer *p;
	int error = 0;

	if (g == NULL)
		return (ENOENT);
	/* (Its way home is after all the jobs there are: with those done, it
	 * is short.) */
	p = g->gpu_priv;
	if (p != NULL && p->b.on_card)
		error = xdrm_gpu_wait(g->dev, g->dev->gpu_queued, 0, true);
	if (error == 0)
		r->addr_ptr = xdrm_gem_mmap_offset(g);
	xdrm_gem_put(g);
	return (error);
}

static uint32_t
domain_of(const struct xdrm_gem *g)
{
	const struct buffer *p = g->gpu_priv;

	return (p != NULL && p->b.on_card ? RADEON_GEM_DOMAIN_VRAM :
	    RADEON_GEM_DOMAIN_GTT);
}

static int
ioctl_busy(struct xdrm_file *f, void *data)
{
	struct drm_radeon_gem_busy *r = data;
	struct xdrm_gem *g = xdrm_gem_lookup(f, r->handle);
	const struct buffer *p;
	int error = 0;

	if (g == NULL)
		return (ENOENT);
	jobs_done(gpu_of(g->dev));
	p = g->gpu_priv;
	r->domain = domain_of(g);
	if (g->last_batch > g->dev->gpu_done || (p != NULL &&
	    xr_mem_busy(&gpu_of(g->dev)->mem, &p->b)))
		error = EBUSY;
	xdrm_gem_put(g);
	return (error);
}

/* An engine that hangs is reset, and then nothing uses the buffer any more:
 * so this ends well even so. */
static int
wait_idle(struct xdrm_gem *g)
{
	struct buffer *p;
	int error;

	jobs_done(gpu_of(g->dev));
	error = xdrm_gpu_wait(g->dev, g->last_batch, 0, true);
	p = g->gpu_priv;
	if (error == 0 && p != NULL)
		(void)xr_mem_wait(&gpu_of(g->dev)->mem, &p->b);
	return (error);
}

static int
ioctl_wait_idle(struct xdrm_file *f, void *data)
{
	struct drm_radeon_gem_wait_idle *r = data;
	struct xdrm_gem *g = xdrm_gem_lookup(f, r->handle);
	int error;

	if (g == NULL)
		return (ENOENT);
	error = wait_idle(g);
	xdrm_gem_put(g);
	return (error);
}

/* As Linux: only "for the CPU" means anything, and that is to wait. */
static int
ioctl_set_domain(struct xdrm_file *f, void *data)
{
	struct drm_radeon_gem_set_domain *r = data;
	struct xdrm_gem *g = xdrm_gem_lookup(f, r->handle);
	uint32_t domain = r->write_domain != 0 ? r->write_domain :
	    r->read_domains;
	int error = 0;

	if (g == NULL)
		return (ENOENT);
	if (domain == RADEON_GEM_DOMAIN_CPU)
		error = wait_idle(g);
	xdrm_gem_put(g);
	return (error);
}

/* How its picture is laid out: a note for who gets the buffer passed, and for
 * the checks of what is drawn with it. As radeon_bo_set_tiling_flags has it. */
static bool
tiling_ok(uint32_t t)
{
	const uint32_t w = t >> RADEON_TILING_EG_BANKW_SHIFT &
	    RADEON_TILING_EG_BANKW_MASK;
	const uint32_t h = t >> RADEON_TILING_EG_BANKH_SHIFT &
	    RADEON_TILING_EG_BANKH_MASK;
	const uint32_t a = t >> RADEON_TILING_EG_MACRO_TILE_ASPECT_SHIFT &
	    RADEON_TILING_EG_MACRO_TILE_ASPECT_MASK;

	/* (0 or a power of two: 1, 2, 4, 8) */
	return ((w & (w - 1)) == 0 && (h & (h - 1)) == 0 &&
	    (a & (a - 1)) == 0 &&
	    (t >> RADEON_TILING_EG_TILE_SPLIT_SHIFT &
	    RADEON_TILING_EG_TILE_SPLIT_MASK) <= 6 &&
	    (t >> RADEON_TILING_EG_STENCIL_TILE_SPLIT_SHIFT &
	    RADEON_TILING_EG_STENCIL_TILE_SPLIT_MASK) <= 6);
}

static int
ioctl_set_tiling(struct xdrm_file *f, void *data)
{
	struct drm_radeon_gem_set_tiling *r = data;
	struct xdrm_gem *g;

	if (!tiling_ok(r->tiling_flags))
		return (EINVAL);
	g = xdrm_gem_lookup(f, r->handle);
	if (g == NULL)
		return (ENOENT);
	g->tiling = r->tiling_flags;
	g->stride = r->pitch;
	xdrm_gem_put(g);
	return (0);
}

static int
ioctl_get_tiling(struct xdrm_file *f, void *data)
{
	struct drm_radeon_gem_get_tiling *r = data;
	struct xdrm_gem *g = xdrm_gem_lookup(f, r->handle);

	if (g == NULL)
		return (ENOENT);
	r->tiling_flags = g->tiling;
	r->pitch = g->stride;
	xdrm_gem_put(g);
	return (0);
}

static int
ioctl_op(struct xdrm_file *f, void *data)
{
	struct drm_radeon_gem_op *r = data;
	struct xdrm_gem *g = xdrm_gem_lookup(f, r->handle);
	struct buffer *p;
	int error = 0;

	if (g == NULL)
		return (ENOENT);
	p = part_of(g);
	if (p == NULL)
		error = ENOMEM;
	else if (r->op == RADEON_GEM_OP_GET_INITIAL_DOMAIN)
		r->value = p->domain;
	else if (r->op == RADEON_GEM_OP_SET_INITIAL_DOMAIN)
		p->domain = (uint32_t)r->value & DOMAINS;
	else
		error = EINVAL;
	xdrm_gem_put(g);
	return (error);
}

/* (Mesa takes EACCES, at its first try, for "there is such a thing".) */
static int
ioctl_userptr(struct xdrm_file *f, void *data)
{

	(void)f;
	(void)data;
	return (ENODEV);
}

#define IOCTL(c, f) { DRM_IOCTL_RADEON_##c, XDRM_IOCTL_RENDER, f, "RADEON_" #c }

static const struct xdrm_ioctl_desc gem_ioctls[] = {
	IOCTL(INFO, ioctl_card_info),
	IOCTL(GEM_INFO, ioctl_info),
	IOCTL(GEM_CREATE, ioctl_create),
	IOCTL(GEM_MMAP, ioctl_mmap),
	IOCTL(GEM_SET_DOMAIN, ioctl_set_domain),
	IOCTL(GEM_WAIT_IDLE, ioctl_wait_idle),
	IOCTL(GEM_BUSY, ioctl_busy),
	IOCTL(GEM_SET_TILING, ioctl_set_tiling),
	IOCTL(GEM_GET_TILING, ioctl_get_tiling),
	IOCTL(GEM_OP, ioctl_op),
	IOCTL(GEM_USERPTR, ioctl_userptr),
	IOCTL(CS, ioctl_cs),
};

static const struct xdrm_gpu xr_gpu = {
	.name = "radeon",
	.major = 2,
	.minor = 50,			/* what Mesa asks for */
	.ioctls = gem_ioctls,
	.nioctls = XDRM_ARRAY_SIZE(gem_ioctls),
	.file_close = gem_file_close,
	.handle_close = gem_handle_close,
	.scanout = gem_scanout,
	.gem_free = gem_free,
	.gem_home = gem_home,
	.destroy = gem_destroy,
};

static uint64_t
page_bus(void *pages, size_t i)
{

	return (xdrm_mem_paddr(pages, i));
}

int
xr_gem_attach(struct xdrm_device *dev, struct xr_gt *gt, uint64_t first,
    uint64_t end, unsigned bus_bits, const struct xr_gem_card *card)
{
	struct gpu *gpu;
	uint32_t banks, pins, xclk;

	/* The clock its counter runs on (Linux: rv770_get_xclk). Mesa
	 * divides by it. */
	pins = gt->hw.rd(gt->hw.arg, CG_CLKPIN_CNTL);
	xclk = (pins & MUX_TCLK_TO_XCLK) != 0 ? TCLK :
	    (pins & XTALIN_DIVIDE) != 0 ? card->ref_clock / 4 : card->ref_clock;
	if (xclk == 0)
		return (EINVAL);
	gpu = xdrm_zalloc(sizeof(*gpu));

	if (gpu == NULL)
		return (ENOMEM);
	gpu->dev = dev;
	STAILQ_INIT(&gpu->jobs);
	gpu->lock = xdrm_lock_create("xr gpu", true);
	if (gpu->lock != NULL)
		gpu->worker = xdrm_worker_create("xrgpu", wait_for_jobs, gpu);
	if (gpu->worker == NULL) {
		if (gpu->lock != NULL)
			xdrm_lock_destroy(gpu->lock);
		xdrm_free(gpu);
		return (ENOMEM);
	}
	gpu->first = first;
	gpu->end = end;
	gpu->bus_bits = bus_bits;
	gpu->device = card->device;
	gpu->xclk = xclk;
	/* As Linux makes it (evergreen_gpu_init): 4 tile pipes; 4, 8 or 16
	 * banks, which the memory says; group size and row size 0. */
	banks = gt->hw.rd(gt->hw.arg, MC_ARB_RAMCFG) & 3;
	gpu->tiling = 2 | (banks < 2 ? banks : 2) << 4;
	xr_mem_init(&gpu->mem, gt, first, end, page_bus);
	gpu->mem.bus_bits = bus_bits;
	dev->gpu_priv = gpu;
	dev->gpu = &xr_gpu;
	return (0);
}

int
xr_gem_suspend(struct xdrm_device *dev)
{
	struct gpu *gpu = gpu_of(dev);
	int error;

	if (dev->gpu == NULL)
		return (0);
	/* (With gpu->lock nobody adds a job; and then they see it sleeps.) */
	xdrm_lock_lock(gpu->lock);
	xdrm_lock_lock(dev->lock);
	while (!STAILQ_EMPTY(&gpu->jobs) || gpu->waiting) {
		xdrm_worker_kick(gpu->worker);
		(void)xdrm_sleep(&dev->syncobjs, dev->lock, 0, false);
	}
	gpu->asleep = true;
	xr_dma_stop(&gpu->copies);
	error = xr_mem_empty(&gpu->mem);
	xdrm_lock_unlock(dev->lock);
	xdrm_lock_unlock(gpu->lock);
	return (error);
}

void
xr_gem_resume(struct xdrm_device *dev)
{
	struct gpu *gpu = gpu_of(dev);

	if (dev->gpu == NULL)
		return;
	xdrm_lock_lock(dev->lock);
	/* (Its table may have moved. Nothing is placed: xr_gem_suspend().) */
	xr_mem_init(&gpu->mem, gpu->mem.gt, gpu->first, gpu->end, page_bus);
	gpu->mem.bus_bits = gpu->bus_bits;
	gpu->last = NULL;
	gpu->resets_seen = gpu->mem.gt->resets;
	gpu->asleep = false;
	xdrm_wakeup(&gpu->asleep);
	xdrm_lock_unlock(dev->lock);
}
