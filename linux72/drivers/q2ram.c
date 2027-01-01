// SPDX-License-Identifier: GPL-2.0
/*
 * Late RAM: memory that Horizon's kernel and drivers still held when Linux was started over it. The boot module lists it in /q2-late-ram
 * (be64 address | step, be64 size). A device that Horizon left running could still write there, so the kernel reserves all of it at the
 * start, and user space gives it to the system once the devices have been restarted:
 *
 *   echo "sum 3"  > /sys/kernel/q2ram     read all pages of step 3 and remember a checksum of each
 *   echo "cmp 3"  > /sys/kernel/q2ram     read them again; pages that changed are in use by a device and never get released
 *   echo "free 3" > /sys/kernel/q2ram     compare, test (write and read back), clear and release ("free 3 100 50": only pieces 100..149)
 *   cat /sys/kernel/q2ram                 pages by step and state
 *
 * Reading a page that the hypervisor has given to a DSP or to protected video hangs the CPU until the watchdog bites, and the hypervisor cannot
 * be asked safely: a trial "share and take back" hung as well. So the boot module sorts out the owners while Horizon's own lists still exist.
 *
 * Steps: 1 leftovers, 2 kernel memory, 3 slab, 4 busy files/program memory, 5 unprotected buffers of the graphics driver and the buffer allocator,
 * 6 free CMA pages, 7 reserved at boot, 8 owner unknown (may contain locked pages, never done as a whole).
 */
#include <linux/extable.h>
#include <linux/init.h>
#include <linux/jhash.h>
#include <linux/kobject.h>
#include <linux/libfdt.h>
#include <linux/memblock.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_fdt.h>
#include <linux/sched.h>
#include <linux/slab.h>
#include <linux/sysfs.h>
#include <linux/uaccess.h>
#include <linux/vmalloc.h>
#include <asm/barrier.h>

#define STEPS 9
#ifdef MODULE
#define Q2RAM_NAME q2ram2
#else
#define Q2RAM_NAME q2ram
#endif
enum { S_NEW, S_SUMMED, S_CHANGED, S_UNREADABLE, S_BAD, S_FREED, STATES };
static const char * const state_names[STATES] = { "untouched", "checked", "changed", "unreadable", "bad", "released" };

struct piece {
	unsigned long pfn;
	u32 pages, first;	/* first: index into sums/states */
	u8 step;
};

static struct piece *pieces;
static u32 nr_pieces, nr_pages_total, *sums;
static u8 *states;
static DEFINE_MUTEX(lock);
#ifndef MODULE
extern struct task_struct *q2ram_reader;
void q2ram_reserve(void);
extern bool q2ram_present;
bool q2ram_present __ro_after_init;
struct task_struct *q2ram_reader;	/* do_sea(): an external abort in this task's nofault reads is survivable */

#else	/* built as a module for experiments: works on what the built-in one has reserved, as /sys/kernel/q2ram2 */
static struct task_struct *q2ram_reader;
#define memblock_is_map_memory(a) true
#define memblock_is_reserved(a) true
#endif

#ifndef MODULE
/* RAM that has a job of its own, like the crash log */
static bool __init in_reserved_memory(u64 lo, u64 size)
{
	static struct { u64 lo, hi; } rsv[64] __initdata;
	static int nr __initdata = -1;
	int parent, node, len, i;

	if (nr < 0) {
		nr = 0;
		parent = fdt_path_offset(initial_boot_params, "/reserved-memory");
		if (parent >= 0)
			fdt_for_each_subnode(node, initial_boot_params, parent) {
				const __be64 *r = fdt_getprop(initial_boot_params, node, "reg", &len);

				if (!r || len < 16 || nr == ARRAY_SIZE(rsv))
					continue;
				rsv[nr].lo = get_unaligned_be64(r);
				rsv[nr].hi = rsv[nr].lo + get_unaligned_be64(r + 1);
				nr++;
			}
	}
	for (i = 0; i < nr; i++)
		if (lo < rsv[i].hi && rsv[i].lo < lo + size)
			return true;
	return false;
}

