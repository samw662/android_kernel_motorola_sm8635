// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2021, The Linux Foundation. All rights reserved.
 * Copyright (c) 2022-2024 Qualcomm Innovation Center, Inc. All rights reserved.
 */

#include <linux/bitmap.h>
#include <linux/kthread.h>
#include <linux/notifier.h>
#include <linux/pagevec.h>
#include <linux/shmem_fs.h>
#include <linux/swap.h>
#include <linux/version.h>

#include "kgsl_reclaim.h"
#include "kgsl_sharedmem.h"
#include "kgsl_trace.h"

/*
 * Reclaiming excessive number of pages from a process will impact launch
 * latency for the subsequent launch of the process. After measuring the
 * launch latencies by having various maximum limits, it has been decided
 * that allowing 30MB (7680 pages) of relcaim per process will have little
 * impact and the latency will be within acceptable limit.
 */
static u32 kgsl_reclaim_max_page_limit = 7680;

/* Setting this to 0 means we reclaim pages as specified in shrinker call */
static u32 kgsl_nr_to_scan;

/* Stock uses bits 0..11 of a nonzero value in units of 256 pages. */
#define RECLAIM_ALL_BUDGETS	BIT(12)

static void kgsl_reclaim_background_work(struct work_struct *work);
static DECLARE_WORK(reclaim_work, kgsl_reclaim_background_work);
static DEFINE_SPINLOCK(request_lock);
/* Count individual passes without allocating memory in reclaim or sysfs. */
static u64 manual_count[RECLAIM_ALL_BUDGETS];
static DECLARE_BITMAP(manual_pending, RECLAIM_ALL_BUDGETS);
static unsigned int next_budget;
static u32 shrink_pages;
static bool reclaim_running;
/* Protected by request_lock; foreground restores remain available across PM. */
static bool foreground_enabled;
/* Serializes queue activation and draining; producers never take this mutex. */
static DEFINE_MUTEX(reclaim_lifecycle_lock);
static bool reclaim_initialized;
static bool reclaim_suspended;

static int kgsl_memdesc_get_reclaimed_pages(struct kgsl_mem_entry *entry)
{
	struct kgsl_memdesc *memdesc = &entry->memdesc;
	int i, ret;
	struct page *page;

	for (i = 0; i < memdesc->page_count; i++) {
		if (memdesc->pages[i])
			continue;

		page = shmem_read_mapping_page_gfp(
			memdesc->shmem_filp->f_mapping, i, kgsl_gfp_mask(0));

		if (IS_ERR(page))
			return PTR_ERR(page);

		kgsl_page_sync(memdesc->dev, page, PAGE_SIZE, DMA_BIDIRECTIONAL);

		/*
		 * Update the pages array only if vmfault has not
		 * updated it meanwhile
		 */
		spin_lock(&memdesc->lock);
		if (!memdesc->pages[i]) {
			memdesc->pages[i] = page;
			atomic_dec(&entry->priv->unpinned_page_count);
		} else
			put_page(page);
		spin_unlock(&memdesc->lock);
	}

	ret = kgsl_mmu_map(memdesc->pagetable, memdesc);
	if (ret)
		return ret;

	trace_kgsl_reclaim_memdesc(entry, false);

	memdesc->priv &= ~KGSL_MEMDESC_RECLAIMED;
	memdesc->priv &= ~KGSL_MEMDESC_SKIP_RECLAIM;

	return 0;
}

int kgsl_reclaim_to_pinned_state(
		struct kgsl_process_private *process)
{
	struct kgsl_mem_entry *entry, *valid_entry;
	int next = 0, ret = 0, count;

	mutex_lock(&process->reclaim_lock);

	if (test_bit(KGSL_PROC_PINNED_STATE, &process->state))
		goto done;

	count = atomic_read(&process->unpinned_page_count);

	for ( ; ; ) {
		valid_entry = NULL;
		spin_lock(&process->mem_lock);
		entry = idr_get_next(&process->mem_idr, &next);
		if (entry == NULL) {
			spin_unlock(&process->mem_lock);
			break;
		}

		if (entry->memdesc.priv & KGSL_MEMDESC_RECLAIMED)
			valid_entry = kgsl_mem_entry_get(entry);
		spin_unlock(&process->mem_lock);

		if (valid_entry) {
			ret = kgsl_memdesc_get_reclaimed_pages(entry);
			kgsl_mem_entry_put(entry);
			if (ret)
				goto done;
		}

		next++;
	}

