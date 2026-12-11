/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (c) 2021, The Linux Foundation. All rights reserved.
 * Copyright (c) 2022-2023, Qualcomm Innovation Center, Inc. All rights reserved.
 */

#ifndef _LINUX_SCHED_WALT_H
#define _LINUX_SCHED_WALT_H

#include <linux/bits.h>
#include <linux/types.h>
#include <linux/spinlock_types.h>
#include <linux/cpumask.h>

enum pause_client {
	PAUSE_CORE_CTL	= 0x01,
	PAUSE_THERMAL	= 0x02,
	PAUSE_HYP	= 0x04,
	PAUSE_SBT	= 0x08,
};

#define NO_BOOST 0
#define FULL_THROTTLE_BOOST 1
#define CONSERVATIVE_BOOST 2
#define RESTRAINED_BOOST 3
#define STORAGE_BOOST 4
#define FULL_THROTTLE_BOOST_DISABLE -1
#define CONSERVATIVE_BOOST_DISABLE -2
#define RESTRAINED_BOOST_DISABLE -3
#define STORAGE_BOOST_DISABLE -4
#define MAX_NUM_BOOST_TYPE (STORAGE_BOOST+1)

#if IS_ENABLED(CONFIG_SCHED_WALT)

#define MAX_CPUS_PER_CLUSTER 6
#define MAX_CLUSTERS 4

struct core_ctl_notif_data {
	unsigned int nr_big;
	unsigned int coloc_load_pct;
	unsigned int ta_util_pct[MAX_CLUSTERS];
	unsigned int cur_cap_pct[MAX_CLUSTERS];
};

enum task_boost_type {
	TASK_BOOST_NONE = 0,
	TASK_BOOST_ON_MID,
	TASK_BOOST_ON_MAX,
	TASK_BOOST_STRICT_MAX,
	TASK_BOOST_END,
};

#define WALT_NR_CPUS 8
#define RAVG_HIST_SIZE 5
/* wts->bucket_bitmask needs to be updated if NUM_BUSY_BUCKETS > 16 */
#define NUM_BUSY_BUCKETS 16
#define NUM_BUSY_BUCKETS_SHIFT 4

struct walt_related_thread_group {
	int			id;
	raw_spinlock_t		lock;
	struct list_head	tasks;
	struct list_head	list;
	bool			skip_min;
	struct rcu_head		rcu;
	u64			last_update;
	u64			downmigrate_ts;
	u64			start_ktime_ts;
};