/* Called before the linear map is made: the pages get mapped and get a struct page, but nobody uses them. */
void __init q2ram_reserve(void)
{
	int node = fdt_path_offset(initial_boot_params, "/q2-late-ram"), len, i;
	const __be64 *r = node < 0 ? NULL : fdt_getprop(initial_boot_params, node, "regions", &len);

	for (i = 0; r && i < len / 16; i++) {
		u64 lo = get_unaligned_be64(&r[2 * i]), size = get_unaligned_be64(&r[2 * i + 1]);
		u32 step = lo & ~PAGE_MASK;

		lo &= PAGE_MASK;
		if (!size || !step || step >= STEPS || !PAGE_ALIGNED(size) || lo < 0x80000000ULL || lo + size > 0x200000000ULL)
			continue;
		if (memblock_overlaps_region(&memblock.memory, lo, size) || in_reserved_memory(lo, size))
			continue;	/* q2ram_init() sees it as not reserved */
		memblock_add(lo, size);
		memblock_reserve(lo, size);
		q2ram_present = true;
	}
}

#endif

static int read_page(unsigned long pfn, u32 *sum)
{
	static u64 buf[PAGE_SIZE / 8];
	long ret;

	q2ram_reader = current;
	ret = copy_from_kernel_nofault(buf, pfn_to_kaddr(pfn), PAGE_SIZE);
	q2ram_reader = NULL;
	if (ret)
		return ret;
	*sum = jhash2((u32 *)buf, PAGE_SIZE / 4, 0);
	return 0;
}

static void check_page(unsigned long pfn, u32 i)
{
	u32 sum;

	if (states[i] != S_NEW && states[i] != S_SUMMED)
		return;
	if (read_page(pfn, &sum)) {
		states[i] = S_UNREADABLE;
		pr_emerg("q2ram: page %lx cannot be read\n", pfn);
	} else if (states[i] == S_NEW) {
		sums[i] = sum;
		states[i] = S_SUMMED;
	} else if (sums[i] != sum) {
		states[i] = S_CHANGED;
		pr_warn("q2ram: page %lx has changed\n", pfn);
	}
}

static void release_page(unsigned long pfn, u32 i)
{
	u64 *p = pfn_to_kaddr(pfn), want;
	int k, pass;

	if (states[i] == S_SUMMED)
		check_page(pfn, i);
	if (states[i] != S_SUMMED)
		return;		/* only what has been read before and did not change */
	for (pass = 0; pass < 2; pass++) {
		want = pass ? 0 : 0x5aa5c33c0ff096a5ULL;
		for (k = 0; k < PAGE_SIZE / 8; k++)
			WRITE_ONCE(p[k], want ? want ^ pfn ^ k : 0);
		for (k = 0; k < PAGE_SIZE / 8; k += 8)
			asm volatile("dc civac, %0" : : "r" (p + k) : "memory");
		dsb(sy);
		for (k = 0; k < PAGE_SIZE / 8; k++)
			if (READ_ONCE(p[k]) != (want ? want ^ pfn ^ k : 0)) {
				states[i] = S_BAD;
				pr_emerg("q2ram: page %lx does not keep its contents\n", pfn);
				return;
			}
	}
	states[i] = S_FREED;
	free_reserved_page(pfn_to_page(pfn));
}

