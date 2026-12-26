// SPDX-License-Identifier: GPL-2.0-only
/*
 * Description: smap access pid module
 */

#include <linux/proc_fs.h>
#include <linux/slab.h>
#include <linux/vmalloc.h>
#include <linux/rwlock.h>
#include <linux/limits.h>
#include <linux/kernel.h>
#include <linux/fs.h>
#include <linux/poll.h>
#include <linux/pid.h>
#include <linux/namei.h>
#include <linux/sizes.h>
#include <linux/workqueue.h>

#include "check.h"
#include "accessed_bit.h"
#include "scan_ioctl.h"
#include "scan_main.h"
#include "access_mmu.h"
#include "iomem.h"
#include "smap_page_flags.h"
#include "access_pid.h"

#undef pr_fmt
#define pr_fmt(fmt) "access_pid: " fmt

#define VM_MEMSLOT_PRIOR_THRE (3 * (1 << GB_TO_NORMAL_PAGE_SHIFT))
#define SCAN_TIMES_NEEDED_BY_NEW_PID 2
#define DEFAULT_PERIOD_MS 50

struct access_pid_struct ap_data = {
	.slots = { [0 ... AP_MAX_SLOTS - 1] = {
		.state = ATOMIC_INIT(AP_SLOT_FREE),
	} },
};

/*
 * Slot-table reference-count implementation. Replaces the global
 * ap_data.lock rw_semaphore with a fixed-length (AP_MAX_SLOTS) table of
 * ap_slot, each carrying its own refcount and ap_lock. Readers are lock-free
 * (atomic state read + refcount_inc_not_zero + double-check state); the last
 * releaser reclaims the access_pid. See the ap_data lock protection design
 * document.
 *
 * Reclaim mirrors the user-space PidSlotTryReclaim scheme (!364): the last
 * releaser only decrements refs and, on transition to 0, hands off to
 * ap_slot_try_reclaim. Reclaim CASes REMOVING->RESERVED so that ap_slot_add
 * (which only claims FREE) cannot grab a slot whose access_pid is still being
 * torn down; only after free + nulling does it publish FREE. This avoids the
 * teardown race where setting FREE before freeing let a concurrent add claim
 * the slot and overwrite s->ap mid-destroy.
 */

/* Sole reclaimer once refs drop to zero: free ap and restore the slot to FREE */
static void ap_slot_try_reclaim(int i)
{
	struct ap_slot *s = &ap_data.slots[i];

	if (refcount_read(&s->refs) != 0)
		return;
	/* CAS REMOVING->RESERVED claims the slot for teardown; ap_slot_add can
	 * only claim FREE, so the half-torn-down slot stays invisible to new
	 * adders until we finish freeing and publish FREE.
	 */
	if (atomic_cmpxchg(&s->state, AP_SLOT_REMOVING, AP_SLOT_RESERVED) !=
	    AP_SLOT_REMOVING)
		return;
	destroy_access_pid(s->ap);
	s->ap = NULL;
	s->pid = 0;
	atomic_set(&s->state, AP_SLOT_FREE);
}

static inline void ap_slot_release(struct ap_slot *s)
{
	/* drop one reference; the last releaser reclaims the access_pid */
	if (!s)
		return;
	if (refcount_dec_and_test(&s->refs))
		ap_slot_try_reclaim((int)(s - ap_data.slots));
}

void ap_put_slot(struct ap_slot *s)
{
	ap_slot_release(s);
}

struct ap_slot *ap_get_slot(pid_t pid)
{
	int i;

	for (i = 0; i < AP_MAX_SLOTS; i++) {
		struct ap_slot *s = &ap_data.slots[i];

		if (atomic_read(&s->state) != AP_SLOT_INUSE || s->pid != pid)
			continue;
		if (!refcount_inc_not_zero(&s->refs))
			continue; /* being reclaimed */
		/* double-check: removal raced between read and inc */
		if (atomic_read(&s->state) != AP_SLOT_INUSE || s->pid != pid) {
			ap_slot_release(s);
			continue;
		}
		return s;
	}
	return NULL;
}

/* Index-based variant: grab a reference to whichever slot is INUSE at index i,
 * or NULL. Used by config/ioctl paths that iterate the table without needing a
 * consistent snapshot (avoids a large on-stack pointer array).
 */
struct ap_slot *ap_get_slot_at(int i)
{
	struct ap_slot *s;

	if (i < 0 || i >= AP_MAX_SLOTS)
		return NULL;
	s = &ap_data.slots[i];
	if (atomic_read(&s->state) != AP_SLOT_INUSE)
		return NULL;
	if (!refcount_inc_not_zero(&s->refs))
		return NULL;
	if (atomic_read(&s->state) != AP_SLOT_INUSE) {
		ap_slot_release(s);
		return NULL;
	}
	return s;
}

struct access_pid *ap_get_ref(pid_t pid)
{
	struct ap_slot *s = ap_get_slot(pid);

	return s ? s->ap : NULL;
}

size_t ap_collect_refs(struct ap_slot *arr[], size_t cap)
{
	size_t n = 0;
	int i;

	for (i = 0; i < AP_MAX_SLOTS && n < cap; i++) {
		struct ap_slot *s = &ap_data.slots[i];

		if (atomic_read(&s->state) != AP_SLOT_INUSE)
			continue;
		if (!refcount_inc_not_zero(&s->refs))
			continue;
		if (atomic_read(&s->state) != AP_SLOT_INUSE) {
			ap_slot_release(s);
			continue;
		}
		arr[n++] = s;
	}
	return n;
}

void ap_release_refs(struct ap_slot *arr[], size_t n)
{
	size_t i;

	for (i = 0; i < n; i++)
		ap_slot_release(arr[i]);
}

int ap_slot_add(struct access_pid *ap)
{
	int i;

	for (i = 0; i < AP_MAX_SLOTS; i++) {
		struct ap_slot *s = &ap_data.slots[i];

		if (atomic_cmpxchg(&s->state, AP_SLOT_FREE, AP_SLOT_RESERVED) !=
		    AP_SLOT_FREE)
			continue;
		s->pid = ap->pid;
		s->ap = ap;
		ap->slot = s;
		init_rwsem(&s->ap_lock);
		refcount_set(&s->refs, 1); /* initial reference */
		atomic_set(&s->state, AP_SLOT_INUSE); /* publish */
		return i;
	}
	return -1; /* table full */
}

void ap_slot_remove(pid_t pid)
{
	struct ap_slot *s = NULL;
	int i;

	for (i = 0; i < AP_MAX_SLOTS; i++) {
		if (ap_data.slots[i].pid == pid &&
		    atomic_read(&ap_data.slots[i].state) == AP_SLOT_INUSE) {
			s = &ap_data.slots[i];
			break;
		}
	}
	if (!s)
		return;
	/* CAS INUSE->REMOVING blocks new references */
	if (atomic_cmpxchg(&s->state, AP_SLOT_INUSE, AP_SLOT_REMOVING) !=
	    AP_SLOT_INUSE)
		return;
	s->pid = 0;
	/* Keep the initial ref while proc_remove waits for in-flight proc callbacks.
	 * Otherwise the last mem_freq_read can reclaim this slot and wait for
	 * its own procfs callback to finish.
	 */
	if (s->ap->proc_root) {
		proc_remove(s->ap->proc_root);
		s->ap->proc_root = NULL;
	}
	/* drop the initial reference held by ap_slot_add */
	ap_slot_release(s);
}

