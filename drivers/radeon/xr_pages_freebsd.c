/*
 * xdrm_radeon_pages — FreeBSD module: see xr_pages.h.
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The FreeBSD-X Project
 *
 * It drives nothing and writes no register of the card; of its configuration
 * only the bus mastering bit, when asked. The pages come from bus_dma with
 * the card's own tag, so that their addresses are the card's and not the
 * CPU's where the two differ.
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/bus.h>
#include <sys/conf.h>
#include <sys/kernel.h>
#include <sys/lock.h>
#include <sys/malloc.h>
#include <sys/module.h>
#include <sys/proc.h>
#include <sys/rwlock.h>
#include <sys/sx.h>

#include <vm/vm.h>
#include <vm/pmap.h>
#include <vm/vm_object.h>
#include <vm/vm_page.h>
#include <vm/vm_pager.h>

#include <machine/bus.h>

#include <dev/pci/pcireg.h>
#include <dev/pci/pcivar.h>

#include "xr_pages.h"

CTASSERT(XRP_PAGE == PAGE_SIZE);

static MALLOC_DEFINE(M_XRP, "xr_pages", "pages lent for the Radeon's page table");

/* The pages of one XRP_ALLOC: held by the open file and by each mapping. */
struct xrp_set {
	u_int refs;
	device_t gpu;
	bus_dma_tag_t tag;
	unsigned count;
	void **va;
	bus_dmamap_t *map;
	uint64_t *bus;
	bool master_was, master_set;	/* as found; changed by us */
	bool clean;
};

struct xrp_open {
	struct xrp_set *set;
};

struct xrp_mapping {
	struct xrp_set *set;
	struct cdev *dev;
};

static struct sx xrp_lock;
SX_SYSINIT(xrp_lock, &xrp_lock, "xr_pages");
static u_int xrp_sets;			/* alive: no unload meanwhile */
static struct cdev *xrp_dev;

static bool
master_on(device_t gpu)
{

	return ((pci_read_config(gpu, PCIR_COMMAND, 2) &
	    PCIM_CMD_BUSMASTEREN) != 0);
}

static void
xrp_loaded(void *arg, bus_dma_segment_t *segs, int nseg, int error)
{

	*(uint64_t *)arg = error == 0 && nseg == 1 ? segs[0].ds_addr : ~0ull;
}

/* Give back the first n pages and the rest of it. */
static void
xrp_free(struct xrp_set *set, unsigned n)
{
	unsigned i;

	for (i = 0; i < n; i++) {
		bus_dmamap_unload(set->tag, set->map[i]);
		bus_dmamem_free(set->tag, set->va[i], set->map[i]);
	}
	if (set->tag != NULL)
		bus_dma_tag_destroy(set->tag);
	free(set->va, M_XRP);
	free(set->map, M_XRP);
	free(set->bus, M_XRP);
	free(set, M_XRP);
}

static void
xrp_drop(struct xrp_set *set)
{

	sx_xlock(&xrp_lock);
	if (--set->refs != 0) {
		sx_xunlock(&xrp_lock);
		return;
	}
	if (set->clean) {
		if (set->master_set && !set->master_was)
			pci_disable_busmaster(set->gpu);
		xrp_free(set, set->count);
	} else {
		/*
		 * Nobody said the card forgot them: it may write to them at
		 * any time from now. It is kept from memory, and they are
		 * nobody else's until the machine restarts.
		 */
		pci_disable_busmaster(set->gpu);
		device_printf(set->gpu, "xr_pages: %u pages not given back "
		    "(the card was not told to forget them); its bus "
		    "mastering is off\n", set->count);
	}
	xrp_sets--;
	sx_xunlock(&xrp_lock);
}

