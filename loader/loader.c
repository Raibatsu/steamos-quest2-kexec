// SPDX-License-Identifier: GPL-2.0
/* Experimental Quest Pro ARM64 kexec module. Insertion stages by default.
 * All inputs are regular files directly under /data/local/tmp.
 * No partition/file writes and no sysfs command interface.
 */
#include <linux/cpu.h>
#include <linux/crc32.h>
#include <linux/device.h>
#include <linux/delay.h>
#include <linux/fs.h>
#include <linux/init.h>
#include <linux/input/qpnp-power-on.h>
#include <linux/interrupt.h>
#include <linux/ioport.h>
#include <linux/io.h>
#include <linux/kprobes.h>
#include <linux/ktime.h>
#include <linux/list.h>
#include <linux/mailbox_controller.h>
#include <linux/mailbox/qmp.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/pageblock-flags.h>
#include <linux/pci.h>
#include <linux/sched.h>
#include <linux/slab.h>
#include <linux/vmalloc.h>
#include <asm/cacheflush.h>
#include <asm/memory.h>
#include <asm/pgtable.h>
#include <asm/sysreg.h>
#include <asm/unaligned.h>
#include <soc/qcom/scm.h>
#include <soc/qcom/subsystem_restart.h>
#include "owners.h"

#define QKX_LO 0x90000000ULL
#define QKX_HI 0x93400000ULL
#define QKX_ENTRY 0x90080000ULL
#define QKX_INITRD 0x93000000ULL
#define QKX_DTB 0x93200000ULL
/* Includes held allocations that land inside the destination window. */
#define QKX_MAX_PAGES 32768
#define QKX_DESC_COUNT ((PAGE_SIZE - 16) / 16)

struct qkx_desc {
	u64 next;
	u64 count;
	struct { u64 source, destination; } entry[QKX_DESC_COUNT];
};

static char *image = "/data/local/tmp/qkx-Image";
static char *initrd = "/data/local/tmp/qkx-initramfs";
static char *dtb = "/data/local/tmp/qkx-boot.dtb";
static bool execute;
static bool validate_ram;
static bool ram_diagnose;
static unsigned long long ram_base;
static unsigned long long ram_bytes;
static unsigned long long payload_base;
/* Linux RAM = destination + extra movable pageblocks claimed from Horizon. Pages Horizon can
 * migrate/allocate are HLOS-accessible; the rest of RAM may hold hyp/TZ-protected 2 MiB windows
 * that hang a core when Linux touches them after the jump. */
#define QKX_MAX_EXTRA 1000
#define QKX_MEM_MAGIC0 0x51a0c0deU
#define QKX_MEM_MAGIC1 0xc0de0000U
#define QKX_MEM_ENTRIES 8192
static unsigned int claim_mb;
static unsigned int claim_step_kb = 4096;
static bool claim_relax;
static unsigned int claim_passes = 1;
static unsigned int harvest_min_order = 6;      /* 0 disables; free chunks of 2^order pages and up are taken straight from the buddy allocator */
static unsigned int harvest_keep_mb = 96;      /* never harvest below this much free RAM: the payload staging and descriptors still need ~64 MiB */
#define QKX_MAX_HARVEST 3000
static struct { unsigned long pfn; unsigned int order; } harvested[QKX_MAX_HARVEST];
static unsigned int nr_harvested;
static unsigned int claim_retry_ms = 150;
static unsigned long long claim_lo = 0x80000000ULL, claim_hi = 0x200000000ULL;
static struct { u64 lo, hi; } claimed[QKX_MAX_EXTRA];
static unsigned int nr_claimed;
static void (*release_extra)(unsigned long, unsigned int);
static bool inherit;
static unsigned int inherit_min_kb = 32;
static unsigned int inherit_more;
static struct { u64 lo, hi; } inherited[QKX_MEM_ENTRIES];
static unsigned int nr_inherited, mem_entry_first;
static u8 *staged_reg[(16 * QKX_MEM_ENTRIES) / PAGE_SIZE + 1];                      /* staged DTB pages that hold the memory node's reg */
static u64 staged_reg_off;
#define QKX_LATE_ENTRIES 16384			/* /q2-late-ram in the DTB: be64 address | step, be64 size; see linux72/drivers/q2ram.c */
#define QKX_LATE_MAGIC1 0xc0de1a7eU
static u8 *staged_late[(16 * QKX_LATE_ENTRIES) / PAGE_SIZE + 1];
static u64 staged_late_off;
static bool have_late;
static u8 *late_step;
static unsigned long *late_vm_map, *late_known, *late_secure;
static bool preserve_watchdog;
static bool watchdog_recovery;
static bool watchdog_control;
static bool test_transition;
static bool test_full_copy;
static unsigned int test_cpus;
static unsigned int phase_delay_ms;
static bool post_shutdown_probe;
static unsigned int preflight_only;
static unsigned int core_hang_control;
static unsigned int secure_watchdog_control;
static bool warm_reset_test;
static bool flush_rpmh;
static bool suspend_syncboss;
static bool disconnect_qmp;
static bool stage2_verified;
static bool clear_pci_master = true;
static bool shutdown_dsps;
static bool qmp_channels_only = true;
module_param(image, charp, 0);
module_param(initrd, charp, 0);
module_param(dtb, charp, 0);
module_param(execute, bool, 0);
module_param(validate_ram, bool, 0);
MODULE_PARM_DESC(validate_ram, "Hollywood-only one-window RAM claim/release test; no payload or shutdown");
module_param(ram_diagnose, bool, 0);
MODULE_PARM_DESC(ram_diagnose, "With validate_ram only: temporarily observe native allocator returns; never bypass refusal");
module_param(ram_base, ullong, 0);
MODULE_PARM_DESC(ram_base, "Diagnostic base with validate_ram only; zero selects the original fixed window; never relocates payloads");
module_param(ram_bytes, ullong, 0);
MODULE_PARM_DESC(ram_bytes, "With validate_ram only: aligned claim length, maximum 64 MiB; zero retains 52 MiB");
module_param(claim_mb, uint, 0);
MODULE_PARM_DESC(claim_mb, "Extra movable RAM (MiB) to claim from Horizon and hand to Linux via the DTB memory node placeholder");
module_param(claim_step_kb, uint, 0);
MODULE_PARM_DESC(claim_step_kb, "Claim granularity in KiB (power of two, 512..4096); smaller recovers free chunks of refused pageblocks");
module_param(harvest_min_order, uint, 0);
MODULE_PARM_DESC(harvest_min_order, "After the pageblock claim, also take free chunks of 2^N pages and larger straight from the buddy allocator (0 = off, default 6 = 256 KiB)");
module_param(harvest_keep_mb, uint, 0);
MODULE_PARM_DESC(harvest_keep_mb, "Free RAM (MiB) left alone by the harvest");
module_param(inherit, bool, 0);
MODULE_PARM_DESC(inherit, "Also give Linux RAM that Horizon still uses at the jump, if the page is ordinary memory (page cache, app memory, small free chunks)");
module_param(inherit_more, uint, 0);
MODULE_PARM_DESC(inherit_more, "Further memory for inherit, added up: 1 = CMA areas in which nothing is allocated, 2 = Horizon's struct page array");
module_param(inherit_min_kb, uint, 0);
MODULE_PARM_DESC(inherit_min_kb, "Smallest piece (KiB) that inherit hands over");
module_param(claim_passes, uint, 0);
MODULE_PARM_DESC(claim_passes, "Retry passes over the whole RAM range (a refusal can be transient); stops early when a pass claims nothing new");
module_param(claim_retry_ms, uint, 0);
MODULE_PARM_DESC(claim_retry_ms, "Sleep between claim passes (ms)");
module_param(claim_relax, bool, 0);
MODULE_PARM_DESC(claim_relax, "Also try UNMOVABLE/RECLAIMABLE pageblocks (never CMA); pinned or in-use pages still make alloc_contig_range refuse");
module_param(claim_lo, ullong, 0);
module_param(claim_hi, ullong, 0);
module_param(payload_base, ullong, 0);
MODULE_PARM_DESC(payload_base, "Hollywood compact staging base; zero retains legacy layout; does not enable handoff");
module_param(preserve_watchdog, bool, 0);
module_param(watchdog_recovery, bool, 0);
module_param(watchdog_control, bool, 0);
module_param(test_transition, bool, 0);
module_param(test_full_copy, bool, 0);
module_param(test_cpus, uint, 0);
module_param(phase_delay_ms, uint, 0);
module_param(post_shutdown_probe, bool, 0);
MODULE_PARM_DESC(post_shutdown_probe, "Run scratch physical roundtrip after shutdown before real jump");
module_param(preflight_only, uint, 0);
module_param(core_hang_control, uint, 0);
module_param(secure_watchdog_control, uint, 0);
module_param(warm_reset_test, bool, 0);
MODULE_PARM_DESC(warm_reset_test, "Force the running Android kernel's Qualcomm warm-reboot path; no kexec staging");
module_param(flush_rpmh, bool, 0);
MODULE_PARM_DESC(flush_rpmh, "Call the exported rpmh_flush() on the apps RSC before the final jump, mirroring the cluster-idle-enter path so the RSC hardware isn't left with stale active-set state across kexec");
module_param(suspend_syncboss, bool, 0);
MODULE_PARM_DESC(suspend_syncboss, "Suspend the bound meta,syncboss-spi device through its PM callback before kexec");
module_param(disconnect_qmp, bool, 0);
MODULE_PARM_DESC(disconnect_qmp, "Cleanly close Android AOP QMP channels and publish mcore LINK_DOWN before kexec");
module_param(stage2_verified, bool, 0);
MODULE_PARM_DESC(stage2_verified, "Explicit Stage 2/3/4 research opt-in on Hollywood after pre-freeze teardown");
module_param(clear_pci_master, bool, 0);
MODULE_PARM_DESC(clear_pci_master, "Clear PCI Bus Master on active PCIe endpoints (CNSS WiFi) when CONFIG_KEXEC is unset");
module_param(shutdown_dsps, bool, 0);
MODULE_PARM_DESC(shutdown_dsps, "Shut down ADSP/CDSP/SLPI via subsys_desc->shutdown (PIL PAS_SHUTDOWN) before AOP QMP disconnect");
module_param(qmp_channels_only, bool, 0);
MODULE_PARM_DESC(qmp_channels_only, "Close QMP channels via qmp_shutdown() without inlined send_irq / unproven LINK_DOWN");
MODULE_PARM_DESC(core_hang_control, "0: untouched; 1: report secure core-hang registers; 2: clear enable bit");
MODULE_PARM_DESC(secure_watchdog_control, "0: untouched; 1: report SCM availability; 2: try supported secure-watchdog disable signatures");
MODULE_PARM_DESC(phase_delay_ms, "Pause at pre-freeze checkpoints, maximum 5000 ms");
MODULE_PARM_DESC(preflight_only, "1: preflight; 2: GPU rehearsal; 3: combined CPU/physical rehearsal");
MODULE_PARM_DESC(preserve_watchdog, "Hand watchdog to target: bypass rejected secure disable");
MODULE_PARM_DESC(watchdog_recovery, "Keep apps WDT armed for an automatic diagnostic reset instead of quiescing it");
MODULE_PARM_DESC(watchdog_control, "After shutdown, latch a 10-second watchdog and spin for host timing calibration");
MODULE_PARM_DESC(execute, "Experimental irreversible jump after staging (default false)");

extern void qkx_enter(u64 pgd, u64 code, u64 descriptors, u64 entry, u64 fdt) __noreturn;
extern const char qkx_reloc_start[], qkx_reloc_end[];
extern const char qkx_probe_phys_start[], qkx_probe_phys_end[];
extern const char qkx_reloc_return_start[], qkx_reloc_return_end[];
extern unsigned long qkx_roundtrip(u64 pgd, u64 code, u64 descriptors,
				   u64 return_entry, u64 cookie);
static unsigned long (*lookup)(const char *);
static struct page **owned;
static unsigned int nr_owned, nr_copies;
static bool destination_owned;
static u64 destination_lo = QKX_LO, destination_hi = QKX_HI;
static u64 payload_entry = QKX_ENTRY, payload_initrd = QKX_INITRD, payload_dtb = QKX_DTB;
static void (*release_destination)(unsigned long, unsigned int);

#define QKX_QMP_LINK_DOWN 0xFFFF0000
#define QKX_QMP_CH_DISCONNECTED 0xFFFF0000
#define QKX_QMP_LINK_CONNECTED 2

/* Private msm_qmp.c layouts from this exact Quest kernel build. They are used
 * only to enumerate the live driver's mailboxes; state transitions themselves
 * go through the driver's qmp_shutdown() and send_irq() implementations. */
struct qkx_qmp_mbox {
	struct list_head list;
	struct mbox_controller ctrl;
	int priority;
	u32 num_assigned;
	u32 num_shutdown;
	void __iomem *desc;
	bool rx_disabled;
	bool tx_sent;
	u32 idx_in_flight;
	u32 mcore_mbox_offset;
	u32 mcore_mbox_size;
	struct qmp_pkt rx_pkt;
	struct { u32 version, features; } version;
	int local_state;
	struct mutex state_lock;
	spinlock_t tx_lock;
	struct completion link_complete;
	struct completion ch_complete;
	struct delayed_work dwork;
	void *mdev;
};

struct qkx_qmp_device {
	struct device *dev;
	const char *name;
	struct list_head mboxes;
};

struct qkx_qmp_channel_desc {
	u32 link_state;
	u32 link_state_ack;
	u32 ch_state;
	u32 ch_state_ack;
	u32 mailbox_size;
	u32 mailbox_offset;
};

struct qkx_qmp_desc {
	u32 magic;
	u32 version;
	u32 features;
	struct qkx_qmp_channel_desc ucore;
	struct qkx_qmp_channel_desc mcore;
	u32 reserved;
};

static void qkx_copy_fromio32(void *dst, void __iomem *src, size_t len)
{
	u32 *d = dst;

	while (len >= sizeof(*d)) {
		*d++ = ioread32(src);
		src += sizeof(*d);
		len -= sizeof(*d);
	}
}

static void qkx_copy_toio32(void __iomem *dst, const void *src, size_t len)
{
	const u32 *s = src;

	while (len >= sizeof(*s)) {
		iowrite32(*s++, dst);
		dst += sizeof(*s);
		len -= sizeof(*s);
	}
}
static struct qkx_desc *first_desc, *last_desc;
static void *code_page, *pgd_page;
static bool ram_found;

static int qkx_resolve(void)
{
	struct kprobe kp = { .symbol_name = "kallsyms_lookup_name" };
	int ret = register_kprobe(&kp);
	if (ret)
		return ret;
	lookup = (void *)kp.addr;
	unregister_kprobe(&kp);
	return 0;
}