bool ap_slot_empty(void)
{
	int i;

	for (i = 0; i < AP_MAX_SLOTS; i++) {
		if (atomic_read(&ap_data.slots[i].state) == AP_SLOT_INUSE)
			return false;
	}
	return true;
}

int ap_slot_used_count(void)
{
	int i, cnt = 0;

	for (i = 0; i < AP_MAX_SLOTS; i++) {
		if (atomic_read(&ap_data.slots[i].state) == AP_SLOT_INUSE)
			cnt++;
	}
	return cnt;
}

void destroy_access_pid(struct access_pid *elem)
{
	int i;
	if (!elem) {
		return;
	}
	smap_swap_buf_free(elem->swap_buf);
	elem->swap_buf = NULL;
	if (elem->proc_root)
		proc_remove(elem->proc_root);
	for (i = 0; i < MAX_NUMNODES; i++) {
		vfree(elem->paddr_bm[i]);
		elem->paddr_bm[i] = NULL;
		elem->bm_len[i] = 0;
		elem->scan_count[i] = 0;
		elem->page_num[i] = 0;
	}
	if (elem->info.priors) {
		vfree(elem->info.priors);
		elem->info.priors = NULL;
	}
	remote_ram_snapshot_free(elem->remote_snapshot);
	/*
	 * /proc/smap/<pid>/mem_freq supports poll() and the daemon keeps it in
	 * an epoll set. proc_remove() only blocks new callbacks, it does not
	 * detach epoll entries queued on elem->wq, so a later EPOLL_CTL_DEL or
	 * close() would unlink them from freed memory. Detach them with
	 * POLLFREE (what wake_up_pollfree() does; that helper is not exported)
	 * and, as it requires, free the wait queue only after an RCU grace
	 * period.
	 */
	if (waitqueue_active(&elem->wq))
		__wake_up(&elem->wq, TASK_NORMAL, 0,
			  poll_to_key(EPOLLHUP | POLLFREE));
	kfree_rcu(elem, rcu);
	return;
}

static void destroy_access_ham_pid(struct ham_tracking_info *elem)
{
	if (!elem) {
		return;
	}
	vfree(elem->paddr[L1]);
	vfree(elem->freq[L1]);
	if (elem->l2_node != NUMA_NO_NODE) {
		vfree(elem->paddr[L2]);
		vfree(elem->freq[L2]);
	}
	elem->len[L1] = elem->len[L2] = 0;
	elem->paddr[L1] = elem->paddr[L2] = NULL;
	elem->freq[L1] = elem->freq[L2] = NULL;
	kfree(elem);
	return;
}

static void destroy_access_statistic_pid(struct statistics_tracking_info *elem)
{
	u64 i;
	if (!elem) {
		return;
	}
	/* vaddr[L1] stores the pointer of whole vaddr */
	vfree(elem->vaddr[L1]);
	for (i = 0; i < elem->window_num; ++i) {
		vfree(elem->sliding_windows[i]);
	}
	vfree(elem->sliding_windows);
	elem->sliding_windows = NULL;
	kfree(elem);
}

static void add_kvm_seg(struct vm_mapping_info *info,
			struct kvm_memory_slot *memslot, u64 gfn_start,
			u64 gfn_end)
{
	int i = info->nr_segs;
	int shift = __builtin_ctz(g_pagesize_huge);

	if (i >= MAX_NODE_NUM) {
		pr_warn_ratelimited(
			"vm mapping segs full(%d), skip memslot base_gfn %llu\n",
			i, memslot->base_gfn);
		return;
	}
	info->segs[i].base_gfn = memslot->base_gfn + gfn_start;
	info->segs[i].start =
		memslot->userspace_addr + (gfn_start << PAGE_SHIFT);
	info->segs[i].end = memslot->userspace_addr + (gfn_end << PAGE_SHIFT);
	info->segs[i].hugepages = (info->segs[i].end - info->segs[i].start) >>
				  shift;
	info->nr_segs++;
}

static int scan_kvm_gfn(struct kvm *kvm, struct vm_mapping_info *info)
{
	struct kvm_memslots *slots;
	struct kvm_memory_slot *memslot, *tmp_slot = NULL;
	int bkt;
	u64 gfn_thre = VM_MEMSLOT_PRIOR_THRE;

	if (!kvm || !kvm->arch.mmu.pgt) {
		pr_err("null kvm or kvm pagetable passed to kvm scan gfn\n");
		return -EINVAL;
	}

	slots = kvm_memslots(kvm);
	if (!slots) {
		pr_err("unable to get kvm memslots\n");
		return -EINVAL;
	}

	kvm_for_each_memslot(memslot, bkt, slots) {
		if (memslot->npages < (1 << HUGE_TO_NORMAL_PAGE_SHIFT))
			continue;
		if (memslot->base_gfn < (1 << GB_TO_NORMAL_PAGE_SHIFT))
			continue;
		if (memslot->base_gfn == (1 << GB_TO_NORMAL_PAGE_SHIFT) &&
		    memslot->npages > gfn_thre) {
			tmp_slot = memslot;
			add_kvm_seg(info, memslot, gfn_thre, memslot->npages);
		} else {
			add_kvm_seg(info, memslot, 0, memslot->npages);
		}
		info->vm_size += (memslot->npages >> HUGE_TO_NORMAL_PAGE_SHIFT);
	}
	if (tmp_slot) {
		u64 gfn = MIN(gfn_thre, tmp_slot->npages);
		add_kvm_seg(info, tmp_slot, 0, gfn);
	}
	return 0;
}

static inline int pre_scan_kvm_gfn(struct kvm *kvm)
{
	int idx = srcu_read_lock(&kvm->srcu);
	read_lock(&kvm->mmu_lock);
	return idx;
}

static inline void post_scan_kvm_gfn(struct kvm *kvm, int idx)
{
	read_unlock(&kvm->mmu_lock);
	srcu_read_unlock(&kvm->srcu, idx);
}

int init_vm_mapping(struct vm_mapping_info *info)
{
	if (info->vm_size) {
		info->priors = vmalloc(info->vm_size * sizeof(u8));
		if (!info->priors) {
			pr_err("unable to allocate memory for VM mapping\n");
			return -ENOMEM;
		}
		clear_vm_mapping(info->priors, info->vm_size);
		return 0;
	}
	info->priors = NULL;
	return 0;
}