static int
xrp_alloc(struct xrp_open *o, const struct xrp_alloc *a)
{
	struct xrp_set *set;
	device_t gpu;
	unsigned i;
	int error;

	if (a->count == 0 || a->count > XRP_MAX)
		return (EINVAL);
	gpu = pci_find_dbsf(a->domain, a->bus, a->slot, a->func);
	if (gpu == NULL || pci_get_vendor(gpu) != 0x1002 ||
	    pci_get_class(gpu) != PCIC_DISPLAY)
		return (ENODEV);
	set = malloc(sizeof(*set), M_XRP, M_WAITOK | M_ZERO);
	set->gpu = gpu;
	set->va = mallocarray(a->count, sizeof(*set->va), M_XRP,
	    M_WAITOK | M_ZERO);
	set->map = mallocarray(a->count, sizeof(*set->map), M_XRP,
	    M_WAITOK | M_ZERO);
	set->bus = mallocarray(a->count, sizeof(*set->bus), M_XRP,
	    M_WAITOK | M_ZERO);
	/* One page each, anywhere the card's 40 bits of address reach. */
	error = bus_dma_tag_create(bus_get_dma_tag(gpu), PAGE_SIZE, 0,
	    (bus_addr_t)((1ull << 40) - 1), BUS_SPACE_MAXADDR, NULL, NULL, PAGE_SIZE,
	    1, PAGE_SIZE, 0, NULL, NULL, &set->tag);
	if (error != 0) {
		set->tag = NULL;
		xrp_free(set, 0);
		return (error);
	}
	for (i = 0; i < a->count; i++) {
		error = bus_dmamem_alloc(set->tag, &set->va[i],
		    BUS_DMA_WAITOK | BUS_DMA_ZERO, &set->map[i]);
		if (error != 0)
			break;
		error = bus_dmamap_load(set->tag, set->map[i], set->va[i],
		    PAGE_SIZE, xrp_loaded, &set->bus[i], BUS_DMA_NOWAIT);
		if (error == 0 && (set->bus[i] == ~0ull ||
		    (set->bus[i] & PAGE_MASK) != 0 || set->bus[i] >> 40 != 0)) {
			bus_dmamap_unload(set->tag, set->map[i]);
			error = EFAULT;
		}
		if (error != 0) {
			bus_dmamem_free(set->tag, set->va[i], set->map[i]);
			break;
		}
	}
	if (error != 0) {
		xrp_free(set, i);
		return (error);
	}
	set->count = a->count;
	set->master_was = master_on(gpu);
	set->refs = 1;
	sx_xlock(&xrp_lock);
	if (o->set != NULL) {
		sx_xunlock(&xrp_lock);
		xrp_free(set, set->count);
		return (EBUSY);
	}
	o->set = set;
	xrp_sets++;
	sx_xunlock(&xrp_lock);
	return (0);
}

static void
xrp_closed(void *data)
{
	struct xrp_open *o = data;

	if (o->set != NULL)
		xrp_drop(o->set);
	free(o, M_XRP);
}

static int
xrp_open(struct cdev *dev, int flags, int fmt, struct thread *td)
{
	struct xrp_open *o;
	int error;

	(void)dev; (void)flags; (void)fmt; (void)td;
	o = malloc(sizeof(*o), M_XRP, M_WAITOK | M_ZERO);
	if ((error = devfs_set_cdevpriv(o, xrp_closed)) != 0)
		free(o, M_XRP);
	return (error);
}

static int
xrp_ioctl(struct cdev *dev, u_long cmd, caddr_t data, int flags,
    struct thread *td)
{
	struct xrp_open *o;
	struct xrp_set *set;
	const struct xrp_bus *b;
	int error;

	(void)dev; (void)flags; (void)td;
	if ((error = devfs_get_cdevpriv((void **)&o)) != 0)
		return (error);
	if (cmd == XRP_ALLOC)
		return (xrp_alloc(o, (const struct xrp_alloc *)data));
	sx_xlock(&xrp_lock);
	set = o->set;
	if (set == NULL)
		error = ENXIO;
	else switch (cmd) {
	case XRP_BUS:
		b = (const struct xrp_bus *)data;
		error = b->count != set->count ? EINVAL : copyout(set->bus,
		    b->bus, set->count * sizeof(*set->bus));
		break;
	case XRP_MASTER:
		if (*(const int *)data != 0) {
			/* (No longer forgotten, whatever was said before.) */
			set->clean = false;
			if (!master_on(set->gpu)) {
				pci_enable_busmaster(set->gpu);
				set->master_set = true;
			}
		} else if (set->master_set && !set->master_was) {
			pci_disable_busmaster(set->gpu);
			set->master_set = false;
		}
		break;
	case XRP_CLEAN:
		set->clean = true;
		break;
	default:
		error = ENOTTY;
	}
	sx_xunlock(&xrp_lock);
	return (error);
}

