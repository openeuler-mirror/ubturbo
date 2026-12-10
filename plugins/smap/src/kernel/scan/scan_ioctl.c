// SPDX-License-Identifier: GPL-2.0-only
/*
 * Description: smap scan ioctl module
 */

#include <linux/fs.h>
#include <linux/ioctl.h>
#include <linux/cdev.h>
#include <linux/device.h>
#include <linux/vmalloc.h>
#include <linux/slab.h>
#include <linux/list.h>
#include <linux/numa.h>
#include <linux/mutex.h>

#include "acpi_mem.h"
#include "iomem.h"
#include "check.h"
#include "scan_main.h"
#include "smap_swap.h"
#include "scan_ioctl.h"
#include "access_pid.h"
#include "hist_ops.h"
#include "hist_tracking.h"

#undef pr_fmt
#define pr_fmt(fmt) "scan_ioctl: " fmt
#define MAX_NR_MIGOUT 40
#define MAX_NR_REMOVE MAX_NR_MIGOUT
#define SCHEDULE_INTERVAL (100000)

#define MAX_SCAN_PERIOD 60000
#define MAX_MIGRATE_PERIOD 300000

static dev_t ioctl_scan_dev;
static struct class *scan_class;
static struct cdev scan_cdev;
static struct device *scan_device;
static struct user_info ubturbo_ui = { 0 };

/*
 * Serializes the ioctls that change the tracked-pid tables (slot table, HAM
 * list, statistic list) and the /proc/smap tree. Each add path checks for an
 * existing pid and only inserts after a sleeping setup (page walks, procfs
 * creation), so without this two concurrent ADD_PID of one pid both miss the
 * check and both register /proc/smap/<pid> and a tracking entry. Removal and
 * procfs-root recreation take it too, so no subdirectory is created under a
 * root that is being torn down.
 */
static DEFINE_MUTEX(pid_table_mutex);
kuid_t procfs_kuid;
kgid_t procfs_kgid;
struct proc_dir_entry *smap_procfs_root = NULL;

static int check_msg_validity(struct access_add_pid_msg *msg)
{
	if (!msg) {
		pr_err("null pid message passed to access tracking\n");
		return -EINVAL;
	}
	int max_count = is_access_hugepage() ? MAX_2M_PROCESSES_CNT
					     : MAX_4K_PROCESSES_CNT;
	if (msg->count <= 0 || msg->count > max_count) {
		pr_err("invalid message count: %d passed to access tracking\n",
		       msg->count);
		return -EINVAL;
	}
	if (!msg->payload) {
		pr_err("null payload passed to access tracking\n");
		return -EINVAL;
	}
	/* stride = 定长头 + 尾部位图字数×8，范围由运行期 cap 折算，越界即非法 */
	if (msg->stride < sizeof(struct access_add_pid_payload) ||
	    msg->stride >
		    sizeof(struct access_add_pid_payload) +
			    NUMA_NODES_BIT_WORDS * sizeof(unsigned long)) {
		pr_err("invalid payload stride: %u passed to access tracking\n",
		       msg->stride);
		return -EINVAL;
	}
	return 0;
}

static int add_payload(int len, struct access_add_pid_payload *payload,
		       u32 stride, int page_size)
{
	int ret;
	ret = access_add_ham_pid(len, payload, stride);
	if (ret) {
		pr_err("failed to add HAM pid tracking task, ret: %d\n", ret);
		return ret;
	}
	ret = access_add_statistic_pid(len, payload, stride, page_size);
	if (ret) {
		pr_err("failed to add statistic pid tracking task, ret: %d\n",
		       ret);
		return ret;
	}
	ret = access_add_pid(len, payload, stride);
	return ret;
}