static int qkx_select_destination(u64 base, u64 bytes)
{
	u64 alignment = max_t(unsigned long, MAX_ORDER_NR_PAGES,
			      pageblock_nr_pages) * PAGE_SIZE;

	if (!bytes || bytes > 0x4000000ULL || !IS_ALIGNED(base, alignment) ||
	    !IS_ALIGNED(bytes, alignment) || base > ~0ULL - bytes)
		return -EINVAL;
	destination_lo = base;
	destination_hi = base + bytes;
	return 0;
}

static int qkx_payload_layout(const u8 *kh, u64 ksize, u64 rsize, u64 dsize)
{
	u64 memory = get_unaligned_le64(kh + 16);
	u64 offset = get_unaligned_le64(kh + 8);
	u64 flags = get_unaligned_le64(kh + 24);
	u64 rd, dt, bytes;
	int ret;

	if (ksize < 64 || ksize > 0x4000000ULL || !rsize || rsize > 0x4000000ULL ||
	    dsize < 40 || dsize > SZ_2M || memcmp(kh + 56, "ARM\x64", 4) ||
	    memory < ksize || memory > 0x4000000ULL || offset >= SZ_2M ||
	    !IS_ALIGNED(offset, PAGE_SIZE) || (flags & ~0xfULL) ||
	    (flags & 1) || !(flags & 8) || ((flags & 6) != 0 && (flags & 6) != 2))
		return -EINVAL;
	if (!payload_base) {
		if (offset != SZ_512K || memory > QKX_INITRD - QKX_ENTRY || rsize > SZ_2M)
			return -EINVAL;
		ret = qkx_select_destination(QKX_LO, QKX_HI - QKX_LO);
		if (ret)
			return ret;
		payload_entry = QKX_ENTRY;
		payload_initrd = QKX_INITRD;
		payload_dtb = QKX_DTB;
		return 0;
	}
	/* Bounded sizes make these relative additions safe. The envelope includes
	 * page-rounded DTB copies, not just the DTB's exact file length.
	 */
	rd = PAGE_ALIGN(offset + memory);
	dt = PAGE_ALIGN(rd + rsize);
	bytes = ALIGN(dt + dsize, 0x400000ULL);
	ret = qkx_select_destination(payload_base, bytes);
	if (ret)
		return ret;
	payload_entry = payload_base + offset;
	payload_initrd = payload_base + rd;
	payload_dtb = payload_base + dt;
	return 0;
}

/* Bounded, canonical v17 FDT structure check and compact initrd contract.
 * Does not certify board compatibility, reservations or device shutdown.
 */
static int qkx_check_dtb(const u8 *b, u64 size, u64 rsize)
{
	u32 pos, end, strings, slen, reserve, depth = 0, seen = 0;
	bool root = false, chosen = false, chosen_seen = false, terminated = false;
	bool children[64] = { false };

	if (size < 40 || size > SZ_2M || get_unaligned_be32(b) != 0xd00dfeed ||
	    get_unaligned_be32(b + 4) != size || get_unaligned_be32(b + 20) != 17 ||
	    get_unaligned_be32(b + 24) > 17)
		return -EINVAL;
	pos = get_unaligned_be32(b + 8);
	strings = get_unaligned_be32(b + 12);
	reserve = get_unaligned_be32(b + 16);
	slen = get_unaligned_be32(b + 32);
	if (reserve < 40 || !IS_ALIGNED(reserve, 8) || reserve >= pos ||
	    !IS_ALIGNED(pos, 4) || pos > strings || strings > size || slen > size - strings ||
	    get_unaligned_be32(b + 36) > strings - pos)
		return -EINVAL;
	end = pos + get_unaligned_be32(b + 36);
	while (reserve + 16 <= pos) {
		u64 addr = get_unaligned_be64(b + reserve);
		u64 len = get_unaligned_be64(b + reserve + 8);

		reserve += 16;
		if (!addr && !len) { terminated = true; break; }
		if (!len || addr > ~0ULL - len)
			return -EINVAL;
	}
	if (!terminated)
		return -EINVAL;
	while (pos + 4 <= end) {
		u32 token = get_unaligned_be32(b + pos);

		pos += 4;
		if (token == 1) {
			u32 name = pos;

			while (pos < end && b[pos]) pos++;
			if (pos == end || depth >= 64 || (!depth && (root || pos != name)))
				return -EINVAL;
			if (depth) children[depth - 1] = true;
			children[depth] = false;
			if (!depth) root = true;
			if (depth == 1 && ((pos - name == 6 && !memcmp(b + name, "chosen", 6)) ||
			    (pos - name == 8 && !memcmp(b + name, "chosen@0", 8)))) {
				if (chosen_seen) return -EINVAL;
				chosen_seen = chosen = true;
			}
			depth++;
			pos = ALIGN(pos + 1, 4);
		} else if (token == 2) {
			if (!depth) return -EINVAL;
			if (depth == 2) chosen = false;
			depth--;
		} else if (token == 3) {
			u32 len, name, stop, bit = 0;
			u64 value;

			if (!depth || children[depth - 1] || end - pos < 8) return -EINVAL;
			len = get_unaligned_be32(b + pos);
			name = get_unaligned_be32(b + pos + 4);
			pos += 8;
			if (len > end - pos || name >= slen) return -EINVAL;
			stop = name;
			while (stop < slen && b[strings + stop]) stop++;
			if (stop == slen) return -EINVAL;
			if (chosen && depth == 2) {
				if (stop - name == 18 && !memcmp(b + strings + name, "linux,initrd-start", 18)) bit = 1;
				if (stop - name == 16 && !memcmp(b + strings + name, "linux,initrd-end", 16)) bit = 2;
			}
			if (bit) {
				if ((seen & bit) || (len != 4 && len != 8)) return -EINVAL;
				value = len == 8 ? get_unaligned_be64(b + pos) : get_unaligned_be32(b + pos);
				if (value != payload_initrd + (bit == 2 ? rsize : 0)) return -EINVAL;
				seen |= bit;
			}
			pos += ALIGN(len, 4);
		} else if (token == 9) {
			return root && !depth && seen == 3 && pos == end ? 0 : -EINVAL;
		} else if (token != 4) {
			return -EINVAL;
		}
	}
	return -EINVAL;
}

enum qkx_ram_stage {
	QKX_RAM_ISOLATE, QKX_RAM_UNMOVABLE, QKX_RAM_TEST, QKX_RAM_FREE,
	QKX_RAM_STAGES
};

struct qkx_ram_probe {
	struct kretprobe probe;
	unsigned int calls;
	unsigned long result, failed_block;
	bool failed;
};

static struct qkx_ram_probe qkx_ram_probes[] = {
	{ .probe.kp.symbol_name = "start_isolate_page_range" },
	{ .probe.kp.symbol_name = "has_unmovable_pages" },
	{ .probe.kp.symbol_name = "test_pages_isolated" },
	{ .probe.kp.symbol_name = "isolate_freepages_range" },
};
static struct task_struct *ram_diagnostic_task;
static void (*remove_ram_probe)(struct kretprobe *);
static unsigned int nr_ram_probes;

/* Observe only this synchronous caller. Never write the target's registers.
 * Probe allocations/timing can affect the attempt; this is not page ownership
 * attribution for an earlier uninstrumented refusal.
 */
static int qkx_ram_probe_entry(struct kretprobe_instance *instance,
			       struct pt_regs *regs)
{
	unsigned long pfn = 0;

	if (current != READ_ONCE(ram_diagnostic_task))
		return 1;
	if (instance->rp == &qkx_ram_probes[QKX_RAM_UNMOVABLE].probe) {
		pfn = page_to_pfn((struct page *)regs->regs[1]);
		if (pfn < destination_lo >> PAGE_SHIFT ||
		    pfn >= destination_hi >> PAGE_SHIFT)
			return 1;
	} else {
		unsigned long start = regs->regs[0], end = regs->regs[1];

		if (instance->rp == &qkx_ram_probes[QKX_RAM_FREE].probe) {
			start = regs->regs[1];
			end = regs->regs[2];
		}
		if (start != destination_lo >> PAGE_SHIFT ||
		    end != destination_hi >> PAGE_SHIFT)
			return 1;
	}
	*(unsigned long *)instance->data = pfn;
	return 0;
}

static int qkx_ram_probe_return(struct kretprobe_instance *instance,
				struct pt_regs *regs)
{
	struct qkx_ram_probe *state = container_of(instance->rp,
						struct qkx_ram_probe, probe);

	state->calls++;
	state->result = regs_return_value(regs);
	if (state == &qkx_ram_probes[QKX_RAM_UNMOVABLE] &&
	    state->result && !state->failed) {
		state->failed_block = *(unsigned long *)instance->data;
		state->failed = true;
	}
	return 0;
}

static void qkx_ram_diag_stop(void)
{
	unsigned int i;

	WRITE_ONCE(ram_diagnostic_task, NULL);
	while (nr_ram_probes)
		remove_ram_probe(&qkx_ram_probes[--nr_ram_probes].probe);
	remove_ram_probe = NULL;
	for (i = 0; i < QKX_RAM_STAGES; i++) {
		struct qkx_ram_probe *state = &qkx_ram_probes[i];

		if (i == QKX_RAM_FREE)
			pr_info("quest_kexec: RAM diagnostic %s calls=%u result_pfn=%lx nmissed=%d kprobe_nmissed=%lu\n",
				state->probe.kp.symbol_name, state->calls,
				state->result, state->probe.nmissed, state->probe.kp.nmissed);
		else
			pr_info("quest_kexec: RAM diagnostic %s calls=%u result=%d nmissed=%d kprobe_nmissed=%lu\n",
				state->probe.kp.symbol_name, state->calls,
				(int)state->result, state->probe.nmissed, state->probe.kp.nmissed);
		if (state->failed)
			pr_info("quest_kexec: RAM diagnostic unmovable block starts at PFN %lx; exact busy page/owner unknown\n",
				state->failed_block);
	}
}

static int qkx_ram_diag_start(void)
{
	int (*add)(struct kretprobe *) = (void *)lookup("register_kretprobe");
	unsigned int i;
	int ret;

	remove_ram_probe = (void *)lookup("unregister_kretprobe");
	if (!add || !remove_ram_probe)
		return -ENOENT;
	for (i = 0; i < QKX_RAM_STAGES; i++) {
		struct kretprobe *probe = &qkx_ram_probes[i].probe;

		probe->handler = qkx_ram_probe_return;
		probe->entry_handler = qkx_ram_probe_entry;
		probe->data_size = sizeof(unsigned long);
		probe->maxactive = 16;
		ret = add(probe);
		if (ret) {
			pr_err("quest_kexec: RAM diagnostic registration failed for %s: %d; no claim\n",
				probe->kp.symbol_name, ret);
			qkx_ram_diag_stop();
			return ret;
		}
		nr_ram_probes++;
	}
	WRITE_ONCE(ram_diagnostic_task, current);
	return 0;
}

static int qkx_claim_destination(void)
{
	int (*claim)(unsigned long, unsigned long, unsigned int, gfp_t) =
		(void *)lookup("alloc_contig_range");
	void (*release)(unsigned long, unsigned int) =
		(void *)lookup("free_contig_range");
	unsigned long (*block_flags)(struct page *, unsigned long,
				     unsigned long, unsigned long) =
		(void *)lookup("get_pfnblock_flags_mask");
	unsigned long start = destination_lo >> PAGE_SHIFT, end = destination_hi >> PAGE_SHIFT;
	unsigned long alignment = max_t(unsigned long, MAX_ORDER_NR_PAGES,
					pageblock_nr_pages);
	unsigned long pfn;
	struct zone *zone = NULL;
	int ret;

	if (!claim || !release || !block_flags)
		return -ENOENT;
	/* Validate the entire isolation envelope, not just the payload pages.
	 * Reject CMA: claiming that pool also requires ownership of its bitmap.
	 * The native allocator handles allocation/migration races and busy pages;
	 * a System RAM resource or a free-page snapshot is not ownership.
	 */
	if (!IS_ALIGNED(start, alignment) || !IS_ALIGNED(end, alignment))
		return -EINVAL;
	for (pfn = start; pfn < end; pfn++) {
		struct page *page;
		unsigned long type;

		if (!pfn_valid(pfn)) {
			pr_err("quest_kexec: destination PFN %lx is not mapped\n", pfn);
			return -ERANGE;
		}
		page = pfn_to_page(pfn);
		if (PageReserved(page) || (zone && page_zone(page) != zone)) {
			pr_err("quest_kexec: destination PFN %lx is reserved or crosses zones\n", pfn);
			return -EBUSY;
		}
		zone = page_zone(page);
		type = block_flags(page, pfn, PB_migrate_end, MIGRATETYPE_MASK);
		if (type != MIGRATE_MOVABLE) {
			pr_err("quest_kexec: destination PFN %lx has unsupported pageblock type %lu\n", pfn, type);
			return -EBUSY;
		}
	}
	/* A single page that is in use for a moment makes this fail (seen 2027-01-01: refused once, free before and after). */
	for (pfn = 0; pfn < 20; pfn++) {
		ret = claim(start, end, MIGRATE_MOVABLE, GFP_KERNEL);
		if (ret != -EBUSY)
			break;
		msleep(250);
	}
	pr_info("quest_kexec: destination claim: %d after %lu retries\n", ret, pfn);
	if (ret)
		return ret;
	release_destination = release;
	destination_owned = true;
	pr_info("quest_kexec: destination RAM allocated; DMA/secure handoff still unvalidated\n");
	return 0;
}

/* Claim extra RAM from Horizon (migrating Horizon's movable pages away, taking free chunks out of unmovable/reclaimable blocks when claim_relax). A step that holds a
 * pinned/protected page cannot be isolated, so it is skipped and never read. v2 (2026-11-26): steps down to 512 KiB, several retry passes (a refusal can be transient:
 * migration targets, pcp lists), a census of pageblock types and of refusal reasons, and trimming to what the DTB placeholder can describe. */