static int init_vm_mapping_info(pid_t pid, struct vm_mapping_info *info)
{
	int srcu_idx, ret;
	struct file *filp;
	struct kvm *kvm;
	struct pid *pid_s;
	struct task_struct *task;
	pid_s = find_get_pid(pid);
	task = get_pid_task(pid_s, PIDTYPE_PID);
	if (!task) {
		put_pid(pid_s);
		pr_err("unable to get task struct of pid: %d\n", pid);
		return -EINVAL;
	}
	filp = get_kvm_file_from_task(task);
	if (!filp) {
		put_task_struct(task);
		put_pid(pid_s);
		pr_err("unable to get kvm file of pid: %d\n", pid);
		return -EINVAL;
	}
	kvm = filp->private_data;
	if (!kvm) {
		fput(filp);
		put_task_struct(task);
		put_pid(pid_s);
		pr_err("unable to get kvm of pid: %d\n", pid);
		return -EINVAL;
	}
	srcu_idx = pre_scan_kvm_gfn(kvm);

	ret = scan_kvm_gfn(kvm, info);
	if (ret) {
		pr_err("failed to scan kvm of pid %d, ret %d\n", pid, ret);
	}
	post_scan_kvm_gfn(kvm, srcu_idx);
	fput(filp);
	put_task_struct(task);
	put_pid(pid_s);
	if (!ret) {
		ret = init_vm_mapping(info);
	}
	return ret;
}

static int mem_freq_open(struct inode *inode, struct file *file)
{
	file->private_data = pde_data(inode);
	return 0;
}

static int mem_freq_release(struct inode *inode, struct file *file)
{
	return 0;
}

/**
 * fill_actc_data_by_bitmap - Generate actc_data array from bitmap
 * @ap: access_pid struct pointer
 * @nid: NUMA node ID
 * @actc: actc_data array pointer (pre-allocated)
 * @actc_len: actc array length (output)
 * @mapping_offset: mapping array offset (for prior)
 *
 * Iterate bitmap, convert acidx to paddr, read freq from page->flags
 * (read-clear: get then set sentinel), determine white-list flag from
 * is_file_or_shared_page, and fill actc_data struct array.
 */
static void fill_actc_data_by_bitmap(struct access_pid *ap, int nid,
				     struct actc_data *actc, u32 *actc_len,
				     u32 mapping_offset)
{
	u32 len_cnt = 0;
	size_t acidx, bm_len;
	u64 page_count;
	int page_size = is_access_hugepage() ? g_pagesize_huge : PAGE_SIZE;

	if (ap->page_num[nid] == 0 || !ap->paddr_bm[nid]) {
		*actc_len = 0;
		return;
	}

	page_count = nid < nr_local_numa
			     ? get_node_page_count(nid)
			     : remote_ram_snapshot_page_count(
				       ap->remote_snapshot, nid, page_size);
	if (!page_count) {
		*actc_len = 0;
		return;
	}

	bm_len = BITS_PER_TYPE(long) * ap->bm_len[nid];
	acidx = 0;
	while (len_cnt < ap->page_num[nid]) {
		u64 paddr;
		struct page *page;
		u8 flags = 0;
		int ret;

		acidx = find_next_bit(ap->paddr_bm[nid], bm_len, acidx);
		if (acidx >= bm_len)
			break;
		if (unlikely(acidx >= page_count)) {
			pr_warn_ratelimited(
				"exceeds total page amount: %llu when lookup access index: %zu on node: %d\n",
				page_count, acidx, nid);
			break;
		}

		/* acidx to paddr reverse mapping */
		if (nid < nr_local_numa)
			ret = calc_acidx_paddr_acpi(nid, acidx, &paddr,
						    page_size);
		else
			ret = remote_ram_snapshot_acidx_paddr(
				ap->remote_snapshot, nid, acidx, &paddr,
				page_size);
		if (ret) {
			pr_warn_ratelimited(
				"acidx %zu to paddr failed on node %d\n", acidx,
				nid);
			acidx++;
			continue;
		}

		page = pfn_to_online_page(PHYS_PFN(paddr));
		if (!page) {
			acidx++;
			continue;
		}

		/* VM guest RAM is backed by memfd/hugetlbfs and is therefore
		 * inherently non-anonymous, so is_file_or_shared_page() would
		 * mark every page as white-listed. Skip the whitelist for VMs.
		 */
		if (ap->pid_type != SMAP_PID_VM && is_file_or_shared_page(page))
			flags |= ACTC_WHITE_LIST_BIT;

		if (is_shared_file_page(page) && nid >= nr_local_numa) {
			actc[len_cnt].freq = U8_MAX;
		} else {
			actc[len_cnt].freq = smap_page_freq_read_clear(page);
		}

		/* Fill prior from priors array */
		if (ap->info.vm_size && ap->info.priors) {
			if ((mapping_offset + len_cnt) < ap->info.vm_size) {
				flags |= ACTC_PRIOR_SET(
					ap->info.priors[mapping_offset +
							len_cnt]);
			}
		} else {
			flags |= ACTC_PRIOR_SET(0);
		}

		actc[len_cnt].flags = flags;

		len_cnt++;
		acidx++;
	}
	*actc_len = len_cnt;
}

/**
 * fill_pid_actc_data - build the actc_data array for a whole pid (all nodes)
 * @ap: access_pid pointer
 * @actc: actc_data array (per-node data stored contiguously)
 * @actc_len: per-node actc_len array (output)
 *
 * Calls fill_actc_data_by_bitmap for each node to build the actc_data.
 * actc_len is dimensioned by the node count (~4KB), which exceeds the kernel
 * stack limit, so it is allocated on the heap.
 */
static int fill_pid_actc_data(struct access_pid *ap, struct actc_data *actc)
{
	int nid;
	u32 mapping_offset = 0;
	size_t actc_offset = 0;
	u32 *actc_len;

	actc_len = kcalloc(MAX_NUMNODES, sizeof(*actc_len), GFP_KERNEL);
	if (!actc_len)
		return -ENOMEM;

	for (nid = 0; nid < MAX_NUMNODES; nid++) {
		fill_actc_data_by_bitmap(ap, nid, actc + actc_offset,
					 &actc_len[nid], mapping_offset);
		mapping_offset += actc_len[nid];
		actc_offset += ap->page_num[nid];
	}

	kfree(actc_len);
	return 0;
}

static inline size_t calc_process_page_number(struct access_pid *ap)
{
	int i;
	size_t ret_len = 0;
	for (i = 0; i < MAX_NUMNODES; i++) {
		ret_len += ap->page_num[i];
	}
	return ret_len;
}