static bool check_payload_validity(struct access_add_pid_payload *payload,
				   int len, u32 stride)
{
	int i;

	for (i = 0; i < len; i++) {
		struct access_add_pid_payload *p =
			access_add_pid_payload_at(payload, i, stride);

		if (p->pid == NON_EXIST_PID)
			continue;
		if (p->nr_words > NUMA_NODES_BIT_WORDS) {
			pr_err("invalid numa_nodes words %u of message payload[%d]\n",
			       p->nr_words, i);
			return false;
		}
		pr_debug(
			"[%d] pid %d, numa_nodes %*pb, scan_time %u, ntimes %u, duration %u, type %d\n",
			i, p->pid, (int)(p->nr_words * BITS_PER_LONG),
			p->numa_nodes, p->scan_time, p->ntimes, p->duration,
			p->type);
		if (p->type >= MAX_SCAN_TYPE || p->type < 0) {
			pr_err("invalid scan type %d of message payload[%d]\n",
			       p->type, i);
			return false;
		}
		if (p->ntimes == 0) {
			pr_err("invalid scan times %d of message payload[%d]\n",
			       p->ntimes, i);
			return false;
		}
		if (p->scan_time == 0 || p->scan_time > MAX_SCAN_PERIOD) {
			pr_err("invalid scan time %d of message payload[%d]\n",
			       p->scan_time, i);
			return false;
		}
		if (p->ntimes > (MAX_MIGRATE_PERIOD / p->scan_time)) {
			pr_err("invalid scan ntimes %d of message payload[%d]\n",
			       p->ntimes, i);
			return false;
		}
	}

	return true;
}

static long ioctl_add_pid(void __user *argp)
{
	int ret = 0;
	struct access_add_pid_msg msg;
	struct access_add_pid_payload *payload;
	int page_size = get_scan_page_size();

	if (copy_from_user(&msg, argp, sizeof(msg)))
		return -EFAULT;
	if (check_msg_validity(&msg))
		return -EINVAL;

	payload = vzalloc((size_t)msg.count * msg.stride);
	if (!payload) {
		pr_err("unable to allocate memory for access pid payload\n");
		return -ENOMEM;
	}
	if (copy_from_user(payload, msg.payload,
			   (size_t)msg.count * msg.stride)) {
		ret = -EFAULT;
		goto out_free_payload;
	}

	pr_info("adding pid payload:\n");
	if (!check_payload_validity(payload, msg.count, msg.stride)) {
		ret = -EINVAL;
		goto out_free_payload;
	}
	mutex_lock(&pid_table_mutex);
	ret = add_payload(msg.count, payload, msg.stride, page_size);
	mutex_unlock(&pid_table_mutex);
out_free_payload:
	vfree(payload);
	return ret;
}

static long ioctl_remove_pid(void __user *argp)
{
	int i;
	struct access_remove_pid_msg msg;
	struct access_remove_pid_payload *payload;
	if (copy_from_user(&msg, argp, sizeof(msg)))
		return -EFAULT;
	if (msg.count <= 0 || msg.count > MAX_NR_REMOVE)
		return -EINVAL;
	if (!msg.payload) {
		pr_err("null payload passed to access remove pid\n");
		return -EINVAL;
	}
	payload = vzalloc(sizeof(struct access_remove_pid_payload) * msg.count);
	if (!payload) {
		pr_err("unable to allocate memory for access pid payload\n");
		return -ENOMEM;
	}
	if (copy_from_user(payload, msg.payload,
			   sizeof(struct access_remove_pid_payload) *
				   msg.count)) {
		vfree(payload);
		return -EFAULT;
	}
	pr_info("remove pid payload\n");
	for (i = 0; i < msg.count; i++)
		pr_info("[%d] pid %d\n", i, payload[i].pid);

	mutex_lock(&pid_table_mutex);
	access_remove_pid(msg.count, payload);
	access_remove_ham_pid(msg.count, payload);
	access_remove_statistic_pid(msg.count, payload);
	mutex_unlock(&pid_table_mutex);
	vfree(payload);
	return 0;
}