static int qkx_claim_extra(void)
{
	int (*claim)(unsigned long, unsigned long, unsigned int, gfp_t) =
		(void *)lookup("alloc_contig_range");
	void (*release)(unsigned long, unsigned int) =
		(void *)lookup("free_contig_range");
	unsigned long (*block_flags)(struct page *, unsigned long,
				     unsigned long, unsigned long) =
		(void *)lookup("get_pfnblock_flags_mask");
	unsigned long step = (unsigned long)claim_step_kb >> (PAGE_SHIFT - 10);
	unsigned long dlo = destination_lo >> PAGE_SHIFT, dhi = destination_hi >> PAGE_SHIFT;
	unsigned long end = claim_hi >> PAGE_SHIFT, base_pfn, pfn, nbits, bit, *bm;
	unsigned long type;
	u64 target = (u64)claim_mb << 20, got = 0;
	unsigned int tried[4] = { 0 }, okc[4] = { 0 }, census[4] = { 0 }, e_busy = 0, e_nomem = 0, e_inval = 0, e_other = 0, skip_res = 0, pass, i;
	unsigned int limit = min_t(unsigned int, QKX_MAX_EXTRA, QKX_MEM_ENTRIES - 2);
	int ret;

	if (!claim || !release || !block_flags)
		return -ENOENT;
	if (claim_step_kb < 512 || claim_step_kb > 4096 || (claim_step_kb & (claim_step_kb - 1)))
		return -EINVAL;
	release_extra = release;
	base_pfn = ALIGN(claim_lo >> PAGE_SHIFT, step);
	nbits = end > base_pfn ? (end - base_pfn) / step + 1 : 1;
	bm = kvcalloc(BITS_TO_LONGS(nbits), sizeof(long), GFP_KERNEL);
	if (!bm)
		return -ENOMEM;

	for (pass = 0; pass < (claim_passes ? claim_passes : 1) && got < target; pass++) {
		u64 got_before = got;

		for (pfn = base_pfn; pfn + step <= end && got < target; pfn += step) {
			struct page *first, *last;

			bit = (pfn - base_pfn) / step;
			if (test_bit(bit, bm))
				continue;
			if (pfn < dhi && pfn + step > dlo)
				continue;
			if (!pfn_valid(pfn) || !pfn_valid(pfn + step - 1))
				continue;
			first = pfn_to_page(pfn);
			last = pfn_to_page(pfn + step - 1);
			if (PageReserved(first) || page_zone(first) != page_zone(last)) {
				if (!pass)
					skip_res++;
				continue;
			}
			type = block_flags(first, pfn, PB_migrate_end, MIGRATETYPE_MASK);
			i = type == MIGRATE_MOVABLE ? 0 : type == MIGRATE_UNMOVABLE ? 1 : type == MIGRATE_RECLAIMABLE ? 2 : 3;
			if (!pass)
				census[i]++;
			if (type != MIGRATE_MOVABLE &&
			    !(claim_relax && (type == MIGRATE_UNMOVABLE || type == MIGRATE_RECLAIMABLE)))
				continue;
			tried[i]++;
			ret = claim(pfn, pfn + step, MIGRATE_MOVABLE, GFP_KERNEL | __GFP_NOWARN);
			if (ret) {
				if (ret == -EBUSY) e_busy++; else if (ret == -ENOMEM) e_nomem++; else if (ret == -EINVAL) e_inval++; else e_other++;
				continue;
			}
			okc[i]++;
			set_bit(bit, bm);
			got += (u64)step << PAGE_SHIFT;
		}
		pr_info("quest_kexec: claim pass %u: %llu MiB so far (+%llu MiB)\n", pass + 1, got >> 20, (got - got_before) >> 20);
		if (got == got_before)
			break;
		if (got < target && pass + 1 < claim_passes)
			msleep(claim_retry_ms);
	}

	/* harvest: free chunks that sit inside pageblocks the claim had to refuse (they hold a pinned page) come straight off the buddy free lists; every such page is
	 * one Horizon itself may hand to userspace, so it is HLOS-accessible. GFP_NOWAIT: no reclaim, no sleeping, only what is free. */
	if (harvest_min_order) {
		void (*split)(struct page *, unsigned int) = (void *)lookup("split_page");
		int o;

		for (o = 10; split && o >= (int)harvest_min_order && got < target; o--) {
			while (got < target && nr_harvested < QKX_MAX_HARVEST) {
				struct sysinfo si;
				struct page *pg;

				si_meminfo(&si);
				if (((u64)si.freeram << PAGE_SHIFT) < ((u64)harvest_keep_mb << 20))
					break;
				pg = alloc_pages(GFP_NOWAIT | __GFP_NOWARN | __GFP_NORETRY, o);
				if (!pg)
					break;
				split(pg, o);
				harvested[nr_harvested].pfn = page_to_pfn(pg);
				harvested[nr_harvested].order = o;
				nr_harvested++;
				got += (u64)PAGE_SIZE << o;
			}
		}
		pr_info("quest_kexec: harvest: %u chunk(s), %llu MiB (orders %d..%u)\n", nr_harvested,
			({ u64 t = 0; unsigned int k; for (k = 0; k < nr_harvested; k++) t += (u64)PAGE_SIZE << harvested[k].order; t >> 20; }), 10, harvest_min_order);
	}

	/* union of the claimed steps (bitmap) and the harvested chunks -> sorted, merged range list */
	{
		static struct { u64 lo, hi; } iv[QKX_MAX_EXTRA + QKX_MAX_HARVEST + 8];
		unsigned int n = 0, k;

		for (bit = 0; bit < nbits; bit++) {
			u64 lo, hi;

			if (!test_bit(bit, bm))
				continue;
			lo = (u64)(base_pfn + bit * step) << PAGE_SHIFT;
			hi = lo + ((u64)step << PAGE_SHIFT);
			if (n && iv[n - 1].hi == lo)
				iv[n - 1].hi = hi;
			else if (n < QKX_MAX_EXTRA + QKX_MAX_HARVEST)
				iv[n].lo = lo, iv[n].hi = hi, n++;
		}
		for (k = 0; k < nr_harvested && n < QKX_MAX_EXTRA + QKX_MAX_HARVEST; k++) {
			iv[n].lo = (u64)harvested[k].pfn << PAGE_SHIFT;
			iv[n].hi = iv[n].lo + ((u64)PAGE_SIZE << harvested[k].order);
			n++;
		}
		for (k = 1; k < n; k++) {		/* insertion sort by lo: n is a few hundred */
			u64 lo = iv[k].lo, hi = iv[k].hi;
			int j = k - 1;

			while (j >= 0 && iv[j].lo > lo) { iv[j + 1] = iv[j]; j--; }
			iv[j + 1].lo = lo; iv[j + 1].hi = hi;
		}
		nr_claimed = 0;
		for (k = 0; k < n; k++) {
			if (nr_claimed && claimed[nr_claimed - 1].hi >= iv[k].lo) {
				if (iv[k].hi > claimed[nr_claimed - 1].hi)
					claimed[nr_claimed - 1].hi = iv[k].hi;
			} else if (nr_claimed < QKX_MAX_EXTRA) {
				claimed[nr_claimed].lo = iv[k].lo;
				claimed[nr_claimed].hi = iv[k].hi;
				nr_claimed++;
			} else {
				release(iv[k].lo >> PAGE_SHIFT, (iv[k].hi - iv[k].lo) >> PAGE_SHIFT);
				got -= iv[k].hi - iv[k].lo;
			}
		}
	}
	while (nr_claimed > limit) {
		unsigned int m = 0;

		for (i = 1; i < nr_claimed; i++)
			if (claimed[i].hi - claimed[i].lo < claimed[m].hi - claimed[m].lo)
				m = i;
		release(claimed[m].lo >> PAGE_SHIFT, (claimed[m].hi - claimed[m].lo) >> PAGE_SHIFT);
		got -= claimed[m].hi - claimed[m].lo;
		memmove(&claimed[m], &claimed[m + 1], (nr_claimed - m - 1) * sizeof(claimed[0]));
		nr_claimed--;
	}
	kvfree(bm);
	pr_info("quest_kexec: extra claim: %llu MiB in %u range(s) (step %u KiB, %u pass limit)\n", got >> 20, nr_claimed, claim_step_kb, claim_passes);
	pr_info("quest_kexec: census (steps): movable %u unmovable %u reclaimable %u other(cma/...) %u, reserved/zone-edge skipped %u\n", census[0], census[1], census[2], census[3], skip_res);
	pr_info("quest_kexec: tried/claimed: movable %u/%u unmovable %u/%u reclaimable %u/%u; refused: busy(pinned/in-use) %u nomem %u inval %u other %u\n",
		tried[0], okc[0], tried[1], okc[1], tried[2], okc[2], e_busy, e_nomem, e_inval, e_other);
	for (i = 0; i < nr_claimed; i++)
		pr_info("quest_kexec:   extra [%llx,%llx)\n", claimed[i].lo, claimed[i].hi);
	return got >= (u64)256 << 20 ? 0 : -ENOMEM;
}

/* inherit: after the jump Horizon is gone, so memory it still used is free as well. What must stay out is RAM that the hypervisor/TrustZone or a device
 * still uses. Such buffers are raw page allocations without any type, so only pages whose type proves that they are ordinary memory are accepted:
 * free pages, page cache/app memory that nobody has pinned, and page tables of processes. Slab is counted but never taken (USB and network buffers live there). */
enum { QKX_FREE, QKX_LRU, QKX_TABLE, QKX_SLAB, QKX_RESERVED, QKX_CMA, QKX_RAW, QKX_MEMMAP, QKX_KINDS };

struct qkx_cma {			/* struct cma in mm/cma.h */
	unsigned long base_pfn, count, *bitmap;
	unsigned int order_per_bit;
	struct mutex lock;
#ifdef CONFIG_CMA_DEBUGFS
	struct hlist_head mem_head;
	spinlock_t mem_head_lock;
#endif
	const char *name;
};

/* CMA memory belongs to a driver only while the driver has allocated it; otherwise Horizon uses it for free and movable pages like any other. An area counts as ordinary memory if
 * nothing at all is allocated in it: the areas for DSPs, TrustZone and Wi-Fi firmware have allocations, and parts of them are locked against the CPU. */
static bool qkx_cma_idle(unsigned long pfn)
{
	struct qkx_cma *areas = (void *)lookup("cma_areas");
	unsigned int *nr = (void *)lookup("cma_area_count"), i;

	if (!(inherit_more & 1) || !areas || !nr)
		return false;
	for (i = 0; i < *nr; i++)
		if (pfn >= areas[i].base_pfn && pfn < areas[i].base_pfn + areas[i].count)
			return areas[i].bitmap && bitmap_empty(areas[i].bitmap, areas[i].count >> areas[i].order_per_bit);
	return false;
}

/* The pages that hold Horizon's struct page array: reserved since boot, written all the time, and of no use to anybody after the jump. */
static unsigned long *memmap_map;
static void qkx_find_memmap(unsigned long base, unsigned long end)
{
	unsigned long pfn, va, last = 0, n = 0;

	if (!(inherit_more & 2) || memmap_map)
		return;
	memmap_map = vzalloc(BITS_TO_LONGS(end - base) * sizeof(long));
	if (!memmap_map)
		return;
	for (pfn = base; pfn < end; pfn++) {
		u64 par;
		unsigned long flags;

		if (!pfn_valid(pfn))
			continue;
		va = (unsigned long)pfn_to_page(pfn) & PAGE_MASK;
		if (va == last)
			continue;
		last = va;
		local_irq_save(flags);
		asm volatile("at s1e1r, %1\n\tisb\n\tmrs %0, par_el1" : "=r" (par) : "r" (va));
		local_irq_restore(flags);
		if (par & 1)
			continue;
		va = (par & GENMASK_ULL(47, 12)) >> PAGE_SHIFT;
		if (va >= base && va < end && pfn_valid(va) && PageReserved(pfn_to_page(va)) && !test_and_set_bit(va - base, memmap_map))
			n++;
	}
	pr_info("quest_kexec: Horizon's page array: %lu MiB\n", n >> 8);
}

static int qkx_page_kind(unsigned long pfn)
{
	struct page *page = pfn_to_page(pfn), *head;

	if (PageReserved(page))
		return QKX_RESERVED;
	if (PageBuddy(page))
		return QKX_FREE;
	if (PageTable(page))
		return QKX_TABLE;
	head = compound_head(page);
	if (PageSlab(head))
		return QKX_SLAB;
	if (PageLRU(head) && !PageLocked(head) && !PageWriteback(head) && !PageUnevictable(head) &&
	    (PageCompound(head) || page_count(head) <= page_mapcount(head) + 2 + !!page_has_private(head)))
		return QKX_LRU;
	return QKX_RAW;
}

static bool qkx_kind_ok(int kind)
{
	return kind == QKX_FREE || kind == QKX_LRU || kind == QKX_TABLE || kind == QKX_MEMMAP;
}

/* One bit per page that may be handed over. Free pages: only the first page of a free chunk carries the mark, so whole chunks are set. */
static void qkx_inherit_scan(unsigned long *map, unsigned long base, unsigned long end, unsigned long *count)
{
	unsigned long (*block_flags)(struct page *, unsigned long, unsigned long, unsigned long) = (void *)lookup("get_pfnblock_flags_mask");
	unsigned long pfn = base, n, k;
	bool cma = false;
	int kind;

	while (pfn < end) {
		if (!pfn_valid(pfn)) {
			pfn++;
			continue;
		}
		if (pfn == base || !(pfn & (pageblock_nr_pages - 1)))
			cma = block_flags(pfn_to_page(pfn), pfn, PB_migrate_end, MIGRATETYPE_MASK) > MIGRATE_RECLAIMABLE && !qkx_cma_idle(pfn);
		n = 1;
		kind = qkx_page_kind(pfn);
		if (kind == QKX_RESERVED && memmap_map && test_bit(pfn - base, memmap_map))
			kind = QKX_MEMMAP;
		if (kind == QKX_FREE) {
			unsigned long order = READ_ONCE(page_private(pfn_to_page(pfn)));

			if (order < MAX_ORDER && IS_ALIGNED(pfn, 1UL << order))
				n = min(1UL << order, end - pfn);
		}
		if (cma)
			kind = QKX_CMA;
		if (count)
			count[kind] += n;
		if (qkx_kind_ok(kind))
			for (k = 0; k < n; k++)
				__set_bit(pfn - base + k, map);
		pfn += n;
	}
}

static bool qkx_is_claimed(u64 pa, unsigned int *hint)
{
	while (*hint < nr_claimed && claimed[*hint].hi <= pa)
		(*hint)++;
	return (*hint < nr_claimed && claimed[*hint].lo <= pa) || (pa >= destination_lo && pa < destination_hi);
}

/* Inventory of everything that is NOT handed over, for finding more of it: per CMA area, by kind of page, and by the driver that owns vmalloc memory. Only reads. */
enum { QKC_FREE, QKC_LRU, QKC_LRU_BUSY, QKC_TABLE, QKC_SLAB, QKC_RES, QKC_ZS, QKC_KMEMCG, QKC_USER, QKC_ZEROREF, QKC_VMALLOC, QKC_COMPOUND, QKC_REST, QKC_KINDS };
static const char * const qkc_names[QKC_KINDS] = { "free", "apps/files", "apps/files busy", "page tables", "slab", "reserved", "movable driver (zram)", "process kernel memory",
	"mapped by programs", "refcount 0", "vmalloc", "other compound", "other single" };