static ssize_t mem_freq_read(struct file *file, char __user *buf, size_t cnt,
			     loff_t *ppos)
{
	struct actc_data *actc;
	struct access_pid *ap = file->private_data;
	struct ap_slot *slot;
	ssize_t len;
	size_t total_len;

	pr_debug("enter mem_freq_read\n");
	slot = ap_get_slot(ap->pid);
	if (!slot) {
		return -EAGAIN;
	}
	ap = slot->ap;

	down_read(&slot->ap_lock);
	total_len = calc_process_page_number(ap) * sizeof(struct actc_data);
	actc = kvzalloc(total_len, GFP_KERNEL);
	if (!actc) {
		len = -ENOMEM;
		up_read(&slot->ap_lock);
		ap_put_slot(slot);
		return len;
	}

	len = -EINVAL;
	if (*ppos % sizeof(struct actc_data)) {
		goto out_free;
	}

	len = 0;
	if (!cnt || *ppos >= total_len) {
		goto out_free;
	}

	if (*ppos + cnt > total_len)
		len = total_len - *ppos;
	else
		len = cnt;

	if (fill_pid_actc_data(ap, actc)) {
		len = -ENOMEM;
		goto out_free;
	}
	if (copy_to_user(buf, actc + (*ppos / sizeof(struct actc_data)), len)) {
		len = -EFAULT;
		goto out_free;
	}
	if (*ppos + cnt <= total_len)
		*ppos += len;
	/* Full window consumed: stop signaling readability until the next
	 * completed window (per-pid restart) re-arms freq_ready. */
	if (*ppos >= total_len)
		WRITE_ONCE(ap->freq_ready, false);
out_free:
	kvfree(actc);
	up_read(&slot->ap_lock);
	ap_put_slot(slot);
	return len;
}

/* Signal readability after this PID's scan window completes. */
static __poll_t mem_freq_poll(struct file *file, poll_table *wait)
{
	struct access_pid *ap = file->private_data;

	poll_wait(file, &ap->wq, wait);
	return READ_ONCE(ap->freq_ready) ? (POLLIN | POLLRDNORM) : 0;
}

static const struct proc_ops ap_mem_freq_fops = {
	.proc_open = mem_freq_open,
	.proc_release = mem_freq_release,
	.proc_read = mem_freq_read,
	.proc_poll = mem_freq_poll,
};

static int create_procfs_freq(struct access_pid *ap)
{
	struct proc_dir_entry *freq_pde;

	freq_pde = proc_create_data("mem_freq", S_IRUSR | S_IRGRP,
				    ap->proc_root, &ap_mem_freq_fops, ap);
	if (!freq_pde) {
		pr_err("failed to create proc freq dir for %d\n", ap->pid);
		return -ENOMEM;
	}
	proc_set_user(freq_pde, procfs_kuid, procfs_kgid);
	ap->proc_freq = freq_pde;
	return 0;
}

static bool pid_procfs_exists(pid_t pid)
{
	int ret;
	struct path p;
	char path[AP_PROCFS_DIR_LEN] = { 0 };
	ret = snprintf(path, sizeof(path), "/proc/%s/%d", SMAP_PROC_ROOT, pid);
	if (ret < 0 || ret >= sizeof(path))
		return false;

	ret = kern_path(path, LOOKUP_DIRECTORY, &p);
	if (ret == 0) {
		path_put(&p);
		return true;
	}
	return false;
}

static int create_procfs(struct access_pid *ap)
{
	int ret;
	char dirname[AP_PROCFS_DIR_LEN] = { 0 };
	struct proc_dir_entry *root_pde;
	pid_t pid = ap->pid;

	if (!smap_procfs_root)
		return -EINVAL;

	ret = snprintf(dirname, sizeof(dirname), "%d", pid);
	if (ret < 0 || ret >= sizeof(dirname))
		return -EINVAL;

	if (pid_procfs_exists(pid)) {
		pr_err("procfs for pid %d already exists\n", pid);
		return -EEXIST;
	}
	root_pde = proc_mkdir(dirname, smap_procfs_root);
	if (!root_pde) {
		pr_err("failed to create proc dir for %d\n", pid);
		return -ENOMEM;
	}
	proc_set_user(root_pde, procfs_kuid, procfs_kgid);
	pr_info("procfs root for %d created\n", pid);
	ap->proc_root = root_pde;

	/* create /proc/smap/<pid>/mem_freq */
	ret = create_procfs_freq(ap);
	if (ret != 0) {
		proc_remove(ap->proc_root);
		ap->proc_root = NULL;
		return ret;
	}
	return 0;
}

/*
 * Drop the /proc/smap/<pid> entries of every tracked pid before the root is
 * replaced. proc_remove() waits for in-flight mem_freq callbacks, as in
 * ap_slot_remove(); the slot's initial reference keeps the ap alive. Called
 * with pid_table_mutex held, so no slot is added or removed meanwhile, and
 * proc_root/proc_freq of INUSE slots are only touched under that mutex.
 */
void access_pid_procfs_detach_all(void)
{
	int i;

	for (i = 0; i < AP_MAX_SLOTS; i++) {
		struct ap_slot *s = ap_get_slot_at(i);

		if (!s)
			continue;
		if (s->ap->proc_root) {
			proc_remove(s->ap->proc_root);
			s->ap->proc_root = NULL;
			s->ap->proc_freq = NULL;
		}
		ap_put_slot(s);
	}
}

/* Recreate the entries dropped above under the new root, owned by the new
 * procfs user. A pid whose entry cannot be created stays tracked without one.
 */
void access_pid_procfs_attach_all(void)
{
	int i;

	for (i = 0; i < AP_MAX_SLOTS; i++) {
		struct ap_slot *s = ap_get_slot_at(i);

		if (!s)
			continue;
		if (!s->ap->proc_root && create_procfs(s->ap))
			pr_warn("pid %d stays tracked without /proc/%s/%d\n",
				s->pid, SMAP_PROC_ROOT, s->pid);
		ap_put_slot(s);
	}
}

int init_access_pid(struct access_add_pid_payload *payload,
		    struct access_pid **elem)
{
	int ret;
	struct access_pid *ap = kzalloc(sizeof(*ap), GFP_KERNEL);
	if (!ap)
		return -ENOMEM;
	ap->pid = payload->pid;
	ap->pid_type = payload->pid_type;
	ap->scan_time = payload->scan_time;
	ap->ntimes = payload->ntimes;
	ap->type = payload->type;
	init_completion(&ap->work_done);
	init_waitqueue_head(&ap->wq);
	INIT_WORK(&ap->swap_work, smap_swap_work_fn);
	for (int i = 0; i < MAX_NUMNODES; i++) {
		ap->scan_count[i] = 0;
		ap->page_num[i] = 0;
		ap->bm_len[i] = 0;
		ap->paddr_bm[i] = NULL;
	}
	if (ap->pid_type == SMAP_PID_VM) {
		if (init_vm_mapping_info(ap->pid, &ap->info)) {
			kfree(ap);
			return -EINVAL;
		}
	}
	ap->remote_snapshot = remote_ram_snapshot_create();
	if (IS_ERR(ap->remote_snapshot)) {
		ret = PTR_ERR(ap->remote_snapshot);
		ap->remote_snapshot = NULL;
		vfree(ap->info.priors);
		kfree(ap);
		return ret;
	}
	ret = access_walk_pagemap_prepare(ap);
	if (ret) {
		if (ap->info.priors) {
			vfree(ap->info.priors);
			ap->info.priors = NULL;
		}
		remote_ram_snapshot_free(ap->remote_snapshot);
		kfree(ap);
		return ret;
	}
	/*
	 * Only VM pids control a staged cold-page buffer for the kernel
	 * swap-out worker; all other pid types must not stage.
	 */
	if (ap->pid_type == SMAP_PID_VM && get_swap_enable()) {
		/* Only VM pids with swap enabled control a staged cold-page
		 * buffer; with smap.swap.enable off no staging runs, so the
		 * buffer would be dead weight. Pids added before enabling
		 * swap simply stage nothing until re-added. */
		ap->swap_buf = smap_swap_buf_create();
		if (!ap->swap_buf) {
			/* clean_last_ap_data() also vfree()s ap->info.priors,
			 * plus the paddr_bm bitmaps that
			 * access_walk_pagemap_prepare() allocated just above.
			 */
			clean_last_ap_data(ap);
			remote_ram_snapshot_free(ap->remote_snapshot);
			kfree(ap);
			return -ENOMEM;
		}
	}
	ret = create_procfs(ap);
	if (ret) {
		destroy_access_pid(ap);
		return ret;
	}
	*elem = ap;
	return 0;
}