struct walt_task_struct {
	/*
	 * 'mark_start' marks the beginning of an event (task waking up, task
	 * starting to execute, task being preempted) within a window
	 *
	 * 'sum' represents how runnable a task has been within current
	 * window. It incorporates both running time and wait time and is
	 * frequency scaled.
	 *
	 * 'sum_history' keeps track of history of 'sum' seen over previous
	 * RAVG_HIST_SIZE windows. Windows where task was entirely sleeping are
	 * ignored.
	 *
	 * 'demand' represents maximum sum seen over previous
	 * sysctl_sched_ravg_hist_size windows. 'demand' could drive frequency
	 * demand for tasks.
	 *
	 * 'curr_window_cpu' represents task's contribution to cpu busy time on
	 * various CPUs in the current window
	 *
	 * 'prev_window_cpu' represents task's contribution to cpu busy time on
	 * various CPUs in the previous window
	 *
	 * 'curr_window' represents the sum of all entries in curr_window_cpu
	 *
	 * 'prev_window' represents the sum of all entries in prev_window_cpu
	 *
	 * 'pred_demand_scaled' represents task's current predicted cpu busy time
	 * in terms of 1024 units
	 *
	 * 'busy_buckets' groups historical busy time into different buckets
	 * used for prediction
	 *
	 * 'demand_scaled' represents task's demand scaled to 1024
	 *
	 * 'prev_on_rq' tracks enqueue/dequeue of a task for error conditions
	 * 0 = nothing, 1 = enqueued, 2 = dequeued
	 */
	u32				flags;
	u64				mark_start;
	u64				window_start;
	u32				sum, demand;
	u32				coloc_demand;
	u32				sum_history[RAVG_HIST_SIZE];
	u16				sum_history_util[RAVG_HIST_SIZE];
	u32				curr_window_cpu[WALT_NR_CPUS];
	u32				prev_window_cpu[WALT_NR_CPUS];
	u32				curr_window, prev_window;
	u8				busy_buckets[NUM_BUSY_BUCKETS];
	u16				bucket_bitmask;
	u16				demand_scaled;
	u16				pred_demand_scaled;
	u64				active_time;
	u64				last_win_size;
	int				boost;
	bool				wake_up_idle;
	bool				misfit;
	bool				rtg_high_prio;
	u8				low_latency;
	u64				boost_period;
	u64				boost_expires;
	u64				last_sleep_ts;
	u32				init_load_pct;
	u32				unfilter;
	u64				last_wake_ts;
	u64				last_enqueued_ts;
	struct walt_related_thread_group __rcu	*grp;
	struct list_head		grp_list;
	u64				cpu_cycles;
	bool				iowaited;
	int				prev_on_rq;
	int				prev_on_rq_cpu;
#if IS_ENABLED(CONFIG_MOTO_MUTEX_INHERIT)
	unsigned int			mvp_worker_mask;
#endif
	struct list_head		mvp_list;
	u64				sum_exec_snapshot_for_slice;
	u64				sum_exec_snapshot_for_total;
	u64				total_exec;
	int				mvp_prio;
	int				cidx;
	int				load_boost;
#if IS_ENABLED(CONFIG_MOTO_MUTEX_INHERIT)
	int				mvp_worker_prio;
#endif
	int64_t				boosted_task_load;
	int				prev_cpu;
	int				new_cpu;
	u8				enqueue_after_migration;
	u8				hung_detect_status;
	int				pipeline_cpu;
	cpumask_t			reduce_mask;
	u64				mark_start_birth_ts;
	u8				high_util_history;
};

/*
 * enumeration to set the flags variable
 * each index below represents an offset into
 * wts->flags
 */
enum walt_flags {
	WALT_INIT,
	WALT_MVP_RUNTIME_STARTED,
	WALT_MVP_YIELDED,
	WALT_MVP_BUDGET_EXHAUSTED,
	MAX_WALT_FLAGS
};

#define wts_to_ts(wts) ({ \
		void *__mptr = (void *)(wts); \
		((struct task_struct *)(__mptr - \
			offsetof(struct task_struct, android_vendor_data1))); })

static inline bool sched_get_wake_up_idle(struct task_struct *p)
{
	struct walt_task_struct *wts = (struct walt_task_struct *) p->android_vendor_data1;

	return wts->wake_up_idle;
}

static inline int sched_set_wake_up_idle(struct task_struct *p, bool wake_up_idle)
{
	struct walt_task_struct *wts = (struct walt_task_struct *) p->android_vendor_data1;

	wts->wake_up_idle = wake_up_idle;
	return 0;
}

static inline void set_wake_up_idle(bool wake_up_idle)
{
	struct walt_task_struct *wts = (struct walt_task_struct *) current->android_vendor_data1;

	wts->wake_up_idle = wake_up_idle;
}

extern int sched_lpm_disallowed_time(int cpu, u64 *timeout);
extern int set_task_boost(int boost, u64 period);

#if IS_ENABLED(CONFIG_SCHED_MOTO_UNFAIR)
struct rq;
struct task_struct;
struct binder_transaction;
struct uclamp_se;
enum uclamp_id;