	trace_kgsl_reclaim_process(process, count, false);
	set_bit(KGSL_PROC_PINNED_STATE, &process->state);
done:
	mutex_unlock(&process->reclaim_lock);
	return ret;
}

static void kgsl_reclaim_foreground_work(struct work_struct *work)
{
	struct kgsl_process_private *process =
		container_of(work, struct kgsl_process_private, fg_work);

	if (test_bit(KGSL_PROC_STATE, &process->state))
		kgsl_reclaim_to_pinned_state(process);
	kgsl_process_private_put(process);
}

static ssize_t kgsl_proc_state_show(struct kobject *kobj,
		struct kgsl_process_attribute *attr, char *buf)
{
	struct kgsl_process_private *process =
		container_of(kobj, struct kgsl_process_private, kobj);

	if (test_bit(KGSL_PROC_STATE, &process->state))
		return scnprintf(buf, PAGE_SIZE, "foreground\n");
	else
		return scnprintf(buf, PAGE_SIZE, "background\n");
}

static ssize_t kgsl_proc_state_store(struct kobject *kobj,
	struct kgsl_process_attribute *attr, const char *buf, ssize_t count)
{
	struct kgsl_process_private *process =
		container_of(kobj, struct kgsl_process_private, kobj);

	if (sysfs_streq(buf, "foreground")) {
		/*
		 * Serialize fg_work submitters. A pending callback already owns
		 * a reference and will check the latest foreground hint. Once
		 * it starts running, a new submission needs its own reference.
		 */
		spin_lock(&request_lock);
		if (!foreground_enabled) {
			spin_unlock(&request_lock);
			return -ENODEV;
		}
		if (!test_and_set_bit(KGSL_PROC_STATE, &process->state) &&
		    !work_pending(&process->fg_work) &&
		    kgsl_process_private_get(process))
			kgsl_schedule_work(&process->fg_work);
		spin_unlock(&request_lock);
	} else if (sysfs_streq(buf, "background")) {
		clear_bit(KGSL_PROC_STATE, &process->state);
	} else
		return -EINVAL;

	return count;
}

static ssize_t gpumem_reclaimed_show(struct kobject *kobj,
		struct kgsl_process_attribute *attr, char *buf)
{
	struct kgsl_process_private *process =
		container_of(kobj, struct kgsl_process_private, kobj);

	return scnprintf(buf, PAGE_SIZE, "%d\n",
		atomic_read(&process->unpinned_page_count) << PAGE_SHIFT);
}

PROCESS_ATTR(state, 0644, kgsl_proc_state_show, kgsl_proc_state_store);
PROCESS_ATTR(gpumem_reclaimed, 0444, gpumem_reclaimed_show, NULL);

static const struct attribute *proc_reclaim_attrs[] = {
	&attr_state.attr,
	&attr_gpumem_reclaimed.attr,
	NULL,
};

void kgsl_reclaim_proc_sysfs_init(struct kgsl_process_private *process)
{
	WARN_ON(sysfs_create_files(&process->kobj, proc_reclaim_attrs));
}

ssize_t kgsl_proc_max_reclaim_limit_store(struct device *dev,
		struct device_attribute *attr, const char *buf, size_t count)
{
	u32 value;
	int ret = kstrtou32(buf, 0, &value);

	if (ret)
		return ret;
	WRITE_ONCE(kgsl_reclaim_max_page_limit, value);
	return count;
}

ssize_t kgsl_proc_max_reclaim_limit_show(struct device *dev,
		struct device_attribute *attr, char *buf)
{
	return scnprintf(buf, PAGE_SIZE, "%d\n", READ_ONCE(kgsl_reclaim_max_page_limit));
}

ssize_t kgsl_nr_to_scan_store(struct device *dev,
		struct device_attribute *attr, const char *buf, size_t count)
{
	u32 value;
	int ret = kstrtou32(buf, 0, &value);

	if (ret)
		return ret;
	WRITE_ONCE(kgsl_nr_to_scan, value);
	return count;
}