static int init_ham_pid_memory(struct ham_tracking_info *info,
			       enum node_level level)
{
	if (info->len[level] == 0) {
		pr_err("ham tracking info len %d is 0\n", level);
		return -EINVAL;
	}
	info->paddr[level] = vzalloc(info->len[level] * sizeof(u64));
	if (!info->paddr[level]) {
		pr_err("unable to allocate memory for HAM access pid physical address array\n");
		return -ENOMEM;
	}
	info->freq[level] = vzalloc(info->len[level] * sizeof(u16));
	if (!info->freq[level]) {
		vfree(info->paddr[level]);
		pr_err("unable to allocate memory for HAM access pid frequency array\n");
		return -ENOMEM;
	}
	return 0;
}

static inline void clean_ham_tracking_info(struct ham_tracking_info *tmp)
{
	if (tmp->paddr[L1]) {
		vfree(tmp->paddr[L1]);
	}
	if (tmp->freq[L1]) {
		vfree(tmp->freq[L1]);
	}
}

static int init_ham_pid_len(struct ham_tracking_info *tmp)
{
	if (tmp->l1_node >= 0) {
		tmp->len[L1] = get_node_page_count(tmp->l1_node);
		if (init_ham_pid_memory(tmp, L1))
			return -ENOMEM;
	}
	if (tmp->l2_node >= 0) {
		tmp->len[L2] = get_node_page_count(tmp->l2_node);
		if (init_ham_pid_memory(tmp, L2)) {
			clean_ham_tracking_info(tmp);
			return -ENOMEM;
		}
	}
	return 0;
}

static inline int find_first_local_numa(unsigned long *nodes, u32 nr_words)
{
	unsigned long pos;
	if (!nodes || nr_local_numa < 0 || nr_words == 0) {
		return NUMA_NO_NODE;
	}
	pos = find_first_bit(nodes, (unsigned long)nr_words * BITS_PER_LONG);
	return pos < (unsigned long)nr_local_numa ? (int)pos : NUMA_NO_NODE;
}

static int find_first_remote_numa(unsigned long *nodes, u32 nr_words)
{
	unsigned long pos, nr_bits;
	if (!nodes || nr_local_numa < 0 || nr_words == 0) {
		return NUMA_NO_NODE;
	}
	nr_bits = (unsigned long)nr_words * BITS_PER_LONG;
	pos = find_next_bit(nodes, nr_bits, nr_local_numa);
	if (pos < nr_bits) {
		return (int)pos;
	}
	return NUMA_NO_NODE;
}

static int init_access_ham_pid(struct access_add_pid_payload *payload)
{
	struct ham_tracking_info *tmp;
	int l1_node, l2_node;

	if (!payload) {
		return -EINVAL;
	}
	l1_node = find_first_local_numa(payload->numa_nodes, payload->nr_words);
	l2_node =
		find_first_remote_numa(payload->numa_nodes, payload->nr_words);
	if (l1_node == NUMA_NO_NODE) {
		pr_err("invalid local node: %d passed to init access HAM pid\n",
		       l1_node);
		return -EINVAL;
	}

	spin_lock(&ham_lock);
	list_for_each_entry(tmp, &ham_pid_list, node) {
		if (tmp->pid == payload->pid) {
			tmp->l1_node = l1_node;
			tmp->l2_node = l2_node;
			spin_unlock(&ham_lock);
			return 0;
		}
	}
	spin_unlock(&ham_lock);
	tmp = kzalloc(sizeof(struct ham_tracking_info), GFP_KERNEL);
	if (!tmp) {
		pr_err("unable to allocate memory for HAM tracking info\n");
		return -ENOMEM;
	}
	tmp->pid = payload->pid;
	tmp->l1_node = l1_node;
	tmp->l2_node = l2_node;
	tmp->len[L1] = tmp->len[L2] = 0;
	tmp->paddr[L1] = tmp->paddr[L2] = NULL;
	tmp->freq[L1] = tmp->freq[L2] = NULL;

	if (init_ham_pid_len(tmp)) {
		pr_err("unable to init HAM pid length\n");
		kfree(tmp);
		return -ENOMEM;
	}
	if (smap_create_tracking_info_file(tmp)) {
		pr_err("unable to create tracking info file of pid: %d in process file system\n",
		       tmp->pid);
		destroy_access_ham_pid(tmp);
		return -ENXIO;
	}

	spin_lock(&ham_lock);
	list_add_tail(&tmp->node, &ham_pid_list);
	spin_unlock(&ham_lock);
	return 0;
}

int access_add_ham_pid(int len, struct access_add_pid_payload *payload,
		       u32 stride)
{
	int ret = 0;
	for (int i = 0; i < len; i++) {
		struct access_add_pid_payload *p =
			access_add_pid_payload_at(payload, i, stride);
		if (p->type == HAM_SCAN) {
			pr_debug("init access ham pid %d\n", p->pid);
			ret = init_access_ham_pid(p);
		}
		if (ret) {
			pr_err("unable to init HAM access pid: %d\n", p->pid);
			return ret;
		}
	}
	return ret;
}

static int init_statistic_window(u8 ***sliding_windows, u32 duration,
				 u32 scan_time, u64 total_page_num,
				 u64 *windows_num)
{
	u64 win_nr;
	u8 **wins;
	u64 i, j;
	win_nr = (duration * SEC_TO_MS + scan_time - 1) / scan_time;
	*windows_num = win_nr;
	wins = vzalloc(win_nr * sizeof(u8 *));
	if (!wins) {
		pr_err("unable to allocate memory for windows list of statistic access\n");
		return -ENOMEM;
	}
	for (i = 0; i < win_nr; ++i) {
		wins[i] = vzalloc(total_page_num * sizeof(u8));
		if (!wins[i]) {
			pr_err("unable to allocate memory for window of statistic access\n");
			for (j = 0; j < i; ++j) {
				vfree(wins[j]);
			}
			vfree(wins);
			return -ENOMEM;
		}
	}
	*sliding_windows = wins;
	return 0;
}

/* drop stale statistic records of the same pid before tracking */
static void remove_statistic_pid(pid_t pid)
{
	struct statistics_tracking_info *tmp, *ap;

	down_write(&statistic_lock);
	list_for_each_entry_safe(ap, tmp, &statistic_pid_list, node) {
		if (ap->pid != pid)
			continue;
		pr_info("statistic access pid: %d already exists, update info\n",
			pid);
		list_del(&ap->node);
		destroy_access_statistic_pid(ap);
		break;
	}
	up_write(&statistic_lock);
}