static long ioctl_remove_all_pid(void __user *argp)
{
	mutex_lock(&pid_table_mutex);
	access_remove_all_pid();
	mutex_unlock(&pid_table_mutex);
	return 0;
}

static void remove_procfs_root(void)
{
	proc_remove(smap_procfs_root);
	smap_procfs_root = NULL;
}

static int create_procfs_root(kuid_t kuid, kgid_t kgid)
{
	smap_procfs_root = proc_mkdir(SMAP_PROC_ROOT, NULL);
	if (!smap_procfs_root) {
		pr_err("failed to create /proc/%s\n", SMAP_PROC_ROOT);
		return -ENOMEM;
	}
	proc_set_user(smap_procfs_root, kuid, kgid);
	return 0;
}

static inline bool is_user_unchanged(struct user_info *ui)
{
	return ui && ui->uid == ubturbo_ui.uid && ui->gid == ubturbo_ui.gid;
}

/*
 * The daemon issues this on every start. Same user as last time: keep the
 * root and only recreate the pid entries a previous attach failed to create,
 * so such a failure heals on the next start as it did when the root was
 * rebuilt every time. Otherwise (re)create the root owned by the caller. Tracked pids keep
 * pointers to their /proc/smap/<pid> entries and proc_remove() of the root
 * would free those entries under them (the next REMOVE_PID then
 * proc_remove()s freed memory), so detach them properly first and recreate
 * them under the new root. Pids stay tracked across a daemon crash, so this
 * path does see tracked pids.
 */
static long ioctl_create_smap_procfs(void __user *argp)
{
	int ret = 0;
	struct user_info temp_ui;
	kuid_t kuid;
	kgid_t kgid;

	if (copy_from_user(&temp_ui, argp, sizeof(temp_ui)))
		return -EFAULT;
	kuid = make_kuid(&init_user_ns, temp_ui.uid);
	kgid = make_kgid(&init_user_ns, temp_ui.gid);
	if (!uid_valid(kuid) || !gid_valid(kgid))
		return -EINVAL;

	mutex_lock(&pid_table_mutex);
	if (smap_procfs_root && is_user_unchanged(&temp_ui)) {
		pr_info("procfs root directory unchanged\n");
		/* Retry entries a previous attach failed to create; pids that
		 * already have one are skipped. */
		access_pid_procfs_attach_all();
		goto out_unlock;
	}

	if (smap_procfs_root) {
		access_pid_procfs_detach_all();
		remove_procfs_root();
	}
	ret = create_procfs_root(kuid, kgid);
	if (ret)
		goto out_unlock;
	procfs_kuid = kuid;
	procfs_kgid = kgid;
	ubturbo_ui = temp_ui;
	access_pid_procfs_attach_all();
	pr_info("procfs root directory created for %u:%u\n", temp_ui.uid,
		temp_ui.gid);
out_unlock:
	mutex_unlock(&pid_table_mutex);
	return ret;
}

#ifndef BYTES_PER_LONG
#define BYTES_PER_LONG 8
#endif

/* Return the tracked PID's page counts. Callers read them after its scan-ready event. */
static long ioctl_walk_pagemap(void __user *argp)
{
	struct smap_pid_page_num *param;
	struct ap_slot *s;
	struct access_pid *ap;
	bool found = false;
	int i;

	/* param 含 SMAP_MAX_NUMNODES 个 size_t（约 8KB），不能放在内核栈上 */
	param = kzalloc(sizeof(*param), GFP_KERNEL);
	if (!param)
		return -ENOMEM;

	if (copy_from_user(param, argp, sizeof(*param))) {
		kfree(param);
		return -EFAULT;
	}

	for (i = 0; i < AP_MAX_SLOTS && !found; i++) {
		s = ap_get_slot_at(i);
		if (!s)
			continue;
		down_read(&s->ap_lock);
		ap = s->ap;
		if (ap->type == NORMAL_SCAN && ap->pid == param->pid) {
			/* ap->page_num 按内核 MAX_NUMNODES 定维，ABI 流按
			 * SMAP_MAX_NUMNODES 定宽：先清零再拷贝，超出内核节点
			 * 空间的槽位保持 0（与用户态解析一致，见
			 * manage_scan.c ParseBitmapNrPages） */
			memset(param->page_num, 0, sizeof(param->page_num));
			memcpy(param->page_num, ap->page_num,
			       sizeof(ap->page_num));
			found = true;
		}
		up_read(&s->ap_lock);
		ap_put_slot(s);
	}

	if (!found) {
		pr_debug("walk pagemap: pid %d not tracked\n", param->pid);
		kfree(param);
		return -ESRCH;
	}

	if (copy_to_user(argp, param, sizeof(*param))) {
		kfree(param);
		return -EFAULT;
	}

	kfree(param);
	return 0;
}