ssize_t kgsl_nr_to_scan_show(struct device *dev,
		struct device_attribute *attr, char *buf)
{
	return scnprintf(buf, PAGE_SIZE, "%d\n", READ_ONCE(kgsl_nr_to_scan));
}

static void kgsl_release_page_vec(struct pagevec *pvec)
{
	check_move_unevictable_pages(pvec);
	__pagevec_release(pvec);
}

static u32 kgsl_reclaim_process(struct kgsl_process_private *process,
		u32 pages_to_reclaim)
{
	struct kgsl_memdesc *memdesc;
	struct kgsl_mem_entry *entry, *valid_entry;
	u32 next = 0, remaining = pages_to_reclaim;

	/*
	 * If we do not get the lock here, it means that the buffers are
	 * being pinned back. So do not keep waiting here as we would anyway
	 * return empty handed once the lock is acquired.
	 */
	if (!mutex_trylock(&process->reclaim_lock))
		return 0;

	while (remaining) {
		u32 limit = READ_ONCE(kgsl_reclaim_max_page_limit);
		u32 unpinned = atomic_read(&process->unpinned_page_count);

		if (unpinned >= limit)
			break;

		/* Abort reclaim if process submitted work. */
		if (atomic_read(&process->cmd_count))
			break;

		/* Abort reclaim if process foreground hint is received. */
		if (test_bit(KGSL_PROC_STATE, &process->state))
			break;

		valid_entry = NULL;
		spin_lock(&process->mem_lock);
		entry = idr_get_next(&process->mem_idr, &next);
		if (entry == NULL) {
			spin_unlock(&process->mem_lock);
			break;
		}

		memdesc = &entry->memdesc;
		if (!entry->pending_free &&
				(memdesc->priv & KGSL_MEMDESC_CAN_RECLAIM) &&
				!(memdesc->priv & KGSL_MEMDESC_RECLAIMED) &&
				!(memdesc->priv & KGSL_MEMDESC_SKIP_RECLAIM))
			valid_entry = kgsl_mem_entry_get(entry);
		spin_unlock(&process->mem_lock);

		if (!valid_entry) {
			next++;
			continue;
		}

		/* Do not reclaim pages mapped into a VBO */
		if (atomic_read(&valid_entry->vbo_count)) {
			kgsl_mem_entry_put(entry);
			next++;
			continue;
		}

		if (memdesc->page_count > limit - unpinned) {
			kgsl_mem_entry_put(entry);
			next++;
			continue;
		}

		if (memdesc->page_count > remaining) {
			kgsl_mem_entry_put(entry);
			next++;
			continue;
		}

		if (!kgsl_mmu_unmap(memdesc->pagetable, memdesc)) {
			int i;
			struct pagevec pvec;

			/*
			 * Pages that are first allocated are by default added to
			 * unevictable list. To reclaim them, we first clear the
			 * AS_UNEVICTABLE flag of the shmem file address space thus
			 * check_move_unevictable_pages() places them on the
			 * evictable list.
			 *
			 * Once reclaim is done, hint that further shmem allocations
			 * will have to be on the unevictable list.
			 */
			mapping_clear_unevictable(memdesc->shmem_filp->f_mapping);
			pagevec_init(&pvec);
			for (i = 0; i < memdesc->page_count; i++) {
				set_page_dirty_lock(memdesc->pages[i]);
				spin_lock(&memdesc->lock);
				pagevec_add(&pvec, memdesc->pages[i]);
				memdesc->pages[i] = NULL;
				atomic_inc(&process->unpinned_page_count);
				spin_unlock(&memdesc->lock);
				if (pagevec_count(&pvec) == PAGEVEC_SIZE)
					kgsl_release_page_vec(&pvec);
				remaining--;
			}
			if (pagevec_count(&pvec))
				kgsl_release_page_vec(&pvec);

			reclaim_shmem_address_space(memdesc->shmem_filp->f_mapping);
			mapping_set_unevictable(memdesc->shmem_filp->f_mapping);
			memdesc->priv |= KGSL_MEMDESC_RECLAIMED;
			trace_kgsl_reclaim_memdesc(entry, true);
		}

		kgsl_mem_entry_put(entry);
		next++;
	}

	if (next)
		clear_bit(KGSL_PROC_PINNED_STATE, &process->state);

	trace_kgsl_reclaim_process(process, pages_to_reclaim - remaining, true);
	mutex_unlock(&process->reclaim_lock);

	return (pages_to_reclaim - remaining);
}

