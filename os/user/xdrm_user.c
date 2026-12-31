/*
 * xdrm — userspace build for tests.
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The FreeBSD-X Project
 *
 * xdrm_os.h for a single-threaded test process: a fake monotonic clock,
 * timers that fire when the clock passes them, sleeping that moves the clock
 * forward, and user pointers that are plain pointers.
 */
#include <dlfcn.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdlib.h>

#include "xdrm/xdrm_os.h"
#include "xdrm_test.h"

static uint64_t now_ns = 1000000000ull;
static bool privileged;
/* Counted from more than one thread: the compositor turns displays off on a thread of its own. */
static _Atomic long allocations;

void *
xdrm_zalloc(size_t size)
{
	void *p = calloc(1, size ? size : 1);

	if (p != NULL)
		allocations++;
	return (p);
}

void
xdrm_free(void *p)
{
	if (p != NULL) {
		allocations--;
		free(p);
	}
}

long
xdrm_test_allocations(void)
{
	return (allocations);
}

struct xdrm_lock {
	pthread_mutex_t m;
	bool held;
};

struct xdrm_lock *
xdrm_lock_create(const char *name, bool sleepable)
{
	struct xdrm_lock *l = xdrm_zalloc(sizeof(*l));

	(void)name;
	(void)sleepable;
	if (l != NULL)
		pthread_mutex_init(&l->m, NULL);
	return (l);
}

void
xdrm_lock_destroy(struct xdrm_lock *l)
{
	pthread_mutex_destroy(&l->m);
	xdrm_free(l);
}

void
xdrm_lock_lock(struct xdrm_lock *l)
{
	pthread_mutex_lock(&l->m);
	l->held = true;
}

void
xdrm_lock_unlock(struct xdrm_lock *l)
{
	l->held = false;
	pthread_mutex_unlock(&l->m);
}

void
xdrm_lock_assert_held(struct xdrm_lock *l)
{
	if (!l->held)
		abort();
}

/* ── Timers ──────────────────────────────────────────────────────────── */

struct xdrm_timer {
	void (*fn)(void *);
	void *arg;
	struct xdrm_lock *lock;
	uint64_t deadline;	/* 0: not armed */
	struct xdrm_timer *next;
};

static struct xdrm_timer *timers;

struct xdrm_timer *
xdrm_timer_create(void (*fn)(void *), void *arg, struct xdrm_lock *lock)
{
	struct xdrm_timer *t = xdrm_zalloc(sizeof(*t));

	if (t == NULL)
		return (NULL);
	t->fn = fn;
	t->arg = arg;
	t->lock = lock;
	t->next = timers;
	timers = t;
	return (t);
}

void
xdrm_timer_arm(struct xdrm_timer *t, uint64_t deadline_ns)
{
	t->deadline = deadline_ns ? deadline_ns : 1;
}

void
xdrm_timer_cancel(struct xdrm_timer *t)
{
	t->deadline = 0;
}

void
xdrm_timer_destroy(struct xdrm_timer *t)
{
	struct xdrm_timer **pp;

	for (pp = &timers; *pp != NULL; pp = &(*pp)->next)
		if (*pp == t) {
			*pp = t->next;
			break;
		}
	xdrm_free(t);
}

static uint64_t
next_deadline(void)
{
	struct xdrm_timer *t;
	uint64_t d = 0;

	for (t = timers; t != NULL; t = t->next)
		if (t->deadline != 0 && (d == 0 || t->deadline < d))
			d = t->deadline;
	return (d);
}

/* Fire every timer that is due now (none of their locks may be held). */
static bool
fire_due(void)
{
	bool fired = false, again = true;

	while (again) {
		struct xdrm_timer *t;

		again = false;
		for (t = timers; t != NULL; t = t->next) {
			if (t->deadline == 0 || t->deadline > now_ns)
				continue;
			t->deadline = 0;
			xdrm_lock_lock(t->lock);
			t->fn(t->arg);
			xdrm_lock_unlock(t->lock);
			fired = again = true;
			break;
		}
	}
	return (fired);
}

uint64_t
xdrm_now_ns(void)
{
	return (now_ns);
}

uint64_t
xdrm_test_now(void)
{
	return (now_ns);
}

void
xdrm_test_advance(uint64_t ns)
{
	uint64_t end = now_ns + ns, d;

	while ((d = next_deadline()) != 0 && d <= end) {
		if (d > now_ns)
			now_ns = d;
		(void)fire_due();
	}
	now_ns = end;
}

/* ── Workers ─────────────────────────────────────────────────────────── */

struct xdrm_worker {
	void (*fn)(void *);
	void *arg;
	bool kicked;
	struct xdrm_worker *next;
};

static struct xdrm_worker *workers;
static pthread_mutex_t worker_lock = PTHREAD_MUTEX_INITIALIZER;
static bool workers_held;

struct xdrm_worker *
xdrm_worker_create(const char *name, void (*fn)(void *), void *arg)
{
	struct xdrm_worker *w = xdrm_zalloc(sizeof(*w));

	(void)name;
	if (w == NULL)
		return (NULL);
	w->fn = fn;
	w->arg = arg;
	w->next = workers;
	workers = w;
	return (w);
}

void
xdrm_worker_kick(struct xdrm_worker *w)
{
	__atomic_store_n(&w->kicked, true, __ATOMIC_SEQ_CST);
}

static unsigned hotplugs;

void
xdrm_tell_hotplug(struct xdrm_device *dev)
{

	(void)dev;
	hotplugs++;
}

unsigned
xdrm_test_hotplugs(void)
{

	return (hotplugs);
}