static int qkx_census_kind(unsigned long pfn, const unsigned long *vm_map, unsigned long base)
{
	struct page *page = pfn_to_page(pfn), *head = compound_head(page);

	switch (qkx_page_kind(pfn)) {
	case QKX_FREE: return QKC_FREE;
	case QKX_LRU: return QKC_LRU;
	case QKX_TABLE: return QKC_TABLE;
	case QKX_SLAB: return QKC_SLAB;
	case QKX_RESERVED: return QKC_RES;
	}
	if (PageLRU(head))
		return QKC_LRU_BUSY;
	if (__PageMovable(head))
		return QKC_ZS;
	if (test_bit(pfn - base, vm_map))
		return QKC_VMALLOC;
	if (PageKmemcg(head))
		return QKC_KMEMCG;
	if (page_mapcount(page) > 0)
		return QKC_USER;
	if (!page_count(head))
		return QKC_ZEROREF;
	return PageCompound(page) ? QKC_COMPOUND : QKC_REST;
}

/* in which step Linux could take a kind over later: 0 never, 1 ordinary pages in CMA, 2 kernel-only memory, 3 slab, 4 pages still held by programs, 5 unknown owners */
static int qkx_census_step(int kind, bool cma)
{
	switch (kind) {
	case QKC_FREE: case QKC_LRU: case QKC_TABLE: return cma ? 1 : 0;	/* outside CMA inherit= has them */
	case QKC_ZS: case QKC_KMEMCG: case QKC_VMALLOC: return 2;
	case QKC_SLAB: return 3;
	case QKC_LRU_BUSY: case QKC_USER: return 4;
	case QKC_ZEROREF:	/* the tail of a multi-page allocation */
	case QKC_COMPOUND: case QKC_REST: return 5;
	}
	return 0;
}

/* In which step Linux may take a page over that is not handed over directly; 0 = never. Ordered from safe to unknown. */
enum { QKL_NEVER, QKL_LEFTOVER, QKL_KERNEL, QKL_SLAB, QKL_BUSY, QKL_BUFFER, QKL_CMA_FREE, QKL_RESERVED, QKL_UNKNOWN };
static int qkx_late_step(unsigned long pfn, unsigned long base, struct qkx_cma *areas, unsigned int na)
{
	unsigned int a;

	for (a = 0; a < na; a++)
		if (pfn >= areas[a].base_pfn && pfn < areas[a].base_pfn + areas[a].count) {
			if (!areas[a].bitmap || (areas[a].name && strstr(areas[a].name, "wlan")) ||
			    test_bit((pfn - areas[a].base_pfn) >> areas[a].order_per_bit, areas[a].bitmap))
				return QKL_NEVER;	/* firmware has or had it; the Wi-Fi area is locked as a whole */
			return QKL_CMA_FREE;
		}
	if (test_bit(pfn - base, late_secure))
		return QKL_NEVER;
	switch (qkx_census_kind(pfn, late_vm_map, base)) {
	case QKC_FREE: case QKC_LRU: case QKC_TABLE: return QKL_LEFTOVER;
	case QKC_ZS: case QKC_KMEMCG: case QKC_VMALLOC: return QKL_KERNEL;
	case QKC_SLAB: return QKL_SLAB;
	case QKC_LRU_BUSY: return QKL_BUSY;
	case QKC_RES: return memmap_map && test_bit(pfn - base, memmap_map) ? QKL_LEFTOVER : QKL_RESERVED;
	}
	return test_bit(pfn - base, late_known) ? QKL_BUFFER : QKL_UNKNOWN;
}

static void qkx_census(void)
{
	u32 runs[6][3] = { { 0 } }, mib[6][3] = { { 0 } };	/* pieces of 4K+, 16K+, 64K+ */
	unsigned long run = 0;
	int step, last = 0;
	unsigned long base = claim_lo >> PAGE_SHIFT, end = claim_hi >> PAGE_SHIFT, pfn, n, i, k;
	unsigned long *vm_map = vzalloc(BITS_TO_LONGS(end - base) * sizeof(long)), (*cnt)[QKC_KINDS];
	struct { const void *caller; unsigned long pages; } *who;
	struct qkx_cma *areas = (void *)lookup("cma_areas");
	unsigned int *nr_areas = (void *)lookup("cma_area_count"), na, nwho = 0, hint = 0;
	struct list_head *vmas = (void *)lookup("vmap_area_list");
	spinlock_t *vma_lock = (void *)lookup("vmap_area_lock");
	struct vmap_area *va;
	char line[200];

	na = areas && nr_areas ? min(*nr_areas, 20U) : 0;
	cnt = vzalloc(sizeof(*cnt) * (na + 1));
	who = vzalloc(sizeof(*who) * 512);
	if (!vm_map || !cnt || !who)
		goto out;
	if (vmas && vma_lock) {
		spin_lock(vma_lock);
		list_for_each_entry(va, vmas, list) {
			struct vm_struct *vm = va->flags & 0x04 /* VM_VM_AREA: else va->vm is not set */ ? va->vm : NULL;

			if (!vm || !vm->pages || !(vm->flags & (VM_ALLOC | VM_MAP)) || (vm->flags & VM_UNINITIALIZED))
				continue;
			n = 0;
			for (i = 0; i < vm->nr_pages; i++) {
				if (!vm->pages[i])
					continue;
				pfn = page_to_pfn(vm->pages[i]);
				if (pfn >= base && pfn < end && !test_and_set_bit(pfn - base, vm_map))
					n++;
			}
			for (k = 0; k < nwho && who[k].caller != vm->caller; k++)
				;
			if (k < 512) {
				if (k == nwho)
					nwho++;
				who[k].caller = vm->caller;
				who[k].pages += n;
			}
		}
		spin_unlock(vma_lock);
	}
	for (pfn = base; pfn < end; pfn += n) {
		unsigned int a;
		int kind;

		n = 1;
		if (!pfn_valid(pfn) || qkx_is_claimed((u64)pfn << PAGE_SHIFT, &hint)) {
			step = 0;
			goto count;
		}
		for (a = 0; a < na; a++)
			if (pfn >= areas[a].base_pfn && pfn < areas[a].base_pfn + areas[a].count)
				break;
		kind = qkx_census_kind(pfn, vm_map, base);
		if (kind == QKC_FREE) {
			unsigned long order = READ_ONCE(page_private(pfn_to_page(pfn)));

			if (order < MAX_ORDER && IS_ALIGNED(pfn, 1UL << order))
				n = min(1UL << order, end - pfn);
		}
		cnt[a][kind] += n;
		step = qkx_census_step(kind, a < na);
count:
		if (step != last) {
			for (k = 0; last && k < 3; k++)
				if (run >= 1UL << (2 * k)) {
					runs[last][k]++;
					mib[last][k] += run;
				}
			run = 0;
			last = step;
		}
		run += n;
	}
	for (i = 1; i < 6; i++)
		pr_emerg("quest_kexec: left: step %lu: %u MiB in %u pieces; 16K+ %u MiB in %u; 64K+ %u MiB in %u\n", i, mib[i][0] >> 8, runs[i][0], mib[i][1] >> 8, runs[i][1], mib[i][2] >> 8, runs[i][2]);
	for (i = 0; i <= na; i++) {
		int l = 0;

		for (k = 0; k < QKC_KINDS; k++)
			if (cnt[i][k] >= 64)
				l += scnprintf(line + l, sizeof(line) - l, "%s %lu.%lu, ", qkc_names[k], cnt[i][k] >> 8, (cnt[i][k] & 255) * 10 >> 8);
		if (i < na)
			pr_emerg("quest_kexec: left: cma %s [%llx +%lu MiB, %d allocated]: %s\n", areas[i].name ?: "?", (u64)areas[i].base_pfn << PAGE_SHIFT, areas[i].count >> 8,
				 areas[i].bitmap ? bitmap_weight(areas[i].bitmap, areas[i].count >> areas[i].order_per_bit) << areas[i].order_per_bit : -1, line);
		else
			pr_emerg("quest_kexec: left: normal memory (MiB): %s\n", line);
	}
	for (i = 0; i < 24; i++) {	/* the largest owners */
		unsigned long best = 0, m = 0;

		for (k = 0; k < nwho; k++)
			if (who[k].pages > best) {
				best = who[k].pages;
				m = k;
			}
		if (best < 128)
			break;
		pr_emerg("quest_kexec: left: vmalloc %lu KiB by %pS\n", best << 2, who[m].caller);
		who[m].pages = 0;
	}
	if (inherit && !late_vm_map) {
		late_vm_map = vm_map;
		vm_map = NULL;
		late_step = vzalloc(end - base);
		late_known = vzalloc(BITS_TO_LONGS(end - base) * sizeof(long));
		late_secure = vzalloc(BITS_TO_LONGS(end - base) * sizeof(long));
		if (late_known && late_secure) {
			unsigned long why[5] = { 0 };

			qkx_owners(late_known, late_secure, base, end, lookup);
			hint = 0;
			for (pfn = base; pfn < end; pfn++) {	/* what nobody explains */
				struct page *page;

				if (!pfn_valid(pfn) || qkx_is_claimed((u64)pfn << PAGE_SHIFT, &hint) || qkx_late_step(pfn, base, areas, na) != QKL_UNKNOWN)
					continue;
				page = pfn_to_page(pfn);
				why[0]++;
				why[1] += PageCompound(page);
				why[2] += !page_count(page);
				why[3] += !PageCompound(page) && page->mapping;
				why[4] += page_mapcount(page) > 0;
			}
			pr_emerg("quest_kexec: owners: unexplained %lu MiB, compound %lu, refcount 0 %lu, with mapping %lu, mapped %lu\n",
				 why[0] >> 8, why[1] >> 8, why[2] >> 8, why[3] >> 8, why[4] >> 8);
		}
	}
out:
	vfree(who);
	vfree(cnt);
	vfree(vm_map);
}

/* Runs right after the last check of the inherited pieces, which has cleared late_step[] for what Linux gets directly. */
static void qkx_late_write(unsigned int i, u64 lo, u64 size)
{
	__be64 v[2] = { cpu_to_be64(lo), cpu_to_be64(size) };
	unsigned int k;

	for (k = 0; k < sizeof(v); k++) {
		u64 off = staged_late_off + 16ULL * i + k;

		staged_late[off >> PAGE_SHIFT][off & ~PAGE_MASK] = ((u8 *)v)[k];
	}
}

static void qkx_late_table(void)
{
	unsigned long base = claim_lo >> PAGE_SHIFT, end = claim_hi >> PAGE_SHIFT, pfn, n, k, run, min_run;
	static unsigned int runs_of[65];		/* pieces by length in pages, 64 = longer */
	struct qkx_cma *areas = (void *)lookup("cma_areas");
	unsigned int *nr = (void *)lookup("cma_area_count"), na = areas && nr ? *nr : 0, i, total = 0, hint = 0;
	u64 mib[9] = { 0 };

	memset(late_step, 0, end - base);
	for (pfn = base; pfn < end; pfn += n) {
		int step;

		n = 1;
		if (!pfn_valid(pfn) || qkx_is_claimed((u64)pfn << PAGE_SHIFT, &hint))
			continue;
		step = qkx_late_step(pfn, base, areas, na);
		if (PageBuddy(pfn_to_page(pfn))) {
			unsigned long order = READ_ONCE(page_private(pfn_to_page(pfn)));

			if (order < MAX_ORDER && IS_ALIGNED(pfn, 1UL << order))
				n = min(1UL << order, end - pfn);
		}
		for (k = 0; k < n; k++)
			late_step[pfn - base + k] = step;
	}
	for (i = 0; i < nr_owned; i++) {		/* our own staging copies */
		pfn = page_to_pfn(owned[i]);
		if (pfn >= base && pfn < end && late_step[pfn - base])
			late_step[pfn - base] = QKL_LEFTOVER;
	}
	for (i = 0; i < nr_inherited; i++)
		if (inherited[i].hi > inherited[i].lo)
			memset(late_step + (inherited[i].lo >> PAGE_SHIFT) - base, 0, (inherited[i].hi - inherited[i].lo) >> PAGE_SHIFT);
	for (pfn = base; pfn < end; pfn += run) {
		for (run = 1; pfn + run < end && late_step[pfn + run - base] == late_step[pfn - base]; run++)
			;
		if (late_step[pfn - base])
			runs_of[min(run, 64UL)]++;
	}
	for (min_run = 64; min_run > 1 && total + runs_of[min_run] + runs_of[min_run - 1] <= QKX_LATE_ENTRIES; min_run--)
		total += runs_of[min_run];
	for (i = 0, pfn = base; pfn < end && i < QKX_LATE_ENTRIES; pfn += run) {
		u8 step = late_step[pfn - base];

		for (run = 1; pfn + run < end && late_step[pfn + run - base] == step; run++)
			;
		if (!step || run < min_run)
			continue;
		qkx_late_write(i++, ((u64)pfn << PAGE_SHIFT) | step, (u64)run << PAGE_SHIFT);
		mib[step] += run;
	}
	pr_emerg("quest_kexec: late: %u pieces of %lu KiB and up; MiB by step: leftovers %llu, kernel %llu, slab %llu, busy %llu, buffers %llu, free cma %llu, reserved %llu, unknown %llu\n", i, min_run << 2,
		 mib[1] >> 8, mib[2] >> 8, mib[3] >> 8, mib[4] >> 8, mib[5] >> 8, mib[6] >> 8, mib[7] >> 8, mib[8] >> 8);
}

/* Runs after the claim. Reports what is there in every mode; keeps the largest pieces when inherit=1. */
static int qkx_inherit(void)
{
	unsigned long base = claim_lo >> PAGE_SHIFT, end = claim_hi >> PAGE_SHIFT, count[QKX_KINDS] = { 0 }, pfn, run = 0;
	unsigned long *map = vzalloc(BITS_TO_LONGS(end - base) * sizeof(long));
	unsigned int hint = 0, runs = 0, room = QKX_MEM_ENTRIES - 1 - nr_claimed, i, m;
	u64 all = 0, kept = 0, hist[5] = { 0 };

	if (!map)
		return -ENOMEM;
	if (!lookup("get_pfnblock_flags_mask")) {
		vfree(map);
		return -ENOENT;
	}
	qkx_find_memmap(base, end);
	qkx_inherit_scan(map, base, end, count);
	for (pfn = base; pfn <= end; pfn++) {
		u64 lo, len;

		if (pfn < end && test_bit(pfn - base, map) && !qkx_is_claimed((u64)pfn << PAGE_SHIFT, &hint)) {
			run++;
			continue;
		}
		if (!run)
			continue;
		len = (u64)run << PAGE_SHIFT;
		lo = ((u64)pfn << PAGE_SHIFT) - len;
		run = 0;
		hist[len < SZ_16K ? 0 : len < SZ_64K ? 1 : len < SZ_256K ? 2 : len < SZ_1M ? 3 : 4] += len;
		if (len < ((u64)inherit_min_kb << 10))
			continue;
		runs++;
		all += len;
		if (!inherit)
			continue;
		if (nr_inherited < room) {
			m = nr_inherited++;
		} else {			/* full: replace the smallest one */
			for (m = 0, i = 1; i < nr_inherited; i++)
				if (inherited[i].hi - inherited[i].lo < inherited[m].hi - inherited[m].lo)
					m = i;
			if (!nr_inherited || inherited[m].hi - inherited[m].lo >= len)
				continue;
		}
		inherited[m].lo = lo;
		inherited[m].hi = lo + len;
	}
	vfree(map);
	for (i = 0; i < nr_inherited; i++)
		kept += inherited[i].hi - inherited[i].lo;
	pr_info("quest_kexec: RAM by type (MiB): free %lu, apps+files %lu, page tables %lu, slab %lu, reserved %lu, cma/isolated %lu, raw kernel/claimed %lu, page array %lu\n",
		count[QKX_FREE] >> 8, count[QKX_LRU] >> 8, count[QKX_TABLE] >> 8, count[QKX_SLAB] >> 8, count[QKX_RESERVED] >> 8, count[QKX_CMA] >> 8, count[QKX_RAW] >> 8, count[QKX_MEMMAP] >> 8);
	pr_info("quest_kexec: usable leftovers by piece size (MiB): <16K %llu, <64K %llu, <256K %llu, <1M %llu, larger %llu\n",
		hist[0] >> 20, hist[1] >> 20, hist[2] >> 20, hist[3] >> 20, hist[4] >> 20);
	pr_info("quest_kexec: inherit %s: %llu MiB in %u piece(s) of %u KiB and up, %llu MiB in %u piece(s) fit the memory map\n",
		inherit ? "on" : "off (measured only)", all >> 20, runs, inherit_min_kb, kept >> 20, nr_inherited);
	return 0;
}