/*
 * Build sliding windows from page count and scan interval, freeing the
 * vaddrs already scanned on failure.
 */
static int init_statistic_windows(struct statistics_tracking_info *tmp,
				  struct access_add_pid_payload *payload)
{
	int ret = init_statistic_window(&tmp->sliding_windows,
					payload->duration, payload->scan_time,
					tmp->page_num[L1] + tmp->page_num[L2],
					&tmp->window_num);

	if (ret) {
		pr_err("failed to init statistic tracking windows\n");
		vfree(tmp->vaddr[L1]);
		tmp->vaddr[L1] = NULL;
	}
	return ret;
}

static int init_access_statistic_pid_2m(struct access_add_pid_payload *payload)
{
	struct statistics_tracking_info *tmp;
	int ret;

	if (!payload)
		return -EINVAL;
	remove_statistic_pid(payload->pid);

	tmp = kzalloc(sizeof(struct statistics_tracking_info), GFP_KERNEL);
	if (!tmp) {
		pr_err("unable to allocate memory for statistic tracking info\n");
		return -ENOMEM;
	}
	tmp->pid = payload->pid;
	tmp->scan_num = 0;
	ret = scan_hva_info(payload->pid, &tmp->page_num[L1],
			    &tmp->page_num[L2], &tmp->vaddr[L1],
			    &tmp->vaddr[L2]);
	if (ret) {
		pr_err("failed to scan hva info for statistic tracking\n");
		kfree(tmp);
		return ret;
	}

	ret = init_statistic_windows(tmp, payload);
	if (ret) {
		kfree(tmp);
		return ret;
	}

	down_write(&statistic_lock);
	list_add_tail(&tmp->node, &statistic_pid_list);
	up_write(&statistic_lock);

	pr_info("init statistic access tracking, pid: %d, local page number: %llu, remote page number: %llu\n",
		tmp->pid, tmp->page_num[L1], tmp->page_num[L2]);
	return 0;
}

static int init_access_statistic_pid_4k(struct access_add_pid_payload *payload)
{
	struct statistics_tracking_info *tmp;
	u64 total_pages, total_size_gb, suggested_scan_time;
	int ret;

	if (!payload)
		return -EINVAL;
	remove_statistic_pid(payload->pid);

	tmp = kzalloc(sizeof(struct statistics_tracking_info), GFP_KERNEL);
	if (!tmp) {
		pr_err("unable to allocate memory for statistic tracking info\n");
		return -ENOMEM;
	}
	tmp->pid = payload->pid;
	tmp->scan_num = 0;
	if (payload->pid_type == SMAP_PID_VM)
		ret = scan_hva_info_4k_vm(payload->pid, tmp->page_num,
					  tmp->vaddr);
	else
		ret = scan_hva_info_4k(payload->pid, tmp->page_num, tmp->vaddr);
	if (ret) {
		pr_err("failed to scan hva info for statistic tracking\n");
		kfree(tmp);
		return ret;
	}

	ret = init_statistic_windows(tmp, payload);
	if (ret) {
		kfree(tmp);
		return ret;
	}

	down_write(&statistic_lock);
	list_add_tail(&tmp->node, &statistic_pid_list);
	up_write(&statistic_lock);

	pr_info("init statistic access tracking, pid: %d, local page number: %llu, remote page number: %llu\n",
		tmp->pid, tmp->page_num[L1], tmp->page_num[L2]);
	/* Suggest minimum scan_time for 4K scenario: scan_time = total_size(G) * 50 ms */
	total_pages = tmp->page_num[L1] + tmp->page_num[L2];
	total_size_gb = total_pages * PAGE_SIZE / SZ_1G;
	suggested_scan_time = total_size_gb * DEFAULT_PERIOD_MS;
	pr_info("STATISTIC_SCAN for 4K scenario: suggested minimum scan_time = %llu ms (total_size = %llu GB)\n",
		suggested_scan_time, total_size_gb);
	return 0;
}

static int init_access_statistic_pid(struct access_add_pid_payload *payload,
				     int page_size)
{
	if (page_size == g_pagesize_huge) {
		if (payload->pid_type != SMAP_PID_VM) {
			pr_err("statistic scan of pid: %d only supports VM in 2M mode\n",
			       payload->pid);
			return -EINVAL;
		}
		return init_access_statistic_pid_2m(payload);
	}
	if (page_size == PAGE_SIZE)
		return init_access_statistic_pid_4k(payload);
	pr_err("unsupported page size: %d of pid: %d for statistic scan\n",
	       page_size, payload->pid);
	return -EINVAL;
}

int access_add_statistic_pid(int len, struct access_add_pid_payload *payload,
			     u32 stride, int page_size)
{
	int ret = 0;
	int i;
	for (i = 0; i < len; i++) {
		struct access_add_pid_payload *p =
			access_add_pid_payload_at(payload, i, stride);
		if (p->type != STATISTIC_SCAN)
			continue;
		if (p->duration > MAX_SCAN_DURATION_SEC) {
			pr_err("invalid scan duration: %u of pid: %d passed to add statistic access tracking\n",
			       p->duration, p->pid);
			return -EINVAL;
		}
		pr_debug("init access statistic pid %d\n", p->pid);
		ret = init_access_statistic_pid(p, page_size);
		if (ret) {
			pr_err("failed to add statistic access pid: %d\n",
			       p->pid);
			return ret;
		}
	}
	return ret;
}

static void move_to_ap_data_list(struct list_head *tmp_head)
{
	struct access_pid *ap, *tmp;
	LIST_HEAD(dup_head);

	list_for_each_entry_safe(ap, tmp, tmp_head, node) {
		ap->cur_times = 0;
		if (ap_slot_add(ap) < 0) {
			pr_err("ap_slot table full, pid %d rejected\n",
			       ap->pid);
			list_move_tail(&ap->node, &dup_head);
			continue;
		}
		/* event-driven flow: a tracked pid starts scanning right away;
		 * per-pid bitmap reallocation races are serialized by the
		 * slot's ap_lock (see access_work_func). */
		submit_one_work(ap);
	}
	list_for_each_entry_safe(ap, tmp, &dup_head, node) {
		list_del(&ap->node);
		destroy_access_pid(ap);
	}
}

/*
 * Config update for an already occupied slot: compare field by field and
 * update only the mismatching ones. The field set matches the copy set of
 * init_access_pid (scan_time/ntimes/type/pid_type), avoiding the needless
 * alloc/bitmap-prep/procfs/kvm-scan cost of init_access_pid for an existing
 * pid.
 */
static void ap_slot_update_config(struct ap_slot *s,
				  struct access_add_pid_payload *payload)
{
	struct access_pid *ap;