static ssize_t q2ram_store(struct kobject *k, struct kobj_attribute *a, const char *buf, size_t count)
{
	unsigned int step, from = 0, num = UINT_MAX, n = 0, i, j;
	char cmd[8];

	if (sscanf(buf, "%7s %u %u %u", cmd, &step, &from, &num) < 2 || !step || step >= STEPS)
		return -EINVAL;
	if (strcmp(cmd, "sum") && strcmp(cmd, "cmp") && strcmp(cmd, "free"))
		return -EINVAL;
	if (step == 8 && num == UINT_MAX)	/* may contain locked pages: only piece by piece */
		return -EPERM;
	mutex_lock(&lock);
	pr_emerg("q2ram: %s step %u from piece %u\n", cmd, step, from);
	for (i = 0; i < nr_pieces; i++) {
		if (pieces[i].step != step)
			continue;
		if (n < from || n - from >= num) {
			n++;
			continue;
		}
		if (!(n++ % 256))	/* the last line before a crash tells where it happened */
			pr_emerg("q2ram: %s step %u: piece %u at %lx\n", cmd, step, n - 1, pieces[i].pfn);
		for (j = 0; j < pieces[i].pages; j++) {
			if (cmd[0] == 'f')
				release_page(pieces[i].pfn + j, pieces[i].first + j);
			else
				check_page(pieces[i].pfn + j, pieces[i].first + j);
		}
		cond_resched();
	}
	pr_emerg("q2ram: %s step %u done\n", cmd, step);
	mutex_unlock(&lock);
	return count;
}

static ssize_t q2ram_show(struct kobject *k, struct kobj_attribute *a, char *buf)
{
	u32 cnt[STEPS][STATES] = { { 0 } }, np[STEPS] = { 0 }, i, j;
	ssize_t l = 0;

	mutex_lock(&lock);
	for (i = 0; i < nr_pieces; i++) {
		np[pieces[i].step]++;
		for (j = 0; j < pieces[i].pages; j++)
			cnt[pieces[i].step][states[pieces[i].first + j]]++;
	}
	mutex_unlock(&lock);
	for (i = 1; i < STEPS; i++) {
		l += sysfs_emit_at(buf, l, "step %u: %u pieces;", i, np[i]);
		for (j = 0; j < STATES; j++)
			if (cnt[i][j])
				l += sysfs_emit_at(buf, l, " %s %u KiB", state_names[j], cnt[i][j] * 4);
		l += sysfs_emit_at(buf, l, "\n");
	}
	return l;
}
static struct kobj_attribute q2ram_attr = __ATTR(Q2RAM_NAME, 0600, q2ram_show, q2ram_store);

static int __init q2ram_init(void)
{
	struct device_node *np = of_find_node_by_path("/q2-late-ram");
	int len = 0, i, n;
	const __be64 *r = np ? of_get_property(np, "regions", &len) : NULL;

	n = len / 16;
	if (!r || !n)
		return 0;
	pieces = vzalloc(array_size(n, sizeof(*pieces)));
	if (!pieces)
		return -ENOMEM;
	for (i = 0; i < n; i++) {
		u64 lo = get_unaligned_be64(&r[2 * i]), size = get_unaligned_be64(&r[2 * i + 1]), pfn;
		u32 step = lo & ~PAGE_MASK;

		lo &= PAGE_MASK;
		if (!size || !step || step >= STEPS || !PAGE_ALIGNED(size))
			continue;
		for (pfn = PHYS_PFN(lo); pfn < PHYS_PFN(lo + size); pfn++)
			if (!pfn_valid(pfn) || !memblock_is_map_memory(PFN_PHYS(pfn)) || !memblock_is_reserved(PFN_PHYS(pfn)) || !PageReserved(pfn_to_page(pfn)))
				break;
		if (pfn < PHYS_PFN(lo + size)) {
			pr_warn("q2ram: %llx+%llx is not usable, left alone\n", lo, size);
			continue;
		}
		pieces[nr_pieces++] = (struct piece){ PHYS_PFN(lo), PHYS_PFN(size), nr_pages_total, step };
		nr_pages_total += PHYS_PFN(size);
	}
	if (!nr_pieces)
		return 0;
	sums = vzalloc(array_size(nr_pages_total, sizeof(*sums)));
	states = vzalloc(nr_pages_total);
	if (!sums || !states)
		return -ENOMEM;
	pr_info("q2ram: %u MiB in %u pieces wait for release\n", nr_pages_total >> 8, nr_pieces);
	return sysfs_create_file(kernel_kobj, &q2ram_attr.attr);
}
#ifndef MODULE
late_initcall(q2ram_init);
#else
module_init(q2ram_init);
MODULE_DESCRIPTION("Late RAM");
MODULE_LICENSE("GPL");
#endif