static int smap_scan_open(struct inode *inode, struct file *file)
{
	return 0;
}

static int smap_scan_release(struct inode *inode, struct file *file)
{
	return 0;
}

static void update_tracking_data(u16 *tracking_data,
				 struct statistics_tracking_info *stat_info,
				 struct tracking_info_payload *payload_info)
{
	u64 j;
	u32 i, idx;
	payload_info->length =
		payload_info->length > (stat_info->page_num[L1] +
					stat_info->page_num[L2])
			? (stat_info->page_num[L1] + stat_info->page_num[L2])
			: payload_info->length;

	for (idx = 0; idx + SCHEDULE_INTERVAL <= payload_info->length;
	     idx += SCHEDULE_INTERVAL) {
		for (i = 0; i < SCHEDULE_INTERVAL; i++) {
			for (j = 0; j < stat_info->window_num; j++)
				tracking_data[idx + i] +=
					stat_info->sliding_windows[j][idx + i];
		}
		cond_resched();
	}

	for (; idx < payload_info->length; idx++) {
		for (j = 0; j < stat_info->window_num; j++)
			tracking_data[idx] +=
				stat_info->sliding_windows[j][idx];
	}
}

static long ioctl_get_tracking(void __user *argp)
{
	int ret = 0;
	struct tracking_info_payload msg;
	u16 *tracking_data;
	struct statistics_tracking_info *tmp;
	pr_info("Receive ioctl get tracking\n");
	if (copy_from_user(&msg, argp, sizeof(msg)))
		return -EFAULT;

	if (msg.length == 0 || msg.length > SMAP_TRACKING_LENGTH_MAX) {
		pr_err("invalid message length %u passed to get tracking data\n",
		       msg.length);
		return -EINVAL;
	}

	if (!msg.data) {
		pr_err("null buffer passed to get tracking data\n");
		return -EINVAL;
	}
	tracking_data = vzalloc(sizeof(u16) * msg.length);
	if (!tracking_data) {
		pr_err("unable to allocate memory for tracking data payload\n");
		return -ENOMEM;
	}

	down_read(&statistic_lock);
	list_for_each_entry(tmp, &statistic_pid_list, node) {
		if (tmp->pid == msg.pid)
			update_tracking_data(tracking_data, tmp, &msg);
	}
	up_read(&statistic_lock);
	/* GET_TRACKING 为 DFX 统计扫描频次，保留原始 u16 真值，不做压缩 */
	if (copy_to_user(argp, &msg, sizeof(msg))) {
		pr_err("failed to copy message to user space\n");
		ret = -EFAULT;
		goto out_free;
	}
	if (copy_to_user(msg.data, tracking_data, sizeof(u16) * msg.length)) {
		pr_err("failed to copy tracking data to user space buffer\n");
		ret = -EFAULT;
	}
	pr_info("Exit ioctl get tracking, ret: %d, outlen: %d\n", ret,
		msg.length);
out_free:
	vfree(tracking_data);
	return ret;
}