static int
xrp_pg_ctor(void *handle, vm_ooffset_t size, vm_prot_t prot,
    vm_ooffset_t foff, struct ucred *cred, u_short *color)
{
	struct xrp_mapping *m = handle;

	(void)size; (void)prot; (void)foff; (void)cred;
	if (color != NULL)
		*color = 0;
	dev_ref(m->dev);
	return (0);
}

static void
xrp_pg_dtor(void *handle)
{
	struct xrp_mapping *m = handle;
	struct cdev *dev = m->dev;

	xrp_drop(m->set);
	free(m, M_XRP);
	dev_rel(dev);
}

/* (As netmap(4) shows its buffers: a made-up page for the one that's ours.) */
static int
xrp_pg_fault(vm_object_t object, vm_ooffset_t offset, int prot,
    vm_page_t *mres)
{
	struct xrp_mapping *m = object->handle;
	vm_paddr_t paddr;
	vm_page_t page;

	(void)prot;
	if (offset < 0 || OFF_TO_IDX(offset) >= m->set->count)
		return (VM_PAGER_FAIL);
	paddr = pmap_kextract((vm_offset_t)m->set->va[OFF_TO_IDX(offset)]);
	if (((*mres)->flags & PG_FICTITIOUS) != 0) {
		page = *mres;
		vm_page_updatefake(page, paddr, object->memattr);
	} else {
		VM_OBJECT_WUNLOCK(object);
		page = vm_page_getfake(paddr, object->memattr);
		VM_OBJECT_WLOCK(object);
		vm_page_replace(page, object, (*mres)->pindex, *mres);
		*mres = page;
	}
	vm_page_valid(page);
	return (VM_PAGER_OK);
}

static struct cdev_pager_ops xrp_pager_ops = {
	.cdev_pg_ctor = xrp_pg_ctor,
	.cdev_pg_dtor = xrp_pg_dtor,
	.cdev_pg_fault = xrp_pg_fault,
};

static int
xrp_mmap_single(struct cdev *dev, vm_ooffset_t *foff, vm_size_t size,
    vm_object_t *objp, int prot)
{
	struct xrp_open *o;
	struct xrp_mapping *m;
	struct xrp_set *set;
	int error;

	if ((error = devfs_get_cdevpriv((void **)&o)) != 0)
		return (error);
	sx_xlock(&xrp_lock);
	set = o->set;
	if (set == NULL || *foff != 0 || size == 0 ||
	    size > (vm_size_t)set->count * PAGE_SIZE) {
		sx_xunlock(&xrp_lock);
		return (EINVAL);
	}
	set->refs++;
	sx_xunlock(&xrp_lock);
	m = malloc(sizeof(*m), M_XRP, M_WAITOK | M_ZERO);
	m->set = set;
	m->dev = dev;
	*objp = cdev_pager_allocate(m, OBJT_DEVICE, &xrp_pager_ops, size, prot,
	    0, curthread->td_ucred);
	if (*objp == NULL) {
		free(m, M_XRP);
		xrp_drop(set);
		return (EINVAL);
	}
	return (0);
}

static struct cdevsw xrp_cdevsw = {
	.d_version = D_VERSION,
	.d_name = "xr_pages",
	.d_open = xrp_open,
	.d_ioctl = xrp_ioctl,
	.d_mmap_single = xrp_mmap_single,
};

static int
xrp_modevent(module_t mod, int what, void *arg)
{

	(void)mod; (void)arg;
	switch (what) {
	case MOD_LOAD:
		xrp_dev = make_dev(&xrp_cdevsw, 0, UID_ROOT, GID_WHEEL, 0600,
		    "xr_pages");
		return (0);
	case MOD_UNLOAD:
		sx_xlock(&xrp_lock);
		if (xrp_sets != 0) {
			sx_xunlock(&xrp_lock);
			return (EBUSY);
		}
		sx_xunlock(&xrp_lock);
		destroy_dev(xrp_dev);
		return (0);
	default:
		return (EOPNOTSUPP);
	}
}

static moduledata_t xrp_mod = { "xdrm_radeon_pages", xrp_modevent, NULL };
DECLARE_MODULE(xdrm_radeon_pages, xrp_mod, SI_SUB_DRIVERS, SI_ORDER_ANY);
MODULE_DEPEND(xdrm_radeon_pages, pci, 1, 1, 1);
MODULE_VERSION(xdrm_radeon_pages, 1);