static void kgsl_reclaim_background_pages(u32 nr_pages)
{
	u32 bg_proc = 0;
	u64 pp_nr_pages;
	struct list_head kgsl_reclaim_process_list;
	struct kgsl_process_private *process, *next;

	INIT_LIST_HEAD(&kgsl_reclaim_process_list);
	read_lock(&kgsl_driver.proclist_lock);
	list_for_each_entry(process, &kgsl_driver.process_list, list) {
		if (test_bit(KGSL_PROC_STATE, &process->state) ||
				!kgsl_process_private_get(process))
			continue;

		bg_proc++;
		list_add(&process->reclaim_list, &kgsl_reclaim_process_list);
	}
	read_unlock(&kgsl_driver.proclist_lock);

	list_for_each_entry(process, &kgsl_reclaim_process_list, reclaim_list) {
		if (!nr_pages)
			break;

		pp_nr_pages = nr_pages;
		do_div(pp_nr_pages, bg_proc--);
		nr_pages -= kgsl_reclaim_process(process, pp_nr_pages);
	}

	list_for_each_entry_safe(process, next,
			&kgsl_reclaim_process_list, reclaim_list) {
		list_del(&process->reclaim_list);
		kgsl_process_private_put(process);
	}
}

static void kgsl_reclaim_background_work(struct work_struct *work)
{
	unsigned int budget;
	u32 pages;

	spin_lock(&request_lock);
	while (reclaim_running) {
		budget = find_next_bit_wrap(manual_pending, RECLAIM_ALL_BUDGETS, next_budget);
		pages = shrink_pages;
		if (budget == RECLAIM_ALL_BUDGETS && !pages)
			break;

		shrink_pages = 0;
		if (budget < RECLAIM_ALL_BUDGETS) {
			if (!--manual_count[budget])
				__clear_bit(budget, manual_pending);
			next_budget = (budget + 1) % RECLAIM_ALL_BUDGETS;
		}
		spin_unlock(&request_lock);

		if (pages)
			kgsl_reclaim_background_pages(pages);
		if (budget < RECLAIM_ALL_BUDGETS)
			kgsl_reclaim_background_pages(budget << 8);
		cond_resched();

		spin_lock(&request_lock);
	}
	spin_unlock(&request_lock);
}

static ssize_t reclaim_all_store(struct device *dev,
		struct device_attribute *attr, const char *buf, size_t count)
{
	unsigned int value;
	int ret = kstrtouint(buf, 0, &value);

	if (ret)
		return ret;
	if (value) {
		unsigned int budget = value & (RECLAIM_ALL_BUDGETS - 1);

		spin_lock(&request_lock);
		manual_count[budget]++;
		__set_bit(budget, manual_pending);
		if (reclaim_running)
			kgsl_schedule_work(&reclaim_work);
		spin_unlock(&request_lock);
	}
	return count;
}
static DEVICE_ATTR_WO(reclaim_all);

/* Shrinker callback functions */
static unsigned long
kgsl_reclaim_shrink_scan_objects(struct shrinker *shrinker,
		struct shrink_control *sc)
{
	u32 pages = READ_ONCE(kgsl_nr_to_scan);

	if (!current_is_kswapd())
		return 0;

	if (!pages)
		pages = min_t(unsigned long, sc->nr_to_scan, U32_MAX);

	spin_lock(&request_lock);
	/* Let vmscan defer this scan while the previous one is still pending. */
	if (!reclaim_running || shrink_pages) {
		spin_unlock(&request_lock);
		return SHRINK_STOP;
	}
	shrink_pages = pages;
	kgsl_schedule_work(&reclaim_work);
	spin_unlock(&request_lock);
	return pages;
}

static unsigned long
kgsl_reclaim_shrink_count_objects(struct shrinker *shrinker,
		struct shrink_control *sc)
{
	struct kgsl_process_private *process;
	unsigned long count_reclaimable = 0;
	u32 limit = READ_ONCE(kgsl_reclaim_max_page_limit);