static long ioctl_get_nr_local_numa(void __user *argp)
{
	if (copy_to_user(argp, &nr_local_numa, sizeof(int))) {
		pr_err("copy_to_user nr_local_numa failed\n");
		return -EFAULT;
	}
	pr_info("passed nr_local_numa %d to user space\n", nr_local_numa);
	return 0;
}

static long ioctl_set_scan_cpu(void __user *argp)
{
	struct smap_scan_cpu_range range;

	if (copy_from_user(&range, argp, sizeof(range))) {
		pr_err("copy_from_user smap_scan_cpu_range failed\n");
		return -EFAULT;
	}

	if (range.cpu_min > range.cpu_max ||
	    range.cpu_max >= num_possible_cpus()) {
		pr_err("invalid scan cpu range: %d-%d\n", range.cpu_min,
		       range.cpu_max);
		return -EINVAL;
	}

	if (set_scan_cpus(range.cpu_min, range.cpu_max)) {
		pr_err("failed to set scan cpu range: %d-%d\n", range.cpu_min,
		       range.cpu_max);
		return -EINVAL;
	}
	return 0;
}

static long ioctl_tracking_restart_pid(unsigned long arg)
{
	return access_tracking_restart_pid((pid_t)arg);
}

static long ioctl_tracking_page_size(unsigned long arg)
{
	return access_tracking_set_page_size((u8)arg);
}

static long ioctl_tracking_scan_mode(unsigned long arg)
{
	return set_remote_scan_mode((u8)arg);
}

static long ioctl_set_swap_config(void __user *argp)
{
	struct smap_swap_cfg cfg;
	int ret;

	if (!argp || copy_from_user(&cfg, argp, sizeof(cfg)))
		return -EFAULT;

	/*
	 * Threshold and the hugetlb-swap capability come with the switch:
	 * switch-on delivers both atomically; switch-off only stops the
	 * swap activity (set_swap_enable purges all staged buffers) and no
	 * threshold update is needed.
	 */
	if (cfg.enable) {
		ret = set_l3_cold_threshold(cfg.l3_cold_threshold);
		if (ret)
			return ret;
	}
	smap_swap_set_hugetlb(cfg.hugetlb_swap != 0);
	set_swap_enable((int)cfg.enable);
	pr_info("swap config applied: enable=%u threshold=%u hugetlb=%d\n",
		cfg.enable, cfg.l3_cold_threshold, smap_swap_hugetlb_enabled());
	return 0;
}

static long ioctl_tracking_ub_watch(void __user *argp)
{
	struct ub_flux_mb_statistic *result;
	int ret;

	if (!argp || !is_remote_scan_hist_active())
		return -ENODEV;
	/* flux[SMAP_MAX_NUMNODES] 约 3KB，超过内核推荐的单栈帧大小，改用堆分配 */
	result = kvcalloc(1, sizeof(*result), GFP_KERNEL);
	if (!result)
		return -ENOMEM;
	ret = hist_tracking_ub_watch(result);
	if (ret) {
		kvfree(result);
		return ret;
	}
	ret = copy_to_user(argp, result, sizeof(*result)) ? -EFAULT : 0;
	kvfree(result);
	return ret;
}

static long ioctl_tracking_ub_watch_config(void __user *argp)
{
	struct ub_watch_config config;

	if (!is_remote_scan_hist_active())
		return -ENODEV;
	if (copy_from_user(&config, argp, sizeof(config)))
		return -EFAULT;
	return hist_tracking_ub_watch_config(config.duration_ms);
}