/* Last moment before the jump: one CPU, interrupts off, nothing allocates any more. Pages may have changed hands since the scan (some now hold our own staging
 * copies, which are free again once Linux runs). Every piece is checked again and cut down to its longest part that is still ordinary memory. */
static unsigned long *inherit_map;
static void qkx_inherit_recheck(void)
{
	unsigned long base = claim_lo >> PAGE_SHIFT, end = claim_hi >> PAGE_SHIFT, pfn;
	unsigned int i, k, dropped = 0;
	u64 total = 0;

	if (!nr_inherited)
		return;
	qkx_inherit_scan(inherit_map, base, end, NULL);
	for (i = 0; i < nr_owned; i++) {
		pfn = page_to_pfn(owned[i]);
		if (pfn >= base && pfn < end)
			__set_bit(pfn - base, inherit_map);
	}
	for (i = 0; i < nr_inherited; i++) {
		unsigned long lo = inherited[i].lo >> PAGE_SHIFT, hi = inherited[i].hi >> PAGE_SHIFT, best = lo, best_n = 0, n = 0;
		__be64 v[2];

		for (pfn = lo; pfn < hi; pfn++) {
			n = test_bit(pfn - base, inherit_map) ? n + 1 : 0;
			if (n > best_n) {
				best_n = n;
				best = pfn + 1 - n;
			}
		}
		if (best_n < 4)
			best_n = 0;
		if (best_n != hi - lo)
			dropped++;
		total += (u64)best_n << PAGE_SHIFT;
		inherited[i].lo = (u64)best << PAGE_SHIFT;
		inherited[i].hi = (u64)(best + best_n) << PAGE_SHIFT;
		v[0] = cpu_to_be64((u64)best << PAGE_SHIFT);
		v[1] = cpu_to_be64((u64)best_n << PAGE_SHIFT);	/* size 0: Linux skips the entry */
		for (k = 0; k < sizeof(v); k++) {
			u64 off = staged_reg_off + 16ULL * (mem_entry_first + i) + k;

			staged_reg[off >> PAGE_SHIFT][off & ~PAGE_MASK] = ((u8 *)v)[k];
		}
	}
	pr_emerg("quest_kexec: inherit: %llu MiB in %u piece(s) handed over, %u changed since the scan\n", total >> 20, nr_inherited, dropped);
	if (have_late)
		qkx_late_table();
}

/* Rewrite the DTB memory node's placeholder reg (64 x <addr size>, tagged with a magic) to the
 * real Linux RAM: the payload destination plus every claimed range. */
static int qkx_patch_memory(u8 *b, u64 size)
{
	u64 i;
	u8 *p = NULL;
	unsigned int n = 0;

	for (i = 0; i + 16 * QKX_MEM_ENTRIES <= size; i += 4) {
		if (get_unaligned_be32(b + i) == QKX_MEM_MAGIC0 &&
		    get_unaligned_be32(b + i + 4) == QKX_MEM_MAGIC1 &&
		    get_unaligned_be32(b + i + 16 * (QKX_MEM_ENTRIES - 1)) == QKX_MEM_MAGIC0) {
			p = b + i;
			break;
		}
	}
	if (!p)
		return -ENOENT;
	memset(p, 0, 16 * QKX_MEM_ENTRIES);
	put_unaligned_be64(destination_lo, p);
	put_unaligned_be64(destination_hi - destination_lo, p + 8);
	n = 1;
	for (i = 0; i < nr_claimed && n < QKX_MEM_ENTRIES; i++, n++) {
		put_unaligned_be64(claimed[i].lo, p + 16 * n);
		put_unaligned_be64(claimed[i].hi - claimed[i].lo, p + 16 * n + 8);
	}
	mem_entry_first = n;
	staged_reg_off = p - b;		/* offset in the DTB; made relative to its first staged page once staged */
	for (i = 0; i < nr_inherited && n < QKX_MEM_ENTRIES; i++, n++) {
		put_unaligned_be64(inherited[i].lo, p + 16 * n);
		put_unaligned_be64(inherited[i].hi - inherited[i].lo, p + 16 * n + 8);
	}
	nr_inherited = i;
	pr_info("quest_kexec: DTB memory node patched with %u range(s)\n", n);
	for (i = 0; i + 16 * QKX_LATE_ENTRIES <= size; i += 4)
		if (get_unaligned_be32(b + i) == QKX_MEM_MAGIC0 && get_unaligned_be32(b + i + 4) == QKX_LATE_MAGIC1 &&
		    get_unaligned_be32(b + i + 16 * (QKX_LATE_ENTRIES - 1)) == QKX_MEM_MAGIC0) {
			memset(b + i, 0, 16 * QKX_LATE_ENTRIES);
			staged_late_off = i;
			have_late = nr_inherited && late_step && late_vm_map && late_known && late_secure;
			break;
		}
	return 0;
}

/* Hold rejected pages until unload: do not allocate/free the same page forever. */
static void *qkx_page(void)
{
	while (nr_owned < QKX_MAX_PAGES) {
		struct page *page = alloc_page(GFP_KERNEL | __GFP_ZERO | __GFP_RETRY_MAYFAIL);
		phys_addr_t pa;
		if (!page)
			return NULL;
		owned[nr_owned++] = page;
		pa = page_to_phys(page);
		if (pa < destination_lo || pa >= destination_hi)
			return page_address(page);
	}
	return NULL;
}

static int qkx_add(void *source, u64 dest)
{
	unsigned int n;
	if (!last_desc || last_desc->count == QKX_DESC_COUNT) {
		struct qkx_desc *d = qkx_page();
		if (!d)
			return -ENOMEM;
		if (last_desc)
			last_desc->next = virt_to_phys(d);
		else
			first_desc = d;
		last_desc = d;
	}
	n = last_desc->count++;
	last_desc->entry[n].source = virt_to_phys(source);
	last_desc->entry[n].destination = dest;
	nr_copies++;
	return 0;
}

/* Remember which staged pages hold the memory node, so that the last check can still change it. */
static int qkx_find_staged(u64 size, u8 **pages, unsigned int max, u64 *off, u64 len)
{
	u64 first = payload_dtb + (*off & PAGE_MASK);
	struct qkx_desc *d;
	unsigned int i, found = 0;

	for (d = first_desc; d; d = d->next ? phys_to_virt(d->next) : NULL)
		for (i = 0; i < d->count; i++) {
			u64 dest = d->entry[i].destination;

			if (dest >= first && dest < first + (u64)max * PAGE_SIZE && dest < payload_dtb + size) {
				pages[(dest - first) >> PAGE_SHIFT] = phys_to_virt(d->entry[i].source);
				found++;
			}
		}
	*off &= ~PAGE_MASK;
	for (i = 0; i <= (*off + len - 1) >> PAGE_SHIFT; i++)
		if (!pages[i])
			return -ENOENT;
	pr_info("quest_kexec: memory map is in %u staged page(s)\n", found);
	return 0;
}

static struct file *qkx_open(const char *path)
{
	struct file *f;
	const char *base;
	int ret;
	if (strncmp(path, "/data/local/tmp/", 16))
		return ERR_PTR(-EPERM);
	base = path + 16;
	if (!*base || strchr(base, '/') || !strcmp(base, ".") || !strcmp(base, ".."))
		return ERR_PTR(-EPERM);
	f = filp_open(path, O_RDONLY | O_NOFOLLOW, 0);
	if (IS_ERR(f))
		return f;
	if (!S_ISREG(file_inode(f)->i_mode)) {
		filp_close(f, NULL);
		return ERR_PTR(-EINVAL);
	}
	/* Keep sizes, headers and staging reads under the same write exclusion. */
	ret = deny_write_access(f);
	if (ret) {
		filp_close(f, NULL);
		return ERR_PTR(ret);
	}
	return f;
}

static int qkx_read(struct file *f, void *buf, size_t size, loff_t *pos)
{
	while (size) {
		ssize_t n = kernel_read(f, buf, size, pos);
		if (n <= 0)
			return n < 0 ? n : -EIO;
		buf += n;
		size -= n;
	}
	return 0;
}

static int qkx_stage(struct file *f, u64 dest, u64 file_size, u64 mem_size,
		     const void *buffer)
{
	loff_t pos = 0;
	u64 off;
	u32 crc = ~0U;
	for (off = 0; off < mem_size; off += PAGE_SIZE) {
		void *page = qkx_page();
		int ret;
		if (!page)
			return -ENOMEM;
		if (off < file_size) {
			if (buffer) {
				memcpy(page, buffer + off, min_t(u64, PAGE_SIZE, file_size - off));
				ret = 0;
			} else {
				ret = qkx_read(f, page, min_t(u64, PAGE_SIZE, file_size - off), &pos);
			}
			if (ret)
				return ret;
			crc = crc32_le(crc, page, min_t(u64, PAGE_SIZE, file_size - off));
		}
		ret = qkx_add(page, dest + off);
		if (ret)
			return ret;
	}
	pr_info("quest_kexec: segment dest=%llx file=%llu memory=%llu crc32=%08x\n",
		dest, file_size, mem_size, crc ^ ~0U);
	return 0;
}

static int qkx_ram_cb(struct resource *res, void *arg)
{
	/* walk_system_ram_res uses inclusive ends. */
	if (res->start <= destination_lo && res->end >= destination_hi - 1)
		ram_found = true;
	return 0;
}

static int qkx_identity_map(void)
{
	u64 *pgd, *pud;
	phys_addr_t pa;
	size_t len = qkx_reloc_end - qkx_reloc_start;
	BUILD_BUG_ON(PAGE_SIZE != 4096);
	BUILD_BUG_ON(CONFIG_ARM64_VA_BITS != 39);
	if (len > PAGE_SIZE)
		return -E2BIG;
	code_page = qkx_page();
	pgd_page = qkx_page();
	pud = qkx_page();
	if (!code_page || !pgd_page || !pud)
		return -ENOMEM;
	pgd = pgd_page;
	pa = virt_to_phys(code_page);
	/* 39-bit/4K: L1 table points to L2 table, which maps one 2M block. */
	pgd[(pa >> 30) & 511] = virt_to_phys(pud) | PUD_TYPE_TABLE;
	pud[(pa >> 21) & 511] = (pa & PMD_MASK) | PMD_TYPE_SECT |
		PMD_SECT_AF | PMD_SECT_S | PMD_ATTRINDX(MT_NORMAL);
	memcpy(code_page, qkx_reloc_start, len);
	return 0;
}

static void qkx_release(void)
{
	while (nr_owned)
		__free_page(owned[--nr_owned]);
	vfree(owned);
	owned = NULL;
	vfree(inherit_map);
	inherit_map = NULL;
	vfree(memmap_map);
	memmap_map = NULL;
	vfree(late_vm_map);
	late_vm_map = NULL;
	vfree(late_step);
	late_step = NULL;
	vfree(late_known);
	late_known = NULL;
	vfree(late_secure);
	late_secure = NULL;
	nr_inherited = 0;
	first_desc = last_desc = NULL;
	while (nr_claimed) {
		nr_claimed--;
		if (release_extra)
			release_extra(claimed[nr_claimed].lo >> PAGE_SHIFT,
				      (claimed[nr_claimed].hi - claimed[nr_claimed].lo) >> PAGE_SHIFT);
	}
	if (destination_owned) {
		release_destination(destination_lo >> PAGE_SHIFT,
			(destination_hi - destination_lo) >> PAGE_SHIFT);
		destination_owned = false;
		release_destination = NULL;
	}
}

static int qkx_validate_ram(void)
{
	int (*walk_ram)(u64, u64, void *, int (*)(struct resource *, void *));
	const char *model;
	u64 start, elapsed;
	int ret;

	if (of_property_read_string(of_root, "model", &model) ||
	    strncmp(model, "Hollywood", 9))
		return -ENODEV;
	ret = qkx_select_destination(ram_base ? ram_base : QKX_LO,
				     ram_bytes ? ram_bytes : QKX_HI - QKX_LO);
	if (ret)
		return ret;
	ret = qkx_resolve();
	if (ret)
		return ret;
	walk_ram = (void *)lookup("walk_system_ram_res");
	if (!walk_ram)
		return -ENOENT;
	ret = walk_ram(destination_lo, destination_hi - 1, NULL, qkx_ram_cb);
	if (ret || !ram_found)
		return -ERANGE;
	if (ram_diagnose) {
		ret = qkx_ram_diag_start();
		if (ret)
			return ret;
	}
	/* One selected-range allocation attempt. No payload, CPU or PM operations.
	 * The native allocator may migrate/reclaim pages; never bypass refusal.
	 */
	start = ktime_get_ns();
	pr_info("quest_kexec: RAM validation range=[%llx,%llx)\n", destination_lo, destination_hi);
	ret = qkx_claim_destination();
	elapsed = ktime_get_ns() - start;
	pr_info("quest_kexec: RAM validation result=%d elapsed_ns=%llu owned=%u\n",
		ret, elapsed, destination_owned);
	qkx_release();
	if (ram_diagnose)
		qkx_ram_diag_stop();
	if (!ret)
		pr_info("quest_kexec: RAM validation released destination; no payload or shutdown\n");
	return ret;
}

static int qkx_test_transition(void);