	down_write(&s->ap_lock);
	ap = s->ap;
	if (ap->scan_time != payload->scan_time) {
		pr_info("update pid %d scan_time from %u to %u\n", ap->pid,
			ap->scan_time, payload->scan_time);
		ap->scan_time = payload->scan_time;
	}
	if (ap->ntimes != payload->ntimes) {
		pr_info("update pid %d ntimes from %u to %u\n", ap->pid,
			ap->ntimes, payload->ntimes);
		ap->ntimes = payload->ntimes;
	}
	if (ap->type != payload->type) {
		pr_info("update pid %d type from %d to %d\n", ap->pid, ap->type,
			payload->type);
		ap->type = payload->type;
	}
	if (ap->pid_type != payload->pid_type) {
		pr_info("update pid %d pid_type from %d to %d\n", ap->pid,
			ap->pid_type, payload->pid_type);
		ap->pid_type = payload->pid_type;
	}
	up_write(&s->ap_lock);
}

int access_add_pid(int len, struct access_add_pid_payload *payload, u32 stride)
{
	int i, ret;
	struct access_pid *ap, *tmp;
	LIST_HEAD(tmp_head);

	for (i = 0; i < len; i++) {
		struct ap_slot *existing;
		struct access_add_pid_payload *p =
			access_add_pid_payload_at(payload, i, stride);

		if (p->pid < 0)
			continue;
		/* check if payload has duplicate pid */
		list_for_each_entry(tmp, &tmp_head, node) {
			if (unlikely(p->pid == tmp->pid)) {
				ret = -EINVAL;
				goto err;
			}
		}
		/*
		 * pid already occupies a slot: update config in place and skip
		 * init_access_pid, so no re-allocation/bitmap-prep/procfs/
		 * kvm-scan is needed
		 */
		existing = ap_get_slot(p->pid);
		if (existing) {
			ap_slot_update_config(existing, p);
			ap_put_slot(existing);
			continue;
		}
		/* allocate memory for pid */
		ret = init_access_pid(p, &ap);
		if (ret)
			goto err;
		list_add_tail(&ap->node, &tmp_head);
	}
	move_to_ap_data_list(&tmp_head);
	return 0;

err:
	list_for_each_entry_safe(ap, tmp, &tmp_head, node) {
		list_del(&ap->node);
		destroy_access_pid(ap);
	}

	return ret;
}

void access_remove_ham_pid(int len, struct access_remove_pid_payload *payload)
{
	int i;
	struct ham_tracking_info *ap;
	char path[MAX_PATH_LENGTH];
	bool found;

	for (i = 0; i < len; i++) {
		found = false;
		spin_lock(&ham_lock);
		list_for_each_entry(ap, &ham_pid_list, node) {
			if (ap->pid == payload[i].pid) {
				list_del(&ap->node);
				found = true;
				break;
			}
		}
		spin_unlock(&ham_lock);
		if (!found)
			continue;

		scnprintf(path, sizeof(path), "%d_t", ap->pid);
		/* Drop proc entries outside the lock. */
		remove_proc_entry("tracking_info", ap->pde);
		remove_proc_entry(path, NULL);
		/* Wait for an in-flight reader before freeing the arrays. */
		mutex_lock(&ham_tracking_lock);
		destroy_access_ham_pid(ap);
		mutex_unlock(&ham_tracking_lock);
	}
}

void access_remove_statistic_pid(int len,
				 struct access_remove_pid_payload *payload)
{
	int i;
	struct statistics_tracking_info *ap, *tmp;

	down_write(&statistic_lock);
	for (i = 0; i < len; i++) {
		list_for_each_entry_safe(ap, tmp, &statistic_pid_list, node) {
			if (ap->pid == payload[i].pid) {
				list_del(&ap->node);
				destroy_access_statistic_pid(ap);
				break;
			}
		}
	}
	up_write(&statistic_lock);
}

void access_remove_pid(int len, struct access_remove_pid_payload *payload)
{
	int i;

	for (i = 0; i < len; i++) {
		struct ap_slot *slot;

		slot = ap_get_slot(payload[i].pid);
		if (!slot)
			continue;
		/* cancel any pending/running scan and swap work (each drops
		 * its orphaned work-ref if it deactivated a pending item);
		 * the running instance, if any, will observe REMOVING (scan)
		 * or simply finish and drop its own work-ref (swap). Doing
		 * this here, while holding a transient ref, guarantees neither
		 * work is pending or running when ap_slot_remove drops the
		 * initial ref — so reclaim cannot trigger inside a worker.
		 */
		cancel_ap_scan_work(slot->ap);
		cancel_ap_swap_work(slot->ap);
		ap_slot_remove(payload[i].pid);
		ap_put_slot(slot); /* drop the ref taken by ap_get_slot */
	}
}

void access_remove_all_pid(void)
{
	struct ham_tracking_info *ap_ham, *tmp_ham;
	struct statistics_tracking_info *ap_statistic, *tmp_statistic;
	LIST_HEAD(ham_removed);
	char path[MAX_PATH_LENGTH];
	int i;

	pr_info("remove all pid\n");
	/* Iterate the slot table and remove each INUSE pid. ap_slot_remove
	 * sets REMOVING and drops the initial ref; the slot is skipped by
	 * subsequent iterations (state != INUSE), so inline iteration is safe.
	 * Grab a transient ref per slot so the ap stays alive across
	 * cancel_ap_scan_work + cancel_ap_swap_work + ap_slot_remove.
	 */
	for (i = 0; i < AP_MAX_SLOTS; i++) {
		struct ap_slot *s = ap_get_slot_at(i);
		pid_t pid;

		if (!s)
			continue;
		pid = s->pid;
		cancel_ap_scan_work(s->ap);
		cancel_ap_swap_work(s->ap);
		ap_slot_remove(pid);
		ap_put_slot(s); /* drop the transient ref */
	}

	spin_lock(&ham_lock);
	list_splice_init(&ham_pid_list, &ham_removed);
	spin_unlock(&ham_lock);

	list_for_each_entry_safe(ap_ham, tmp_ham, &ham_removed, node) {
		scnprintf(path, sizeof(path), "%d_t", ap_ham->pid);
		remove_proc_entry("tracking_info", ap_ham->pde);
		remove_proc_entry(path, NULL);
		list_del(&ap_ham->node);
		/* Wait for an in-flight reader before freeing the arrays. */
		mutex_lock(&ham_tracking_lock);
		destroy_access_ham_pid(ap_ham);
		mutex_unlock(&ham_tracking_lock);
	}

	down_write(&statistic_lock);
	list_for_each_entry_safe(ap_statistic, tmp_statistic,
				 &statistic_pid_list, node) {
		list_del(&ap_statistic->node);
		destroy_access_statistic_pid(ap_statistic);
	}
	up_write(&statistic_lock);
}

static inline void free_ap_bm(struct access_pid *ap)
{
	int i;
	if (!ap) {
		return;
	}
	for (i = 0; i < MAX_NUMNODES; i++) {
		vfree(ap->paddr_bm[i]);
		ap->paddr_bm[i] = NULL;
		ap->bm_len[i] = 0;
	}
}

