/*
 * xdrm_intel — GPU address spaces.
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The FreeBSD-X Project
 *
 * Four levels of tables of 512 entries, like the CPU's. An address that
 * nothing is mapped at leads to a scratch page, of zeros, all address spaces
 * have the one, so it cannot be written: the GPU has no way to fault that its
 * user could be told about. So there is a scratch table of
 * every level too, all of whose entries lead down to that page.
 */
#include "xi_gt_priv.h"

#define ENTRIES		512
#define PTE_ADDR	0x0000fffffffff000ull

struct table {
	struct xdrm_mem *mem;
	uint64_t *pte;
	struct table **down;	/* level > 0: ENTRIES of them */
	unsigned used;
};

struct xi_vm {
	struct xi_gt *gt;
	struct table *top;
};

static unsigned
index_at(uint64_t va, unsigned level)
{

	return ((va >> (12 + 9 * level)) & (ENTRIES - 1));
}

static struct table *
table_new(struct xi_gt *gt, unsigned level)
{
	struct table *t = xdrm_zalloc(sizeof(*t));
	unsigned i;

	if (t == NULL)
		return (NULL);
	if (level > 0)
		t->down = xdrm_zalloc(ENTRIES * sizeof(*t->down));
	t->mem = xdrm_mem_alloc(4096, false, (void **)&t->pte);
	if (t->mem == NULL || (level > 0 && t->down == NULL)) {
		if (t->mem != NULL)
			xdrm_mem_free(t->mem);
		xdrm_free(t->down);
		xdrm_free(t);
		return (NULL);
	}
	for (i = 0; i < ENTRIES; i++)
		t->pte[i] = gt->scratch_pte[level];
	return (t);
}

static void
table_free(struct table *t, unsigned level)
{
	unsigned i;

	if (t == NULL)
		return;
	if (level > 0)
		for (i = 0; i < ENTRIES; i++)
			table_free(t->down[i], level - 1);
	xdrm_mem_free(t->mem);
	xdrm_free(t->down);
	xdrm_free(t);
}

int
xi_vm_scratch_init(struct xi_gt *gt)
{
	unsigned i, l;
	void *kva;

	for (l = 0; l < XI_VM_LEVELS; l++) {
		gt->scratch[l] = xdrm_mem_alloc(4096, false, &kva);
		if (gt->scratch[l] == NULL)
			return (ENOMEM);
		for (i = 0; i < ENTRIES; i++)
			((uint64_t *)kva)[i] = l == 0 ? 0 :
			    gt->scratch_pte[l - 1];
		gt->scratch_pte[l] = xdrm_mem_paddr(gt->scratch[l], 0) |
		    (l == 0 ? XI_PTE_RO | XI_PTE_WB : XI_PTE_ON);
	}
	return (0);
}

void
xi_vm_scratch_fini(struct xi_gt *gt)
{
	unsigned l;

	for (l = 0; l < XI_VM_LEVELS; l++)
		if (gt->scratch[l] != NULL)
			xdrm_mem_free(gt->scratch[l]);
}

struct xi_vm *
xi_vm_create(struct xi_gt *gt)
{
	struct xi_vm *vm = xdrm_zalloc(sizeof(*vm));

	if (vm == NULL)
		return (NULL);
	vm->gt = gt;
	vm->top = table_new(gt, XI_VM_LEVELS - 1);
	if (vm->top == NULL) {
		xdrm_free(vm);
		return (NULL);
	}
	return (vm);
}

void
xi_vm_destroy(struct xi_vm *vm)
{

	if (vm == NULL)
		return;
	if (!vm->gt->lost)
		table_free(vm->top, XI_VM_LEVELS - 1);
	xdrm_free(vm);
}

uint64_t
xi_vm_root(const struct xi_vm *vm)
{

	return (xdrm_mem_paddr(vm->top->mem, 0));
}

static void
set_pte(struct table *t, unsigned i, uint64_t pte)
{

	/* The GPU may be reading it: all at once. */
	((volatile uint64_t *)t->pte)[i] = pte;
}

int
xi_vm_map(struct xi_vm *vm, uint64_t va, struct xdrm_mem *mem, size_t first,
    size_t pages, bool cached)
{
	uint64_t at;
	size_t n;

	if (va % 4096 != 0 || va >> 48 != 0 || pages > (1ull << 36) ||
	    va + (uint64_t)pages * 4096 > 1ull << 48)
		return (EINVAL);
	for (n = 0; n < pages; n++) {
		struct table *t = vm->top;
		unsigned l, i;

		at = va + (uint64_t)n * 4096;
		for (l = XI_VM_LEVELS - 1; l > 0; l--) {
			struct table *d;

			i = index_at(at, l);
			d = t->down[i];
			if (d == NULL) {
				d = table_new(vm->gt, l - 1);
				if (d == NULL) {
					xi_vm_unmap(vm, va, n);
					return (ENOMEM);
				}
				t->down[i] = d;
				t->used++;
				set_pte(t, i, xdrm_mem_paddr(d->mem, 0) |
				    XI_PTE_ON);
			}
			t = d;
		}
		i = index_at(at, 0);
		if (t->pte[i] == vm->gt->scratch_pte[0])
			t->used++;
		set_pte(t, i, (xdrm_mem_paddr(mem, first + n) & PTE_ADDR) |
		    XI_PTE_ON | (cached ? XI_PTE_WB : XI_PTE_UC));
	}
	return (0);
}

/* (Tables left empty stay until the VM goes: the GPU may have cached them.) */
void
xi_vm_unmap(struct xi_vm *vm, uint64_t va, size_t pages)
{
	size_t n;

	for (n = 0; n < pages; n++) {
		uint64_t at = va + (uint64_t)n * 4096;
		struct table *t = vm->top;
		unsigned l, i;

		for (l = XI_VM_LEVELS - 1; l > 0 && t != NULL; l--)
			t = t->down[index_at(at, l)];
		if (t == NULL)
			continue;
		i = index_at(at, 0);
		if (t->pte[i] != vm->gt->scratch_pte[0]) {
			t->used--;
			set_pte(t, i, vm->gt->scratch_pte[0]);
		}
	}
}