static int qkx_test_cpus(void)
{
	int (*freeze)(int) = (void *)lookup("freeze_secondary_cpus");
	void (*restore)(void) = (void *)lookup("enable_nonboot_cpus");
	int (*down)(unsigned int) = (void *)lookup("cpu_down");
	int (*up)(unsigned int) = (void *)lookup("cpu_up");
	int (*affinity)(struct task_struct *, const struct cpumask *) =
		(void *)lookup("set_cpus_allowed_ptr");
	cpumask_t saved, online, removed;
	int ret, affinity_ret, cpu;
	if (!freeze || !restore || !affinity || !down || !up)
		return -ENOENT;
	cpumask_copy(&saved, &current->cpus_allowed);
	cpumask_copy(&online, cpu_online_mask);
	cpumask_clear(&removed);
	if (!cpu_online(0))
		return -ENODEV;
	ret = affinity(current, cpumask_of(0));
	if (ret)
		return ret;
	pr_info("quest_kexec: reversible CPU offline test begins; online=%u\n",
		num_online_cpus());
	if (test_cpus == 1) {
		ret = freeze(0);
	} else {
		for_each_cpu(cpu, &online) {
			if (!cpu)
				continue;
			ret = down(cpu);
			pr_info("quest_kexec: cpu_down(%d)=%d\n", cpu, ret);
			if (ret)
				break;
			cpumask_set_cpu(cpu, &removed);
		}
	}
	pr_info("quest_kexec: CPU freeze returned %d; online=%u\n", ret,
		num_online_cpus());
	if (!ret && preflight_only == 3) {
		if (num_online_cpus() != 1)
			ret = -EBUSY;
		else
			ret = qkx_test_transition();
	}
	/* Required even if freeze partially fails: balances hotplug disable. */
	if (test_cpus == 1) {
		restore();
	} else {
		for_each_cpu(cpu, &removed) {
			int up_ret = up(cpu);
			pr_info("quest_kexec: cpu_up(%d)=%d\n", cpu, up_ret);
			if (up_ret && !ret)
				ret = up_ret;
		}
	}
	if (!cpumask_equal(&online, cpu_online_mask) && !ret)
		ret = -EIO;
	affinity_ret = affinity(current, &saved);
	pr_info("quest_kexec: CPU restoration complete; online=%u affinity=%d result=%d\n",
		num_online_cpus(), affinity_ret, ret);
	return ret ? ret : affinity_ret;
}

static int qkx_test_full_copy(void)
{
	struct qkx_desc *src, *head = NULL, *prev = NULL, *d;
	unsigned int i, pages = 0, lists = 0;
	unsigned long flags, result;
	u64 start, elapsed;
	size_t len = qkx_reloc_end - qkx_reloc_start;
	size_t off = ALIGN(len, 16);
	size_t end_len = qkx_reloc_return_end - qkx_reloc_return_start;
	const unsigned long cookie = 0x514b5846554c4cUL;
	if (off + end_len > PAGE_SIZE || read_sysreg(CurrentEL) != 4)
		return -EINVAL;
	/* Clone the production descriptor chain but replace EVERY destination
	 * with a separately owned page. Original source/target descriptors stay
	 * untouched; the real boot destination is never accessed here.
	 */
	for (src = first_desc; src; src = src->next ? phys_to_virt(src->next) : NULL) {
		d = qkx_page();
		if (!d)
			return -ENOMEM;
		if (prev)
			prev->next = virt_to_phys(d);
		else
			head = d;
		prev = d;
		lists++;
		for (i = 0; i < src->count; i++) {
			void *dst = qkx_page();
			const u8 *s = phys_to_virt(src->entry[i].source);
			unsigned int j;
			if (!dst)
				return -ENOMEM;
			/* Every byte initially differs, including zero-filled tails. */
			for (j = 0; j < PAGE_SIZE; j++)
				((u8 *)dst)[j] = s[j] ^ 0xff;
			d->entry[i].source = src->entry[i].source;
			d->entry[i].destination = virt_to_phys(dst);
			d->count++;
			pages++;
		}
	}
	if (pages != nr_copies || !head)
		return -EINVAL;
	memset(code_page, 0, PAGE_SIZE);
	memcpy(code_page, qkx_reloc_start, len);
	memcpy(code_page + off, qkx_reloc_return_start, end_len);
	for (i = 0; i < nr_owned; i++)
		__flush_dcache_area(page_address(owned[i]), PAGE_SIZE);
	__flush_icache_range((unsigned long)code_page, (unsigned long)code_page + PAGE_SIZE);
	pr_emerg("quest_kexec: full scratch relocation starts: %u pages, %u descriptor pages\n",
		pages, lists);
	preempt_disable();
	local_irq_save(flags);
	start = ktime_get_ns();
	result = qkx_roundtrip(virt_to_phys(pgd_page), virt_to_phys(code_page),
		virt_to_phys(head), virt_to_phys(code_page) + off, cookie);
	elapsed = ktime_get_ns() - start;
	local_irq_restore(flags);
	preempt_enable();
	if (result != cookie)
		return -EIO;
	for (d = head; d; d = d->next ? phys_to_virt(d->next) : NULL)
		for (i = 0; i < d->count; i++)
			if (memcmp(phys_to_virt(d->entry[i].source),
				   phys_to_virt(d->entry[i].destination), PAGE_SIZE)) {
				pr_err("quest_kexec: full scratch copy mismatch\n");
				return -EIO;
			}
	pr_emerg("quest_kexec: full scratch relocation VERIFIED: %u pages, %u bytes, %llu us\n",
		pages, pages * (unsigned int)PAGE_SIZE, elapsed / 1000);
	return 0;
}

static int qkx_test_transition(void)
{
	unsigned long irq_flags, result;
	unsigned int i;
	size_t probe_len = qkx_probe_phys_end - qkx_probe_phys_start;
	size_t reloc_len = qkx_reloc_end - qkx_reloc_start;
	size_t return_len = qkx_reloc_return_end - qkx_reloc_return_start;
	size_t return_off = ALIGN(reloc_len, 16);
	struct qkx_desc *desc;
	void *source, *destination;
	const unsigned long cookie = 0x514b5852454c4f43UL; /* QKXRELOC */
	if (probe_len > PAGE_SIZE || return_off + return_len > PAGE_SIZE ||
	    read_sysreg(CurrentEL) != 4)
		return -EINVAL;
	memset(code_page, 0, PAGE_SIZE);
	memcpy(code_page, qkx_probe_phys_start, probe_len);
	for (i = 0; i < nr_owned; i++)
		__flush_dcache_area(page_address(owned[i]), PAGE_SIZE);
	__flush_icache_range((unsigned long)code_page, (unsigned long)code_page + PAGE_SIZE);
	pr_info("quest_kexec: testing reversible MMU-off roundtrip\n");
	preempt_disable();
	local_irq_save(irq_flags);
	result = qkx_roundtrip(virt_to_phys(pgd_page), virt_to_phys(code_page), 0, 0, 0);
	local_irq_restore(irq_flags);
	preempt_enable();
	pr_info("quest_kexec: physical roundtrip returned; disabled SCTLR flags=%lx\n", result);
	if (result)
		return -EIO;

	source = qkx_page();
	destination = qkx_page();
	desc = qkx_page();
	if (!source || !destination || !desc)
		return -ENOMEM;
	for (i = 0; i < PAGE_SIZE; i++)
		((u8 *)source)[i] = (u8)(i * 131 + 17);
	memset(destination, 0xa5, PAGE_SIZE);
	desc->count = 1;
	desc->entry[0].source = virt_to_phys(source);
	desc->entry[0].destination = virt_to_phys(destination);

	memset(code_page, 0, PAGE_SIZE);
	memcpy(code_page, qkx_reloc_start, reloc_len);
	memcpy(code_page + return_off, qkx_reloc_return_start, return_len);
	for (i = 0; i < nr_owned; i++)
		__flush_dcache_area(page_address(owned[i]), PAGE_SIZE);
	__flush_icache_range((unsigned long)code_page, (unsigned long)code_page + PAGE_SIZE);
	pr_info("quest_kexec: testing physical relocation loop on one scratch page\n");
	preempt_disable();
	local_irq_save(irq_flags);
	result = qkx_roundtrip(virt_to_phys(pgd_page), virt_to_phys(code_page),
		virt_to_phys(desc), virt_to_phys(code_page) + return_off, cookie);
	local_irq_restore(irq_flags);
	preempt_enable();
	if (result != cookie) {
		pr_err("quest_kexec: relocation returned wrong cookie: %lx\n", result);
		return -EIO;
	}
	if (memcmp(source, destination, PAGE_SIZE)) {
		pr_err("quest_kexec: scratch relocation data mismatch\n");
		return -EIO;
	}
	pr_info("quest_kexec: physical relocation loop returned and copied scratch page correctly\n");
	return 0;
}

/* This path is deliberately separate from staging. It has not been validated
 * on Quest firmware. In particular Qualcomm DMA and watchdog shutdown need a
 * device-specific review before using execute=1 on hardware.
 */
static void qkx_phase(unsigned int phase, const char *message, bool may_pause)
{
	pr_emerg("quest_kexec: PHASE %02u: %s\n", phase, message);
	if (may_pause && phase_delay_ms)
		msleep(phase_delay_ms);
}

static int qkx_match_syncboss(struct device *dev, void *unused)
{
	return dev->driver && dev->driver->name &&
		!strcmp(dev->driver->name, "syncboss_spi") &&
		of_device_is_compatible(dev->of_node, "meta,syncboss-spi");
}

static int qkx_disconnect_aop_qmp(struct device *dev,
		void (*shutdown)(struct mbox_chan *), void (*send_irq_fn)(void *))
{
	struct qkx_qmp_device *mdev = dev_get_drvdata(dev);
	struct qkx_qmp_mbox *mbox;
	unsigned int i, wait;

	if (!mdev || !shutdown || (!qmp_channels_only && !send_irq_fn) || !mdev->name)
		return -ENOENT;
	if (list_empty(&mdev->mboxes))
		return -ENODEV;

	list_for_each_entry(mbox, &mdev->mboxes, list) {
		u32 assigned = READ_ONCE(mbox->num_assigned);
		struct qkx_qmp_desc desc;

		if (!mbox->desc || assigned > mbox->ctrl.num_chans)
			return -EINVAL;
		pr_emerg("quest_kexec: QMP %s closing %u assigned channels state=%d\n",
			 mdev->name, assigned, READ_ONCE(mbox->local_state));
		for (i = 0; i < assigned; i++)
			shutdown(&mbox->ctrl.chans[i]);

		/* qmp_shutdown() completes asynchronously in the driver's RX worker. */
		for (wait = 0; wait < 100; wait++) {
			if (READ_ONCE(mbox->local_state) == QKX_QMP_LINK_CONNECTED)
				break;
			msleep(10);
		}
		if (READ_ONCE(mbox->local_state) != QKX_QMP_LINK_CONNECTED)
			return -ETIMEDOUT;

		if (qmp_channels_only) {
			pr_emerg("quest_kexec: QMP %s channels cleanly disconnected (LINK_CONNECTED)\n",
				 mdev->name);
			continue;
		}

		qkx_copy_fromio32(&desc, mbox->desc, sizeof(desc));
		desc.mcore.link_state = QKX_QMP_LINK_DOWN;
		desc.mcore.ch_state = QKX_QMP_CH_DISCONNECTED;
		desc.mcore.ch_state_ack = QKX_QMP_CH_DISCONNECTED;
		qkx_copy_toio32(mbox->desc + offsetof(struct qkx_qmp_desc, mcore),
				&desc.mcore, sizeof(desc.mcore));
		send_irq_fn(mdev);

		for (wait = 0; wait < 100; wait++) {
			if (ioread32(mbox->desc +
			    offsetof(struct qkx_qmp_desc, mcore.link_state_ack)) ==
			    QKX_QMP_LINK_DOWN)
				break;
			msleep(10);
		}
		qkx_copy_fromio32(&desc, mbox->desc, sizeof(desc));
		pr_emerg("quest_kexec: QMP %s down result mlink=%08x mack=%08x mch=%08x mcack=%08x\n",
			 mdev->name, desc.mcore.link_state,
			 desc.mcore.link_state_ack, desc.mcore.ch_state,
			 desc.mcore.ch_state_ack);
		if (desc.mcore.link_state_ack != QKX_QMP_LINK_DOWN)
			return -ETIMEDOUT;
	}
	return 0;
}

static int qkx_dma_gate(void)
{
	const char *model;

	if (of_property_read_string(of_root, "model", &model))
		return -ENODEV;
	/* Stock Hollywood has no proven camera/DSP stop-and-drain protocol.
	 * Generic shutdown does not run their remove paths, and detaching SMMU
	 * domains first could expose live DMA. No experimental flag bypasses this.
	 */
	if (!strncmp(model, "Hollywood", 9)) {
		if (!stage2_verified) {
			pr_err("quest_kexec: Hollywood DMA shutdown/completion requires stage2_verified=1; refusing\n");
			return -EOPNOTSUPP;
		}
		pr_emerg("quest_kexec: Hollywood stage2_verified=1 opt-in active\n");
	}
	return 0;
}