/* Mask validation and transition callbacks may sleep. */
struct msched_ops {
	int (*task_get_mvp_prio)(struct task_struct *p, bool with_inherit);
	unsigned int (*task_get_mvp_limit)(struct task_struct *p, int mvp_prio);
	void (*binder_inherit_ux_type)(struct binder_transaction *t,
				      struct task_struct *task);
	void (*binder_clear_inherited_ux_type)(struct binder_transaction *t,
					      struct task_struct *task);
	void (*binder_ux_type_set)(struct task_struct *task);
	void (*queue_ux_task)(struct rq *rq, struct task_struct *task, int enqueue);
	void (*rtmutex_prepare_setprio)(struct task_struct *p, struct task_struct *donor);
	void (*uclamp_eff_get)(struct task_struct *p, enum uclamp_id id,
			       struct uclamp_se *limit, struct uclamp_se *effective, int *ret);
	void (*sched_fork_init)(struct task_struct *p);
	int (*validate_mask)(int mask);
	void (*mask_changed)(int old_mask, int new_mask);
#if IS_ENABLED(CONFIG_MOTO_MUTEX_INHERIT)
	int (*task_get_mvp_prio_with_worker)(struct task_struct *p, int *worker_prio,
					     bool reuse_worker_prio, bool with_mutex, bool quiet);
	void (*mutex_mask_begin)(void);
	void (*mutex_mask_finish)(int old_mask, int mask);
#endif
};

void sched_moto_reinc_uclamp(struct rq *rq, struct task_struct *p);

/*
 * Register immutable ops from process context before enabling. The provider
 * must keep them alive until disabling and successful unregistration.
 * Changing the enable mask can return -EBUSY while MVP queues are populated.
 */
int set_moto_sched_ops(const struct msched_ops *ops);
int set_moto_sched_enabled(int mask);
int get_moto_sched_enabled(void);
bool walt_moto_uclamp_ready(void);
#define MOTO_SCHED_LOCK_MASK	BIT(2)
#if IS_ENABLED(CONFIG_MOTO_MUTEX_INHERIT)
void walt_refresh_inherited_mvp(struct rq *rq, struct task_struct *p,
				u8 *applied_rank, u8 new_rank);
#endif
#endif

struct notifier_block;
extern void core_ctl_notifier_register(struct notifier_block *n);
extern void core_ctl_notifier_unregister(struct notifier_block *n);
extern int core_ctl_set_boost(bool boost);
extern int walt_set_cpus_taken(struct cpumask *set);
extern int walt_unset_cpus_taken(struct cpumask *unset);
extern cpumask_t walt_get_cpus_taken(void);
extern int walt_get_cpus_in_state1(struct cpumask *cpus);

extern int walt_pause_cpus(struct cpumask *cpus, enum pause_client client);
extern int walt_resume_cpus(struct cpumask *cpus, enum pause_client client);
extern int walt_partial_pause_cpus(struct cpumask *cpus, enum pause_client client);
extern int walt_partial_resume_cpus(struct cpumask *cpus, enum pause_client client);
extern int sched_set_boost(int type);
#else
static inline int sched_lpm_disallowed_time(int cpu, u64 *timeout)
{
	return INT_MAX;
}
static inline int set_task_boost(int boost, u64 period)
{
	return 0;
}

static inline bool sched_get_wake_up_idle(struct task_struct *p)
{
	return false;
}

static inline int sched_set_wake_up_idle(struct task_struct *p, bool wake_up_idle)
{
	return 0;
}

static inline void set_wake_up_idle(bool wake_up_idle)
{
}

static inline int core_ctl_set_boost(bool boost)
{
	return 0;
}

static inline void core_ctl_notifier_register(struct notifier_block *n)
{
}

static inline void core_ctl_notifier_unregister(struct notifier_block *n)
{
}

static inline int walt_pause_cpus(struct cpumask *cpus, enum pause_client client)
{
	return 0;
}
static inline int walt_resume_cpus(struct cpumask *cpus, enum pause_client client)
{
	return 0;
}

inline int walt_partial_pause_cpus(struct cpumask *cpus, enum pause_client client)
{
	return 0;
}
inline int walt_partial_resume_cpus(struct cpumask *cpus, enum pause_client client)
{
	return 0;
}

static inline void walt_set_cpus_taken(struct cpumask *set)
{
}

static inline void walt_unset_cpus_taken(struct cpumask *unset)
{
}

static inline cpumask_t walt_get_cpus_taken(void)
{
	cpumask_t t = { CPU_BITS_NONE };
	return t;
}

static inline int sched_set_boost(int type)
{
	return -EINVAL;
}
#endif

#endif /* _LINUX_SCHED_WALT_H */