/* One at a time, whichever threads call this. */
bool
xdrm_test_work(void)
{
	struct xdrm_worker *w;
	bool did = false;

	pthread_mutex_lock(&worker_lock);
	for (w = workers; w != NULL; w = w->next)
		while (__atomic_exchange_n(&w->kicked, false,
		    __ATOMIC_SEQ_CST)) {
			w->fn(w->arg);
			did = true;
		}
	pthread_mutex_unlock(&worker_lock);
	return (did);
}

void
xdrm_worker_destroy(struct xdrm_worker *w)
{
	struct xdrm_worker **pp;

	(void)xdrm_test_work();
	for (pp = &workers; *pp != w; pp = &(*pp)->next)
		;
	*pp = w->next;
	xdrm_free(w);
}

void
xdrm_test_hold_workers(bool hold)
{

	workers_held = hold;
}

void
xdrm_test_ioctl_over(void)
{

	if (!workers_held)
		(void)xdrm_test_work();
}

static void (*on_sleep)(void);
static unsigned wakeups;

unsigned
xdrm_test_wakeups(void)
{

	return (wakeups);
}

void
xdrm_test_on_sleep(void (*fn)(void))
{

	on_sleep = fn;
}

/*
 * Sleeping lets workers work, or, if there is no work, moves time on to the next timer or the deadline, whichever comes
 * first. A sleep nothing could ever end reports EWOULDBLOCK instead of
 * hanging the test.
 */
int
xdrm_sleep(void *chan, struct xdrm_lock *l, uint64_t deadline_ns,
    bool interruptible)
{
	uint64_t d = next_deadline();
	int ret;

	(void)chan;
	(void)interruptible;
	xdrm_lock_unlock(l);
	if (on_sleep != NULL) {
		void (*fn)(void) = on_sleep;

		on_sleep = NULL;
		fn();
		xdrm_lock_lock(l);
		return (0);
	}
	if (xdrm_test_work()) {
		xdrm_lock_lock(l);
		return (0);
	}
	if (d != 0 && (deadline_ns == 0 || d <= deadline_ns)) {
		if (d > now_ns)
			now_ns = d;
		(void)fire_due();
		ret = 0;
	} else if (deadline_ns != 0) {
		if (deadline_ns > now_ns)
			now_ns = deadline_ns;
		ret = EWOULDBLOCK;
	} else
		ret = EWOULDBLOCK;
	xdrm_lock_lock(l);
	return (ret);
}

void
xdrm_wakeup(void *chan)
{
	(void)chan;
	wakeups++;
}

/* ── The rest ────────────────────────────────────────────────────────── */

#ifdef XDRM_FUZZ
/*
 * Fuzzing (tests/fuzz): a user address is an offset into the fuzzer's own
 * buffer, and anything outside it faults, as copyin(9) does. A plain memcpy
 * of a made-up address would crash the harness where the kernel returns
 * EFAULT.
 */
uint8_t *xdrm_fuzz_arena;
uint64_t xdrm_fuzz_arena_len;
#endif

int
xdrm_copyin(uint64_t uptr, void *kaddr, size_t len)
{
	if (len == 0)
		return (0);
	if (uptr == 0)
		return (EFAULT);
#ifdef XDRM_FUZZ
	if (xdrm_fuzz_arena != NULL) {
		if (uptr > xdrm_fuzz_arena_len || len > xdrm_fuzz_arena_len - uptr)
			return (EFAULT);
		memcpy(kaddr, xdrm_fuzz_arena + uptr, len);
		return (0);
	}
#endif
	memcpy(kaddr, (const void *)(uintptr_t)uptr, len);
	return (0);
}

int
xdrm_copyout(const void *kaddr, uint64_t uptr, size_t len)
{
	if (len == 0)
		return (0);
	if (uptr == 0)
		return (EFAULT);
#ifdef XDRM_FUZZ
	if (xdrm_fuzz_arena != NULL) {
		if (uptr > xdrm_fuzz_arena_len || len > xdrm_fuzz_arena_len - uptr)
			return (EFAULT);
		memcpy(xdrm_fuzz_arena + uptr, kaddr, len);
		return (0);
	}
#endif
	memcpy((void *)(uintptr_t)uptr, kaddr, len);
	return (0);
}

bool
xdrm_caller_privileged(void)
{
	return (privileged);
}

void
xdrm_test_set_privileged(bool root)
{
	privileged = root;
}

struct xdrm_mem {
	void *p;
};

struct xdrm_mem *
xdrm_mem_alloc(size_t size, bool wc, void **kva)
{
	struct xdrm_mem *m = xdrm_zalloc(sizeof(*m));

	(void)wc;
	if (m == NULL)
		return (NULL);
	m->p = aligned_alloc(4096, size);
	if (m->p == NULL) {
		xdrm_free(m);
		return (NULL);
	}
	memset(m->p, 0, size);
	*kva = m->p;
	return (m);
}

uint64_t
xdrm_mem_paddr(struct xdrm_mem *m, size_t i)
{
	return ((uintptr_t)m->p + i * 4096);
}

void
xdrm_mem_free(struct xdrm_mem *m)
{
	if (m == NULL)
		return;
	free(m->p);
	xdrm_free(m);
}

static unsigned flushes;

void
xdrm_mem_flush(struct xdrm_mem *m)
{

	(void)m;
	flushes++;
}

unsigned
xdrm_test_flushes(void)
{

	return (flushes);
}

void
xdrm_os_file_notify(struct xdrm_file *f)
{
	(void)f;
}

void
xdrm_whoami(char *name, size_t size)
{
	snprintf(name, size, "test:1");
}

void
xdrm_log(const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	fputs("xdrm: ", stderr);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
}