static int __maybe_unused qkx_execute(void)
{
	void (*prepare)(char *) = (void *)lookup("kernel_restart_prepare");
	void (*migrate)(void) = (void *)lookup("migrate_to_reboot_cpu");
	void (*hotplug_enable)(void) = (void *)lookup("cpu_hotplug_enable");
	void (*shutdown_cpus)(void) = (void *)lookup("machine_shutdown");
	bool *kexec_progress = (void *)lookup("kexec_in_progress");
	bool (*stuck)(void) = (void *)lookup("cpus_are_stuck_in_kernel");
	const u32 *mode = (void *)lookup("__boot_cpu_mode");
	int (*freeze_users)(void) = (void *)lookup("freeze_processes");
	void (*thaw_users)(void) = (void *)lookup("thaw_processes");
	void (*sleep_lock)(void) = (void *)lookup("lock_system_sleep");
	void (*sleep_unlock)(void) = (void *)lookup("unlock_system_sleep");
	int (*gpu_suspend)(struct device *) = (void *)lookup("adreno_pm_suspend");
	int (*gpu_resume)(struct device *) = (void *)lookup("adreno_pm_resume");
	ssize_t (*watchdog_disable)(struct device *, struct device_attribute *,
		const char *, size_t) = (void *)lookup("wdog_disable_set");
	struct bus_type *platform_bus = (void *)lookup("platform_bus_type");
	struct bus_type *spi_bus = (void *)lookup("spi_bus_type");
	struct device *(*find_dev)(struct bus_type *, struct device *, const char *) =
		(void *)lookup("bus_find_device_by_name");
	int (*suspend_dwc3_gadget)(void *) =
		(void *)lookup("dwc3_gadget_suspend");
	int (*dwc3_run_stop_fn)(void *, int, int) =
		(void *)lookup("dwc3_gadget_run_stop");
	int (*rpmh_flush_fn)(const struct device *) =
		(void *)lookup("rpmh_flush");
	void (*qmp_shutdown_fn)(struct mbox_chan *) =
		(void *)lookup("qmp_shutdown");
	void (*send_irq_fn)(void *) = (void *)lookup("send_irq");
	struct device *gpu, *watchdog, *usb_core = NULL, *rpmh_dev = NULL;
	struct device *syncboss = NULL, *qmp_dev = NULL;
	bool syncboss_suspended = false, gpu_attempted = false, users_frozen = false;
	void __iomem *wdt_regs = NULL;
	bool sleep_locked = false;
	unsigned int i;
	int ret;
	if (!preflight_only && !destination_owned) {
		pr_err("quest_kexec: refusing jump without destination RAM ownership\n");
		return -EPERM;
	}
	if (preflight_only != 1) {
		ret = qkx_dma_gate();
		if (ret)
			return ret;
	}
	qkx_phase(1, "symbol lookups returned", true);
	if (!prepare || !migrate || !hotplug_enable || !shutdown_cpus ||
	    !stuck || !mode)
		return -ENOENT;
	pr_emerg("quest_kexec: native shutdown symbols ready; kexec_in_progress=%s\n",
		 kexec_progress ? "available" : "compiled out");
	if (!freeze_users || !thaw_users || !sleep_lock || !sleep_unlock ||
	    !gpu_suspend || !gpu_resume ||
	    !watchdog_disable || !platform_bus || !find_dev ||
	    !suspend_dwc3_gadget || (suspend_syncboss && !spi_bus))
		return -ENOENT;
	/* Resolve requested operations before freeze, GPU/USB suspend or MMIO.
	 * send_irq is absent from the audited Quest 2 stock kernel. Do not enter
	 * irreversible shutdown and only then discover the missing dependency.
	 */
	if (disconnect_qmp && (!qmp_shutdown_fn || (!qmp_channels_only && !send_irq_fn))) {
		pr_err("quest_kexec: requested AOP disconnect is unavailable\n");
		return -ENOENT;
	}
	/* No EL2 recovery/HVC assumptions: this implementation supports EL1 boot. */
	if (read_sysreg(CurrentEL) != 4 || mode[0] != 0xe11 || mode[1] != 0xe11)
		return -EOPNOTSUPP;
	if (stuck())
		return -EBUSY;
	qkx_phase(2, "EL1 and CPU checks passed; looking up GPU", true);
	gpu = find_dev(platform_bus, NULL, "3d00000.qcom,kgsl-3d0");
	qkx_phase(3, "GPU lookup returned; looking up watchdog", true);
	watchdog = find_dev(platform_bus, NULL, "17c10000.qcom,wdt");
	usb_core = find_dev(platform_bus, NULL, "a600000.dwc3");
	if (suspend_syncboss)
		syncboss = bus_find_device(spi_bus, NULL, NULL, qkx_match_syncboss);
	if (disconnect_qmp)
		qmp_dev = find_dev(platform_bus, NULL, "c300000.qcom,qmp-aop");
	if (flush_rpmh)
		rpmh_dev = find_dev(platform_bus, NULL,
			"18200000.rsc:rpmh-regulator-mmcxlvl");
	if (flush_rpmh && (!rpmh_flush_fn || !rpmh_dev)) {
		pr_err("quest_kexec: flush_rpmh requested but symbol=%d dev=%d; refusing\n",
			 !!rpmh_flush_fn, !!rpmh_dev);
		ret = -ENOENT;
		goto release_devices;
	}
	if (!gpu || !watchdog || !usb_core || !dev_get_drvdata(usb_core) ||
	    (disconnect_qmp && (!qmp_dev || !dev_get_drvdata(qmp_dev))) ||
	    (suspend_syncboss && (!syncboss || !syncboss->driver ||
	     !syncboss->driver->pm || !syncboss->driver->pm->suspend ||
	     !syncboss->driver->pm->resume))) {
		put_device(gpu);
		put_device(watchdog);
		put_device(usb_core);
		put_device(rpmh_dev);
		put_device(syncboss);
		put_device(qmp_dev);
		return -ENODEV;
	}
	qkx_phase(4, "devices found; mapping watchdog if requested", true);
	if (preserve_watchdog) {
		/* The exact seacliff device name above and captured DT identify this
		 * block. Only WDT0_RST is written; timeouts and enable are preserved.
		 */
		wdt_regs = ioremap(0x17c10000, SZ_4K);
		if (!wdt_regs) {
			ret = -ENOMEM;
			goto release_devices;
		}
		qkx_phase(5, "watchdog mapped; reading registers", true);
		pr_emerg("quest_kexec: preserving watchdog en=%x bark=%u bite=%u\n",
			readl_relaxed(wdt_regs + 0x08), readl_relaxed(wdt_regs + 0x10),
			readl_relaxed(wdt_regs + 0x14));
	}
	qkx_phase(6, "preflight complete; next operation freezes userspace", true);
	if (preflight_only == 1) {
		pr_emerg("quest_kexec: preflight-only test complete; returning without shutdown\n");
		ret = 0;
		goto release_devices;
	}
	qkx_phase(7, "acquiring system-sleep lock before freezing userspace", false);
	sleep_lock();
	sleep_locked = true;
	/* A wakeup/freezer failure is a real abort while rollback is possible.
	 * Do not race the freezer by overwriting shared wakeup state.
	 */
	{
		int tries;

		/* -EBUSY after a millisecond: a wakeup event (USB, charger, proximity) arrived since the suspend service last
		 * looked. The abort itself resets that check, so the next try normally succeeds. A real timeout takes 20 s. */
		for (tries = 1; ; tries++) {
			ktime_t t0 = ktime_get();

			ret = freeze_users();
			if (ret != -EBUSY || tries >= 10 || ktime_ms_delta(ktime_get(), t0) > 1000)
				break;
			msleep(100);
		}
		pr_emerg("quest_kexec: PHASE 08: freeze_processes returned %d, try %d\n", ret, tries);
	}
	/* freeze_processes already thaws everything on failure. */
	if (ret) {
		goto release_devices;
	}
	users_frozen = true;
	qkx_phase(9, "calling GPU suspend", false);
	gpu_attempted = true;
	ret = gpu_suspend(gpu);
	pr_emerg("quest_kexec: PHASE 10: GPU suspend returned %d\n", ret);
	if (ret) {
		goto release_devices;
	}
	if (suspend_syncboss) {
		qkx_phase(10, "suspending Android syncboss SPI streaming", false);
		ret = syncboss->driver->pm->suspend(syncboss);
		pr_emerg("quest_kexec: syncboss suspend returned %d\n", ret);
		if (ret) {
			goto release_devices;
		}
		syncboss_suspended = true;
	}
	if (preflight_only >= 2) {
		if (preflight_only == 3)
			ret = qkx_test_cpus();
		goto release_devices;
	}
	/* Irreversible boundary: no return-to-apps path after PCIe/USB are stopped.
	 * Watchdog and later shutdown operations cannot promise full rollback.
	 */
	if (watchdog_recovery) {
		int wret = qpnp_pon_system_pwr_off(PON_POWER_OFF_WARM_RESET);

		pr_emerg("quest_kexec: armed PMIC PON_POWER_OFF_WARM_RESET (ret=%d) for pstore retention\n",
			 wret);
	}
	if (clear_pci_master) {
		struct pci_dev *pdev = NULL;

		qkx_phase(105, "clearing PCI Bus Master on active endpoints", false);
		for_each_pci_dev(pdev) {
			if (pdev->hdr_type == PCI_HEADER_TYPE_NORMAL &&
			    pdev->current_state <= PCI_D3hot) {
				pr_emerg("quest_kexec: pci_clear_master on %s\n",
					 pci_name(pdev));
				pci_clear_master(pdev);
			}
		}
	}

	/* Stop gadget traffic and controller Run/Stop under dwc->lock (offset 312),
	 * checking dwc3_gadget_run_stop()'s real DEVCTRLHLT return, then sync IRQ. */
	qkx_phase(10, "suspending Android DWC3 gadget", false);
	{
		void *dwc = dev_get_drvdata(usb_core);
		spinlock_t *dwc_lock = (spinlock_t *)((char *)dwc + 312);
		u32 dwc_irq = *(u32 *)((char *)dwc + 2112);
		unsigned long flags;

		spin_lock_irqsave(dwc_lock, flags);
		ret = dwc3_run_stop_fn ? dwc3_run_stop_fn(dwc, 0, 0) : 0;
		if (!ret)
			suspend_dwc3_gadget(dwc);
		spin_unlock_irqrestore(dwc_lock, flags);
		if (!ret && dwc_irq)
			synchronize_irq(dwc_irq);
	}
	pr_emerg("quest_kexec: DWC3 gadget suspend returned %d\n", ret);
	if (ret)
		panic("quest_kexec: DWC3 gadget suspend failed (%d)", ret);
	put_device(usb_core);
	usb_core = NULL;

	/* Shut down ADSP/CDSP/SLPI/a650_zap via TrustZone PAS_SHUTDOWN BEFORE
	 * AOP QMP disconnect, because pil_shutdown() calls pil_notify_aop(desc, "off")
	 * and a650_zap occupies 0xfdd00000 inside linux,cma across kexec. */
	if (shutdown_dsps) {
		static const char * const dsp_names[] = {
			"adsp", "cdsp", "slpi", "a650_zap"
		};
		unsigned int d;

		qkx_phase(108, "shutting down ADSP/CDSP/SLPI/a650_zap via PIL", false);
		for (d = 0; d < ARRAY_SIZE(dsp_names); d++) {
			struct subsys_device *sdev = find_subsys_device(dsp_names[d]);
			struct subsys_desc *sdesc;

			if (!sdev) {
				pr_emerg("quest_kexec: DSP %s not found; skipping\n",
					 dsp_names[d]);
				continue;
			}
			sdesc = *(struct subsys_desc **)sdev;
			if (sdesc && sdesc->shutdown) {
				int dret = sdesc->shutdown(sdesc, true);

				pr_emerg("quest_kexec: DSP %s shutdown returned %d\n",
					 dsp_names[d], dret);
			}
			put_device((struct device *)((char *)sdev + 240));
		}
	}

	/* Invoke the driver's complete operation: secure SCM call, disable mutex,
	 * application watchdog, IRQ and timer teardown. No sysfs write is used.
	 */
	if (preserve_watchdog) {
		pr_emerg("quest_kexec: deferring apps-watchdog quiesce until final jump\n");
		ret = 1;
	} else {
		pr_emerg("quest_kexec: disabling secure and application watchdogs\n");
		ret = watchdog_disable(watchdog, NULL, "1", 1);
	}
	if (ret != 1) {
		panic("quest_kexec: watchdog disable failed after USB shutdown (%d)", ret);
	}
	if (disconnect_qmp) {
		qkx_phase(109, "cleanly disconnecting Android AOP QMP", false);
		ret = qkx_disconnect_aop_qmp(qmp_dev, qmp_shutdown_fn, send_irq_fn);
		pr_emerg("quest_kexec: AOP QMP disconnect returned %d\n", ret);
		if (ret)
			panic("quest_kexec: AOP QMP disconnect failed (%d)", ret);
	}
	put_device(qmp_dev);
	qmp_dev = NULL;
	put_device(gpu);
	put_device(watchdog);
	/* Match kernel_kexec(): advertise kexec before device shutdown so PCI
	 * and any other kexec-aware shutdown callbacks choose the right path. */
	if (kexec_progress)
		WRITE_ONCE(*kexec_progress, true);
	qkx_phase(11, "calling kernel_restart_prepare; irreversible shutdown", false);
	prepare(NULL);
	qkx_phase(12, "device shutdown returned; migrating to CPU0", false);
	migrate();
	/* migrate_to_reboot_cpu() disables hotplug; native kernel_kexec()
	 * reenables it immediately before machine_shutdown(). */
	hotplug_enable();
	/* Past the point of no return: Horizon will never resume. A wakeup event
	 * that arrived since the suspend service armed events_check_enabled
	 * (USB/charger/prox noise) makes freeze_secondary_cpus() abort with
	 * "Wakeup pending. Abort CPU freeze" and this module then panics. Clear
	 * the PM wakeup-abort state so the CPU offline cannot be vetoed by it. */
	{
		bool *evchk = (void *)lookup("events_check_enabled");
		atomic_t *pmabort = (void *)lookup("pm_abort_suspend");

		if (evchk)
			WRITE_ONCE(*evchk, false);
		if (pmabort)
			atomic_set(pmabort, 0);
		pr_emerg("quest_kexec: cleared PM wakeup-abort state (events_check_enabled %s, pm_abort_suspend %s)\n",
			 evchk ? "found" : "MISSING", pmabort ? "found" : "MISSING");
	}
	qkx_phase(13, "calling native machine_shutdown", false);
	shutdown_cpus();
	qkx_phase(14, "native machine_shutdown returned", false);
	if (num_online_cpus() != 1 || stuck())
		panic("quest_kexec: native CPU shutdown failed");
	if (rpmh_dev) {
		int rpmh_ret;
		struct device *apps_rsc = find_dev(platform_bus, NULL, "18200000.rsc");

		if (apps_rsc && dev_get_drvdata(apps_rsc)) {
			void *rsc_drv = dev_get_drvdata(apps_rsc);
			spinlock_t *rsc_lock = (spinlock_t *)((char *)rsc_drv + 336);
			unsigned long rflags, tcs_bm = ~0UL;
			unsigned int w;

			for (w = 0; w < 500; w++) {
				spin_lock_irqsave(rsc_lock, rflags);
				tcs_bm = *(unsigned long *)((char *)rsc_drv + 328);
				spin_unlock_irqrestore(rsc_lock, rflags);
				if ((tcs_bm & 0x3UL) == 0)
					break;
				udelay(1000);
			}
			pr_emerg("quest_kexec: APPS_RSC active-TCS drain done bm=0x%lx wait_ms=%u\n",
				 tcs_bm, w);
		}
		put_device(apps_rsc);

		qkx_phase(140, "flushing RPMh votes to RSC before final jump", false);
		rpmh_ret = rpmh_flush_fn(rpmh_dev);
		pr_emerg("quest_kexec: rpmh_flush returned %d\n", rpmh_ret);
		if (rpmh_ret)
			panic("quest_kexec: requested RPMh flush failed (%d)", rpmh_ret);
		qkx_phase(141, "rpmh_flush returned", false);
		put_device(rpmh_dev);
		rpmh_dev = NULL;
	}
	if (post_shutdown_probe) {
		qkx_phase(16, "post-shutdown physical scratch probe begins", false);
		msleep(50);
		ret = qkx_test_transition();
		pr_emerg("quest_kexec: PHASE 17: post-shutdown physical scratch result=%d\n", ret);
		msleep(50);
		if (ret)
			panic("quest_kexec: post-shutdown scratch probe failed (%d)", ret);
		/* Probe appended a return stub; restore the production code image. */
		memset(code_page, 0, PAGE_SIZE);
		memcpy(code_page, qkx_reloc_start, qkx_reloc_end - qkx_reloc_start);
	}
	if (wdt_regs) {
		if (watchdog_recovery) {
			/* Retain the normal 12/15-second watchdog for this diagnostic
			 * attempt so a warm reset preserves the early-entry RAM marker.
			 */
			writel_relaxed(1, wdt_regs + 0x04);
			mb();
			pr_emerg("quest_kexec: apps watchdog armed for diagnostic recovery; EN=%x\n",
				 readl_relaxed(wdt_regs + 0x08));
		} else {
			/* Stop the apps watchdog while normal mappings and USB diagnostics
			 * are still available. The target watchdog probe re-enables it.
			 */
			writel_relaxed(0, wdt_regs + 0x08);
			mb();
			pr_emerg("quest_kexec: apps watchdog quiesced; EN readback=%x\n",
				 readl_relaxed(wdt_regs + 0x08));
		}
	}
	qkx_phase(15, "single CPU; flushing payload and entering physical trampoline", false);
	if (watchdog_control) {
		/* Second calibration point: exactly twice the first control's ticks. */
		writel_relaxed(0, wdt_regs + 0x08);
		mb();
		writel_relaxed(622535, wdt_regs + 0x10);
		writel_relaxed(655300, wdt_regs + 0x14);
		writel_relaxed(3, wdt_regs + 0x08);
		writel_relaxed(1, wdt_regs + 0x04);
		mb();
		pr_emerg("quest_kexec: watchdog timing control armed; spinning\n");
		local_irq_disable();
		for (;;)
			cpu_relax();
	}
	/* Let the direct USB reader observe CPU7 completion and this checkpoint
	 * before interrupts are masked. This is not an acknowledgment protocol.
	 */
	msleep(50);
	local_irq_disable();
	preempt_disable();
	qkx_inherit_recheck();
	/* Everything the physical code reads must be clean to PoC. */
	for (i = 0; i < nr_owned; i++)
		__flush_dcache_area(page_address(owned[i]), PAGE_SIZE);
	__flush_icache_range((unsigned long)code_page, (unsigned long)code_page + PAGE_SIZE);
	qkx_enter(virt_to_phys(pgd_page), virt_to_phys(code_page),
		virt_to_phys(first_desc), payload_entry, payload_dtb);
release_devices:
	/* Call PM resume in reverse order before thawing user processes.
	 * Adreno suspend can partially change state on error, so resume attempts.
	 * Syncboss errors precede state changes (including an in-progress resume);
	 * only resume it after a successful suspend to avoid duplicate async work.
	 * These callbacks can defer work or hide internal errors: return zero
	 * is not proof that hardware has recovered.
	 */
	if (syncboss_suspended && syncboss->driver->pm->resume(syncboss))
		panic("quest_kexec: Syncboss rollback failed; refusing to thaw apps");
	if (gpu_attempted && gpu_resume(gpu))
		panic("quest_kexec: GPU rollback failed; refusing to thaw apps");
	if (users_frozen)
		thaw_users();
	if (sleep_locked)
		sleep_unlock();
	if (wdt_regs)
		iounmap(wdt_regs);
	put_device(gpu);
	put_device(watchdog);
	put_device(usb_core);
	put_device(rpmh_dev);
	put_device(syncboss);
	put_device(qmp_dev);
	return ret;
}