int init_ap_bm(int node_len, u64 *node_page_count, struct access_pid *ap)
{
	size_t nr_bytes = sizeof(unsigned long);
	int i;

	for (i = 0; i < MAX_NUMNODES; i++) {
		ap->page_num[i] = 0;
		ap->bm_len[i] = BITS_TO_LONGS(node_page_count[i]);
		if (ap->bm_len[i] == 0)
			continue;
		ap->paddr_bm[i] = vzalloc(ap->bm_len[i] * nr_bytes);
		if (!ap->paddr_bm[i]) {
			pr_err("unable to allocate memory for bitmap on node %d of pid: %d\n",
			       i, ap->pid);
			free_ap_bm(ap);
			return -ENOMEM;
		}
	}

	return 0;
}

void change_ap_type(pid_t pid)
{
	struct ap_slot *slot = ap_get_slot(pid);

	if (!slot)
		return;
	down_write(&slot->ap_lock);
	slot->ap->type = NO_SCAN;
	up_write(&slot->ap_lock);
	pr_info("change scan type of pid: %d successfully\n", pid);
	ap_put_slot(slot);
}

void clean_last_ap_data(struct access_pid *ap)
{
	int i;
	for (i = 0; i < MAX_NUMNODES; i++) {
		vfree(ap->paddr_bm[i]);
		ap->paddr_bm[i] = NULL;
		ap->bm_len[i] = 0;
		ap->page_num[i] = 0;
	}
	if (ap->info.priors) {
		vfree(ap->info.priors);
		ap->info.priors = NULL;
	}
}

int access_walk_pagemap_prepare(struct access_pid *ap)
{
	int ret;
	u64 *nodes_page_count;

	if (!ap) {
		return -EINVAL;
	}
	if (ap->type != NORMAL_SCAN) {
		return 0;
	}

	nodes_page_count =
		kcalloc(MAX_NUMNODES, sizeof(*nodes_page_count), GFP_KERNEL);
	if (!nodes_page_count) {
		return -ENOMEM;
	}

	copy_node_page_count(nodes_page_count);
	for (int i = nr_local_numa; i < MAX_NUMNODES; i++) {
		nodes_page_count[i] = remote_ram_snapshot_page_count(
			ap->remote_snapshot, i, get_scan_page_size());
	}
	clean_last_ap_data(ap);
	ret = init_ap_bm(MAX_NUMNODES, nodes_page_count, ap);
	if (ret) {
		kfree(nodes_page_count);
		pr_err("unable to init access bitmap for pid: %d\n", ap->pid);
		return ret;
	}
	ret = init_vm_mapping(&ap->info);
	if (ret) {
		kfree(nodes_page_count);
		pr_err("unable to init vm mapping for pid: %d\n", ap->pid);
		free_ap_bm(ap);
		return ret;
	}
	kfree(nodes_page_count);
	return 0;
}

struct absolute_pos {
	unsigned long last_pos;
	unsigned long pos;
	long last_index;
	long index;
};

static int calc_absolute_pos(unsigned long *paddr_bm, size_t bm_len,
			     struct absolute_pos *abs_pos)
{
	unsigned long tmp_pos = abs_pos->last_pos + 1;
	long last_index = abs_pos->last_index;
	size_t nr_bm_bits = BITS_PER_BYTE * sizeof(unsigned long) * bm_len;

	if (!paddr_bm || bm_len == 0) {
		return -EINVAL;
	}

	if (unlikely(last_index == abs_pos->index)) {
		abs_pos->pos = abs_pos->last_pos;
		return 0;
	}
	if (unlikely(last_index > abs_pos->index)) {
		return -EINVAL;
	}

	while (tmp_pos < nr_bm_bits) {
		tmp_pos = find_next_bit(paddr_bm, nr_bm_bits, tmp_pos);
		if (tmp_pos == nr_bm_bits) {
			return -ERANGE;
		}
		if (++last_index == abs_pos->index) {
			abs_pos->pos = tmp_pos;
			return 0;
		}
		tmp_pos++;
	}

	return -ERANGE;
}

#define INITIAL_POS ULONG_MAX
#define INITIAL_POS_INDEX (-1)

static int check_migrate_params(int nid, u64 len, u64 *addr)
{
	if (nid < 0 || nid >= MAX_NUMNODES) {
		pr_err("invalid node %d passed to convert position to PA\n",
		       nid);
		return -EINVAL;
	}
	if (len == 0 || !addr) {
		pr_err("invalid length or address passed to check\n");
		return -EINVAL;
	}
	return 0;
}

static void convert_single_address(struct access_pid *ap, int nid,
				   int page_size, u64 *addr,
				   struct absolute_pos *abs_pos)
{
	int ret;

	/* firstly, calculate absolute position by relative position */
	abs_pos->index = *addr;
	ret = calc_absolute_pos(ap->paddr_bm[nid], ap->bm_len[nid], abs_pos);
	if (ret < 0) {
		pr_err_ratelimited("calculate pid %d %lluth page pos failed\n",
				   ap->pid, *addr);
		*addr = INVALID_PADDR;
		return;
	}

	abs_pos->last_index = abs_pos->index;
	abs_pos->last_pos = abs_pos->pos;
	pr_debug("convert node%d index %ld acidx %lu\n", nid, abs_pos->index,
		 abs_pos->pos);
	/* Secondly, calculate physical address by absolute position */
	if (nid < nr_local_numa) {
		ret = calc_acidx_paddr_acpi(nid, abs_pos->pos, addr, page_size);
	} else {
		ret = remote_ram_snapshot_acidx_paddr(ap->remote_snapshot, nid,
						      abs_pos->pos, addr,
						      page_size);
	}

	if (ret) {
		pr_err_ratelimited("calculate acidx %lx paddr failed\n",
				   abs_pos->index);
		*addr = INVALID_PADDR;
	}
}

/* Caller must ensures that addr is in ascending order */
int convert_pos_to_paddr_sorted(pid_t pid, int nid, u64 len, u64 *addr)
{
	u64 i;
	struct ap_slot *slot;
	struct access_pid *ap;
	struct absolute_pos abs_pos = { .last_pos = INITIAL_POS,
					.pos = INVALID_PADDR,
					.last_index = INITIAL_POS_INDEX,
					.index = INITIAL_POS_INDEX };
	int page_size = is_access_hugepage() ? g_pagesize_huge : PAGE_SIZE;
	int ret;

	ret = check_migrate_params(nid, len, addr);
	if (ret) {
		return ret;
	}

	slot = ap_get_slot(pid);
	if (!slot) {
		pr_err("invalid pid: %d passed to convert position to PA\n",
		       pid);
		return -EINVAL;
	}
	ap = slot->ap;

	down_read(&slot->ap_lock);
	pr_debug("%llu addresses of pid: %d on node%d has been converted\n",
		 len, pid, nid);
	for (i = 0; i < len; i++) {
		convert_single_address(ap, nid, page_size, &addr[i], &abs_pos);
		/* up to MAX_MIG_LIST_NR (2^28) entries; ap_lock is an rwsem */
		if (!(i % 4096))
			cond_resched();
	}
	up_read(&slot->ap_lock);

	ap_put_slot(slot);
	return 0;
}
EXPORT_SYMBOL(convert_pos_to_paddr_sorted);
