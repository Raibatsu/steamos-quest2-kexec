// SPDX-License-Identifier: GPL-2.0-only
/*
 * Which pages are ordinary buffers of Horizon's graphics driver (KGSL) and buffer allocator (ION)? Both hold hundreds of MiB that look like
 * memory of an unknown owner. Only what these drivers list as unprotected is marked in "known"; protected content, which the hypervisor has
 * taken away from the CPU, goes into "secure". Nothing is changed here and no buffer is read, only the lists.
 */
#include <linux/idr.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/plist.h>
#include <linux/rbtree.h>
#include <linux/scatterlist.h>
#include "kgsl_device.h"
#include "ion_system_heap.h"
#include "../uapi/msm_ion.h"
#include "owners.h"

struct kgsl_page_pool {			/* drivers/gpu/msm/kgsl_pool.c */
	unsigned int pool_order;
	int page_count;
	bool allocation_allowed;
	spinlock_t list_lock;
	struct list_head page_list;
};

struct marks {
	unsigned long *known, *secure, base, end;
};

static unsigned long mark(struct marks *m, struct page *page, unsigned long n, bool secure)
{
	unsigned long pfn, k;

	if (!page || n > 1UL << 18)
		return 0;
	pfn = page_to_pfn(page);
	if (pfn < m->base || pfn + n > m->end)
		return 0;
	for (k = 0; k < n; k++)
		__set_bit(pfn + k - m->base, secure ? m->secure : m->known);
	return n;
}

static unsigned long mark_sgt(struct marks *m, struct sg_table *sgt, bool secure)
{
	struct scatterlist *sg;
	unsigned long n = 0;
	int i;

	if (IS_ERR_OR_NULL(sgt) || !sgt->sgl)
		return 0;
	for_each_sg(sgt->sgl, sg, sgt->orig_nents, i)
		n += mark(m, sg_page(sg), PAGE_ALIGN(sg->offset + sg->length) >> PAGE_SHIFT, secure);
	return n;
}

static void owners_kgsl(struct marks *m, unsigned long (*lookup)(const char *))
{
	struct kgsl_driver *drv = (void *)lookup("kgsl_driver");
	struct kgsl_page_pool *pools = (void *)lookup("kgsl_pools");
	int *nr = (void *)lookup("kgsl_num_pools"), i, id;
	unsigned long pool = 0, buf = 0, sec = 0, glob = 0;
	struct kgsl_process_private *p;
	struct kgsl_global_memdesc *g;
	struct kgsl_mem_entry *e;
	struct page *page;

	for (i = 0; pools && nr && i < min(*nr, 4); i++) {
		spin_lock(&pools[i].list_lock);
		list_for_each_entry(page, &pools[i].page_list, lru)
			pool += mark(m, page, 1UL << pools[i].pool_order, false);
		spin_unlock(&pools[i].list_lock);
	}
	if (drv) {
		spin_lock(&drv->proclist_lock);
		list_for_each_entry(p, &drv->process_list, list) {
			spin_lock(&p->mem_lock);
			idr_for_each_entry(&p->mem_idr, e, id) {
				bool s = e->memdesc.priv & KGSL_MEMDESC_SECURE;

				*(s ? &sec : &buf) += mark_sgt(m, e->memdesc.sgt, s);
			}
			spin_unlock(&p->mem_lock);
		}
		spin_unlock(&drv->proclist_lock);
		if (drv->devp[0])
			list_for_each_entry(g, &drv->devp[0]->globals, node) {
				bool s = g->memdesc.priv & KGSL_MEMDESC_SECURE;

				*(s ? &sec : &glob) += mark_sgt(m, g->memdesc.sgt, s);
			}
	}
	pr_emerg("quest_kexec: owners: graphics MiB: pool %lu, buffers %lu, global %lu, protected %lu\n", pool >> 8, buf >> 8, glob >> 8, sec >> 8);
}

static unsigned long owners_ion_pool(struct marks *m, struct ion_page_pool *pool, bool secure)
{
	unsigned long n = 0;
	struct page *page;

	if (IS_ERR_OR_NULL(pool) || pool->order > 10 || !mutex_trylock(&pool->mutex))
		return 0;
	list_for_each_entry(page, &pool->low_items, lru)
		n += mark(m, page, 1UL << pool->order, secure);
	list_for_each_entry(page, &pool->high_items, lru)
		n += mark(m, page, 1UL << pool->order, secure);
	mutex_unlock(&pool->mutex);
	return n;
}

static void owners_ion(struct marks *m, unsigned long (*lookup)(const char *))
{
	struct ion_device **devp = (void *)lookup("internal_dev"), *dev = devp ? *devp : NULL;
	unsigned long pool = 0, spool = 0, buf = 0, sec = 0;
	struct ion_heap *heap;
	struct rb_node *node;
	int i, j;

	if (!dev || dev->heap_cnt < 1 || dev->heap_cnt > 32) {
		pr_emerg("quest_kexec: owners: no buffer allocator found\n");
		return;
	}
	if (down_read_trylock(&dev->lock)) {
		plist_for_each_entry(heap, &dev->heaps, node) {
			struct ion_system_heap *sys = container_of(heap, struct ion_system_heap, heap);

			pr_emerg("quest_kexec: owners: heap %s type %d, %ld MiB in use\n", heap->name ?: "?", heap->type, atomic_long_read(&heap->total_allocated) >> 20);
			if (heap->type != (enum ion_heap_type)ION_HEAP_TYPE_SYSTEM)
				continue;
			for (i = 0; i < NUM_ORDERS; i++) {
				pool += owners_ion_pool(m, sys->uncached_pools[i], false);
				pool += owners_ion_pool(m, sys->cached_pools[i], false);
				for (j = 0; j < VMID_LAST; j++)
					spool += owners_ion_pool(m, sys->secure_pools[j][i], true);
			}
		}
		up_read(&dev->lock);
	}
	if (mutex_trylock(&dev->buffer_lock)) {
		for (node = rb_first(&dev->buffers); node; node = rb_next(node)) {
			struct ion_buffer *b = rb_entry(node, struct ion_buffer, node);
			/* only the plain system heap; every flag for protected content (bits 17..31) excludes a buffer */
			bool s = !b->heap || b->heap->type != (enum ion_heap_type)ION_HEAP_TYPE_SYSTEM || (b->flags & GENMASK(31, 17));

			*(s ? &sec : &buf) += mark_sgt(m, b->sg_table, s);
		}
		mutex_unlock(&dev->buffer_lock);
	}
	pr_emerg("quest_kexec: owners: buffers MiB: pool %lu, in use %lu; protected or other: pool %lu, in use %lu\n", pool >> 8, buf >> 8, spool >> 8, sec >> 8);
}

void qkx_owners(unsigned long *known, unsigned long *secure, unsigned long base, unsigned long end, unsigned long (*lookup)(const char *))
{
	struct marks m = { known, secure, base, end };

	owners_kgsl(&m, lookup);
	owners_ion(&m, lookup);
}