static int qkx_core_hang_configure(void)
{
	static const phys_addr_t config[] = {
		0x18000060, 0x18010060, 0x18020060, 0x18030060,
		0x18040060, 0x18050060, 0x18060060, 0x18070060,
	};
	u32 (*secure_read)(phys_addr_t) = (void *)lookup("scm_io_read");
	int (*secure_write)(phys_addr_t, u32) = (void *)lookup("scm_io_write");
	unsigned int i;

	if (!secure_read || (core_hang_control == 2 && !secure_write))
		return -ENOENT;
	for (i = 0; i < ARRAY_SIZE(config); i++) {
		u32 before = secure_read(config[i]);
		int ret = 0;
		u32 after = before;

		if (core_hang_control == 2 && (before & BIT(1))) {
			ret = secure_write(config[i], before & ~BIT(1));
			after = secure_read(config[i]);
		}
		pr_emerg("quest_kexec: core-hang cpu%u config=%pa before=%08x after=%08x write=%d\n",
			i, &config[i], before, after, ret);
		if (ret || (core_hang_control == 2 && (after & BIT(1))))
			return ret ? ret : -EIO;
	}
	return 0;
}

static int qkx_secure_watchdog_configure(void)
{
	int (*available)(u32, u32) = (void *)lookup("scm_is_call_available");
	int (*call)(u32, struct scm_desc *) = (void *)lookup("scm_call2");
	struct scm_desc desc = { };
	int avail, ret;

	if (!available || !call)
		return -ENOENT;
	avail = available(SCM_SVC_BOOT, 0x7);
	pr_emerg("quest_kexec: secure-watchdog disable SCM availability=%d\n", avail);
	if (secure_watchdog_control != 2)
		return avail < 0 ? avail : 0;

	/* This firmware rejects the downstream driver's one-argument value 1.
	 * Probe the older no-argument and one-argument-zero ABIs in that order.
	 */
	desc.arginfo = SCM_ARGS(0);
	ret = call(SCM_SIP_FNID(SCM_SVC_BOOT, 0x7), &desc);
	pr_emerg("quest_kexec: secure-watchdog disable noarg ret=%d secure=%llx/%llx/%llx\n",
		ret, desc.ret[0], desc.ret[1], desc.ret[2]);
	if (!ret)
		return 0;
	memset(&desc, 0, sizeof(desc));
	desc.arginfo = SCM_ARGS(1);
	desc.args[0] = 0;
	ret = call(SCM_SIP_FNID(SCM_SVC_BOOT, 0x7), &desc);
	pr_emerg("quest_kexec: secure-watchdog disable arg0 ret=%d secure=%llx/%llx/%llx\n",
		ret, desc.ret[0], desc.ret[1], desc.ret[2]);
	return ret;
}

static int __init qkx_init(void)
{
	struct file *kf = NULL, *rf = NULL, *df = NULL;
	u8 kh[64], dh[40];
	u64 ksize, rsize, dsize, image_size;
	void *dbuf = NULL;
	loff_t pos = 0;
	int ret;
	int (*walk_ram)(u64, u64, void *, int (*)(struct resource *, void *));
	if (test_cpus > 2 || preflight_only > 3 || core_hang_control > 2 ||
	    secure_watchdog_control > 2 || phase_delay_ms > 5000 ||
	    (preflight_only && !execute) || (post_shutdown_probe && !execute) ||
	    (watchdog_recovery && (!execute || !preserve_watchdog)) ||
	    (watchdog_control && !watchdog_recovery))
		return -EINVAL;
	if ((execute && (test_transition || test_cpus)) || (test_transition && test_cpus))
		return -EINVAL;
	if (test_full_copy && (execute || test_transition || test_cpus))
		return -EINVAL;
	if ((ram_base || ram_bytes || ram_diagnose) && !validate_ram)
		return -EINVAL;
	if (payload_base && validate_ram)
		return -EINVAL;
	if (claim_mb && (!payload_base || claim_mb > 5120))
		return -EINVAL;
	if (validate_ram && (execute || preserve_watchdog || watchdog_recovery ||
	    watchdog_control || test_transition || test_full_copy || test_cpus ||
	    phase_delay_ms || post_shutdown_probe || preflight_only ||
	    core_hang_control || secure_watchdog_control || warm_reset_test ||
	    flush_rpmh || suspend_syncboss || disconnect_qmp))
		return -EINVAL;
#ifndef QKX_ENABLE_EXPERIMENTAL_JUMP
	if (execute || test_transition || test_full_copy || test_cpus ||
	    warm_reset_test || core_hang_control || secure_watchdog_control ||
	    preserve_watchdog || flush_rpmh || suspend_syncboss || disconnect_qmp) {
		pr_err("quest_kexec: hardware actions disabled in this staging build; board shutdown is unvalidated\n");
		return -EOPNOTSUPP;
	}
#endif
	if (!of_machine_is_compatible("qcom,kona"))
		return -ENODEV;
	if (validate_ram)
		return qkx_validate_ram();
	if (payload_base) {
		const char *model;

		if (of_property_read_string(of_root, "model", &model) || strncmp(model, "Hollywood", 9))
			return -ENODEV;
	}
	if ((execute && preflight_only != 1) || test_transition || test_full_copy ||
	    test_cpus || warm_reset_test || core_hang_control || secure_watchdog_control ||
	    preserve_watchdog || flush_rpmh || suspend_syncboss || disconnect_qmp) {
		ret = qkx_dma_gate();
		if (ret)
			return ret;
	}
	ret = qkx_resolve();
	if (ret)
		return ret;
	if (warm_reset_test) {
		bool *force_warm = (void *)lookup("force_warm_reboot");
		void (*restart)(char *) = (void *)lookup("machine_restart");

		if (!force_warm || !restart)
			return -ENOENT;
		WRITE_ONCE(*force_warm, true);
		pr_emerg("quest_kexec: forcing Qualcomm warm-reset calibration now\n");
		msleep(100);
		restart(NULL);
		return -EIO;
	}
	if (core_hang_control) {
		ret = qkx_core_hang_configure();
		if (ret)
			return ret;
	}
	if (secure_watchdog_control) {
		ret = qkx_secure_watchdog_configure();
		if (ret)
			return ret;
	}
	walk_ram = (void *)lookup("walk_system_ram_res");
	if (!walk_ram)
		return -ENOENT;
	kf = qkx_open(image);
	if (IS_ERR(kf)) { ret = PTR_ERR(kf); kf = NULL; goto out; }
	rf = qkx_open(initrd);
	if (IS_ERR(rf)) { ret = PTR_ERR(rf); rf = NULL; goto out; }
	df = qkx_open(dtb);
	if (IS_ERR(df)) { ret = PTR_ERR(df); df = NULL; goto out; }
	ksize = i_size_read(file_inode(kf));
	rsize = i_size_read(file_inode(rf));
	dsize = i_size_read(file_inode(df));
	ret = -EINVAL;
	if (ksize < sizeof(kh) || ksize > 0x4000000ULL || !rsize ||
	    rsize > 0x4000000ULL || dsize < sizeof(dh) || dsize > SZ_2M)
		goto out;
	ret = qkx_read(kf, kh, sizeof(kh), &pos);
	if (ret)
		goto out;
	image_size = get_unaligned_le64(kh + 16);
	ret = qkx_payload_layout(kh, ksize, rsize, dsize);
	if (ret)
		goto out;
	ret = walk_ram(destination_lo, destination_hi - 1, NULL, qkx_ram_cb);
	if (ret)
		goto out;
	if (!ram_found) {
		ret = -ERANGE;
		goto out;
	}
	pos = 0;
	ret = qkx_read(df, dh, sizeof(dh), &pos);
	if (ret)
		goto out;
	ret = -EINVAL;
	if (get_unaligned_be32(dh) != 0xd00dfeed || get_unaligned_be32(dh + 4) != dsize)
		goto out;
	/* Claim destination RAM before allocating unmovable vzalloc buffers (owned/dbuf),
	 * otherwise vzalloc() can place unmovable pages inside [destination_lo, destination_hi)
	 * and cause alloc_contig_range() to fail with -EBUSY (-16).
	 */
	if (execute && !preflight_only) {
		ret = qkx_claim_destination();
		if (ret)
			goto out;
	}
	if (claim_mb) {
		ret = qkx_claim_extra();
		if (!ret) {
			qkx_census();
			ret = qkx_inherit();
		}
		if (ret)
			goto out;
		if (nr_inherited) {
			inherit_map = vzalloc(BITS_TO_LONGS((claim_hi - claim_lo) >> PAGE_SHIFT) * sizeof(long));
			if (!inherit_map) { ret = -ENOMEM; goto out; }
		}
	}
	owned = vzalloc(QKX_MAX_PAGES * sizeof(*owned));
	if (!owned) {
		ret = -ENOMEM;
		goto out;
	}
	if (payload_base) {
		dbuf = vzalloc(dsize);
		if (!dbuf) { ret = -ENOMEM; goto out; }
		pos = 0;
		ret = qkx_read(df, dbuf, dsize, &pos);
		if (!ret) ret = qkx_check_dtb(dbuf, dsize, rsize);
		if (!ret && claim_mb) ret = qkx_patch_memory(dbuf, dsize);
		if (ret) goto out;
	}
	ret = qkx_stage(kf, payload_entry, ksize, PAGE_ALIGN(image_size), NULL);
	if (!ret)
		ret = qkx_stage(rf, payload_initrd, rsize, PAGE_ALIGN(rsize), NULL);
	if (!ret)
		ret = qkx_stage(df, payload_dtb, dsize, PAGE_ALIGN(dsize), dbuf);
	if (!ret && nr_inherited)
		ret = qkx_find_staged(PAGE_ALIGN(dsize), staged_reg, ARRAY_SIZE(staged_reg), &staged_reg_off, 16 * QKX_MEM_ENTRIES);
	if (!ret && have_late)
		ret = qkx_find_staged(PAGE_ALIGN(dsize), staged_late, ARRAY_SIZE(staged_late), &staged_late_off, 16 * QKX_LATE_ENTRIES);
	if (!ret)
		ret = qkx_identity_map();
out:
	vfree(dbuf);
	if (kf) {
		allow_write_access(kf);
		filp_close(kf, NULL);
	}
	if (rf) {
		allow_write_access(rf);
		filp_close(rf, NULL);
	}
	if (df) {
		allow_write_access(df);
		filp_close(df, NULL);
	}
	if (!ret) {
		pr_info("quest_kexec: staged %u copy pages, %u allocations; entry=%llx dtb=%llx; execute=%u\n",
			nr_copies, nr_owned, payload_entry, payload_dtb, execute);
		if (test_transition)
			ret = qkx_test_transition();
		if (test_full_copy)
			ret = qkx_test_full_copy();
		if (test_cpus)
			ret = qkx_test_cpus();
#ifdef QKX_ENABLE_EXPERIMENTAL_JUMP
		if (execute) {
			qkx_phase(0, "entering execute path; resolving shutdown symbols", true);
			ret = qkx_execute();
		}
#endif
	}
	if (ret) {
		pr_err("quest_kexec: staging/validation failed: %d\n", ret);
		qkx_release();
	}
	return ret;
}

static void __exit qkx_exit(void)
{
	qkx_release();
	pr_info("quest_kexec: unloaded; staging memory released\n");
}
module_init(qkx_init);
module_exit(qkx_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Experimental Quest Pro ARM64 kexec staging and EL1 transition");
