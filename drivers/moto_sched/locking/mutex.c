// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2024 Moto. All rights reserved.
 */

#include <linux/mutex.h>
#include <linux/sched/task.h>
#include <trace/hooks/dtask.h>
#include <linux/stacktrace.h>

#include "../msched_common.h"
#include "locking_main.h"

#define MUTEX_FLAGS		0x07
static inline struct task_struct *__mutex_owner(struct mutex *lock)
{
	return (struct task_struct *)(atomic_long_read(&lock->owner) & ~MUTEX_FLAGS);
}

static void android_vh_mutex_wait_start_handler(void *unused, struct mutex *lock)
{
	struct task_struct *owner_ts = NULL;
	bool boost = false;

	if (unlikely(!locking_opt_enable() || !lock)) {
		return;
	}

	if ((current->prio >= 100) && (!current_is_important_ux())) {
		return;
	}

	rcu_read_lock();
	owner_ts = __mutex_owner(lock);
	if (owner_ts && !refcount_inc_not_zero(&owner_ts->usage))
		owner_ts = NULL;
	rcu_read_unlock();
	if (!owner_ts) {
		cond_trace_printk(unlikely(is_debuggable(DEBUG_BASE)),
				"mutex owner not found!!! =%d\n", current->pid);
		return;
	}

	boost = lock_inherit_ux_type(owner_ts, current, "mutex_wait");

	if (boost && (__mutex_owner(lock) != owner_ts)) {
		cond_trace_printk(unlikely(is_debuggable(DEBUG_BASE)),
			"mutex owner has been changed owner=%p(%p)\n", __mutex_owner(lock), owner_ts);
		lock_clear_inherited_ux_type(owner_ts, "mutex_wait");
	}
	put_task_struct(owner_ts);
}

void android_vh_mutex_unlock_slowpath_handler(void *unused, struct mutex *lock)
{
	if (unlikely(!locking_opt_enable()))
		return;

	lock_clear_inherited_ux_type(current, "mutex_wait_finish");
}

int register_mutex_vendor_hooks(void)
{
	int ret;

	ret = register_trace_android_vh_mutex_wait_start(android_vh_mutex_wait_start_handler, NULL);
	if (ret)
		return ret;
	ret = register_trace_android_vh_mutex_unlock_slowpath(android_vh_mutex_unlock_slowpath_handler, NULL);
	if (ret)
		goto err_wait;
	return 0;

err_wait:
	unregister_trace_android_vh_mutex_wait_start(android_vh_mutex_wait_start_handler, NULL);
	tracepoint_synchronize_unregister();
	return ret;
}

void unregister_mutex_vendor_hooks(void)
{
	unregister_trace_android_vh_mutex_unlock_slowpath(android_vh_mutex_unlock_slowpath_handler, NULL);
	unregister_trace_android_vh_mutex_wait_start(android_vh_mutex_wait_start_handler, NULL);
}