static long smap_scan_ioctl(struct file *file, unsigned int cmd,
			    unsigned long arg)
{
	void __user *argp = (void __user *)arg;
	int rc = 0;

	if (_IOC_TYPE(cmd) != SMAP_ACCESS_MAGIC)
		return -EINVAL;

	pr_debug("enter smap_scan_ioctl, nr %u\n", _IOC_NR(cmd));
	switch (cmd) {
	case SMAP_IOCTL_PAGE_SIZE_SET_CMD:
		return ioctl_tracking_page_size(arg);
	case SMAP_IOCTL_SCAN_MODE_SET_CMD:
		return ioctl_tracking_scan_mode(arg);
	case SMAP_IOCTL_UB_WATCH_CMD:
		return ioctl_tracking_ub_watch(argp);
	case SMAP_IOCTL_UB_WATCH_CONFIG_CMD:
		return ioctl_tracking_ub_watch_config(argp);
	case SMAP_ACCESS_ADD_PID:
		return ioctl_add_pid(argp);
	case SMAP_ACCESS_REMOVE_PID:
		return ioctl_remove_pid(argp);
	case SMAP_ACCESS_REMOVE_ALL_PID:
		return ioctl_remove_all_pid(argp);
	case SMAP_ACCESS_WALK_PAGEMAP:
		return ioctl_walk_pagemap(argp);
	case SMAP_ACCESS_GET_TRACKING:
		return ioctl_get_tracking(argp);
	case SMAP_ACCESS_CREATE_PROCFS:
		return ioctl_create_smap_procfs(argp);
	case SMAP_ACCESS_GET_NR_LOCAL_NUMA:
		return ioctl_get_nr_local_numa(argp);
	case SMAP_ACCESS_REFRESH_REMOTE_RAM:
		rc = refresh_remote_ram();
		if (!rc)
			hist_set_iomem();
		return rc;
	case SMAP_ACCESS_SET_SCAN_CPU:
		return ioctl_set_scan_cpu(argp);
	case SMAP_IOCTL_TRACKING_CMD:
		return ioctl_tracking_restart_pid(arg);
	case SMAP_IOCTL_SWAP_CONFIG_CMD:
		return ioctl_set_swap_config(argp);
	default:
		rc = -ENOTTY;
	}
	pr_debug("exit smap_scan_ioctl, rc %d\n", rc);

	return rc;
}

static struct file_operations smap_scan_fops = {
	.owner = THIS_MODULE,
	.open = smap_scan_open,
	.unlocked_ioctl = smap_scan_ioctl,
	.release = smap_scan_release,
};

void scan_dev_exit(void)
{
	device_destroy(scan_class, ioctl_scan_dev);
	class_destroy(scan_class);
	cdev_del(&scan_cdev);
	unregister_chrdev_region(ioctl_scan_dev, DEVICE_MINOR_COUNT);
}

int scan_dev_init(void)
{
	int rc = alloc_chrdev_region(&ioctl_scan_dev, DEVICE_BASE_MINOR,
				     DEVICE_MINOR_COUNT, SCAN_DEV);
	if (rc < 0) {
		pr_err("unable to allocate scan character device region\n");
		return rc;
	}

	cdev_init(&scan_cdev, &smap_scan_fops);

	rc = cdev_add(&scan_cdev, ioctl_scan_dev, 1);
	if (rc) {
		pr_err("unable to add scan device to the system\n");
		goto err_cdev;
	}
	scan_class = class_create(SCAN_CLASS);
	if (IS_ERR(scan_class)) {
		pr_err("unable to create the scan class\n");
		rc = PTR_ERR(scan_class);
		goto err_class;
	}

	scan_device = device_create(scan_class, NULL, ioctl_scan_dev, NULL,
				    SCAN_DEVICE);
	if (IS_ERR(scan_device)) {
		pr_err("unable to create the scan device\n");
		rc = PTR_ERR(scan_device);
		goto err_device;
	}

	return 0;

err_device:
	class_destroy(scan_class);
err_class:
	cdev_del(&scan_cdev);
err_cdev:
	unregister_chrdev_region(ioctl_scan_dev, DEVICE_MINOR_COUNT);
	return rc;
}

void scan_ioctl_exit(void)
{
	mutex_lock(&pid_table_mutex);
	access_remove_all_pid();
	remove_procfs_root();
	mutex_unlock(&pid_table_mutex);
	scan_dev_exit();
}

int scan_ioctl_init(void)
{
	return scan_dev_init();
}