	if (!current_is_kswapd() || !READ_ONCE(reclaim_running))
		return 0;

	read_lock(&kgsl_driver.proclist_lock);
	list_for_each_entry(process, &kgsl_driver.process_list, list) {
		u32 unpinned = atomic_read(&process->unpinned_page_count);

		if (!test_bit(KGSL_PROC_STATE, &process->state) && unpinned < limit)
			count_reclaimable += limit - unpinned;
	}
	read_unlock(&kgsl_driver.proclist_lock);

	return count_reclaimable;
}

/* Shrinker callback data*/
static struct shrinker kgsl_reclaim_shrinker = {
	.count_objects = kgsl_reclaim_shrink_count_objects,
	.scan_objects = kgsl_reclaim_shrink_scan_objects,
	.seeks = DEFAULT_SEEKS,
	.batch = 0,
};

void kgsl_reclaim_proc_private_init(struct kgsl_process_private *process)
{
	mutex_init(&process->reclaim_lock);
	INIT_WORK(&process->fg_work, kgsl_reclaim_foreground_work);
	set_bit(KGSL_PROC_PINNED_STATE, &process->state);
	set_bit(KGSL_PROC_STATE, &process->state);
	atomic_set(&process->unpinned_page_count, 0);
}

static void kgsl_reclaim_enable(void)
{
	spin_lock(&request_lock);
	WRITE_ONCE(reclaim_running, true);
	if (shrink_pages || !bitmap_empty(manual_pending, RECLAIM_ALL_BUDGETS))
		kgsl_schedule_work(&reclaim_work);
	spin_unlock(&request_lock);
}

int kgsl_reclaim_init(void)
{
	int ret;

	/* Initialize shrinker */
#if (KERNEL_VERSION(6, 0, 0) <= LINUX_VERSION_CODE)
	ret = register_shrinker(&kgsl_reclaim_shrinker, "kgsl_reclaim_shrinker");
#else
	ret = register_shrinker(&kgsl_reclaim_shrinker);
#endif
	if (ret)
		return ret;

	ret = device_create_file(&kgsl_driver.virtdev, &dev_attr_reclaim_all);
	if (ret) {
		unregister_shrinker(&kgsl_reclaim_shrinker);
		return ret;
	}

	mutex_lock(&reclaim_lifecycle_lock);
	spin_lock(&request_lock);
	foreground_enabled = true;
	spin_unlock(&request_lock);
	reclaim_initialized = true;
	if (!reclaim_suspended)
		kgsl_reclaim_enable();
	mutex_unlock(&reclaim_lifecycle_lock);
	return 0;
}

void kgsl_reclaim_resume(void)
{
	mutex_lock(&reclaim_lifecycle_lock);
	reclaim_suspended = false;
	if (reclaim_initialized)
		kgsl_reclaim_enable();
	mutex_unlock(&reclaim_lifecycle_lock);
}

void kgsl_reclaim_suspend(void)
{
	mutex_lock(&reclaim_lifecycle_lock);
	reclaim_suspended = true;
	spin_lock(&request_lock);
	WRITE_ONCE(reclaim_running, false);
	spin_unlock(&request_lock);
	cancel_work_sync(&reclaim_work);
	mutex_unlock(&reclaim_lifecycle_lock);
}

void kgsl_reclaim_close(void)
{
	mutex_lock(&reclaim_lifecycle_lock);
	if (!reclaim_initialized)
		goto unlock;

	spin_lock(&request_lock);
	foreground_enabled = false;
	spin_unlock(&request_lock);

	device_remove_file(&kgsl_driver.virtdev, &dev_attr_reclaim_all);
	unregister_shrinker(&kgsl_reclaim_shrinker);
	/* Finish background reclaim and every admitted per-process restore. */
	flush_workqueue(kgsl_driver.workqueue);
	WRITE_ONCE(reclaim_running, false);
	/* Deferred requests cannot carry over to a different device binding. */
	bitmap_zero(manual_pending, RECLAIM_ALL_BUDGETS);
	memset(manual_count, 0, sizeof(manual_count));
	shrink_pages = 0;
	reclaim_initialized = false;
	reclaim_suspended = false;
unlock:
	mutex_unlock(&reclaim_lifecycle_lock);
}
