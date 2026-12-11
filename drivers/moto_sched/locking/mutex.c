// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2024 Moto. All rights reserved.
 */

#include <linux/list.h>
#include <linux/llist.h>
#include <linux/mutex.h>
#include <linux/rbtree.h>
#include <linux/rcupdate.h>
#include <linux/refcount.h>
#include <linux/sched/cputime.h>
#include <linux/sched/task.h>
#include <linux/slab.h>
#include <linux/workqueue.h>
#include <kernel/sched/sched.h>
#include <trace/hooks/dtask.h>

#include "../msched_common.h"
#include "locking_main.h"

#define MOTO_MUTEX_WAIT_MAX	4096
#define MOTO_MUTEX_TASK_MAX	(2 * MOTO_MUTEX_WAIT_MAX + 16)
#define MOTO_MUTEX_RANKS	(UX_PRIO_HIGHEST - UX_PRIO_OTHER + 1)
#define MOTO_MUTEX_REFRESH_BATCH	16

struct moto_mutex_bin {
	u64 present;
	u16 count[MOTO_MUTEX_RANKS];
};

struct moto_mutex_state;

struct moto_mutex_task {
	struct rb_node node;
	struct task_struct *task;
	struct moto_mutex_state *waiting;
	struct llist_node free;
	struct rcu_head rcu;
	struct list_head refresh;
	u64 generation;
	refcount_t refs;
	u16 owned;
	bool propagate;
	bool refreshing;
	u8 vote[UX_DEPTH_MAX];
	struct moto_mutex_bin incoming[UX_DEPTH_MAX];
};

struct moto_mutex_state {
	struct rb_node node;
	struct mutex *key; /* Opaque identity. */
	struct moto_mutex_task *owner;
	struct llist_node free;
	u16 waiters;
	struct moto_mutex_bin incoming[UX_DEPTH_MAX];
};

/* A topology change modifies the inputs of at most two owners. */
struct moto_mutex_updates {
	struct moto_mutex_task *tasks[2 * UX_DEPTH_MAX];
	unsigned int count;
};

static struct rb_root mutex_tasks = RB_ROOT;
static struct rb_root mutex_waits = RB_ROOT;
static struct moto_mutex_task *task_pool;
static struct moto_mutex_state *mutex_pool;
static struct workqueue_struct *refresh_wq;
static LIST_HEAD(refresh_tasks);
static struct work_struct refresh_work;
static bool refresh_armed;
static bool refresh_paused;
static int donor_mask;
static u64 donor_generation;
static LLIST_HEAD(free_tasks);
static LLIST_HEAD(free_mutexes);
static unsigned int tracked_waiters;
/* Serialize proc policy writes with WALT mask transactions. */
static DEFINE_MUTEX(mutex_policy_lock);
/* Process context only: core wait_lock -> donation_lock, without rq locking. */
static DEFINE_RAW_SPINLOCK(donation_lock);
/* RCU returns task records from softirq context, without donation_lock. */
static DEFINE_RAW_SPINLOCK(pool_lock);

static void moto_mutex_pool_put(struct llist_head *pool, struct llist_node *entry)
{
	unsigned long flags;

	raw_spin_lock_irqsave(&pool_lock, flags);
	__llist_add(entry, pool);
	raw_spin_unlock_irqrestore(&pool_lock, flags);
}

static struct llist_node *moto_mutex_pool_get(struct llist_head *pool)
{
	struct llist_node *entry;
	unsigned long flags;

	raw_spin_lock_irqsave(&pool_lock, flags);
	entry = pool->first;
	if (entry)
		pool->first = entry->next;
	raw_spin_unlock_irqrestore(&pool_lock, flags);
	return entry;
}

static void moto_mutex_task_free(struct rcu_head *rcu)
{
	struct moto_mutex_task *entry = container_of(rcu, struct moto_mutex_task, rcu);

	put_task_struct(entry->task);
	moto_mutex_pool_put(&free_tasks, &entry->free);
}

static void moto_mutex_task_put(struct moto_mutex_task *entry)
{
	if (refcount_dec_and_test(&entry->refs))
		call_rcu(&entry->rcu, moto_mutex_task_free);
}

static struct moto_mutex_task *moto_mutex_task_lookup(struct task_struct *task, bool create)
{
	struct rb_node **link = &mutex_tasks.rb_node, *parent = NULL;
	struct moto_mutex_task *entry;
	struct llist_node *free;
	unsigned long key = (unsigned long)task;

	while (*link) {
		parent = *link;
		entry = rb_entry(parent, struct moto_mutex_task, node);
		if (key == (unsigned long)entry->task)
			return entry;
		link = key < (unsigned long)entry->task ? &parent->rb_left : &parent->rb_right;
	}

	if (!create)
		return NULL;
	free = moto_mutex_pool_get(&free_tasks);
	if (!free)
		return NULL;

	entry = llist_entry(free, struct moto_mutex_task, free);
	memset(entry, 0, sizeof(*entry));
	entry->task = get_task_struct(task);
	INIT_LIST_HEAD(&entry->refresh);
	refcount_set(&entry->refs, 1);
	rb_link_node(&entry->node, parent, link);
	rb_insert_color(&entry->node, &mutex_tasks);
	return entry;
}

static void moto_mutex_task_prune(struct moto_mutex_task *entry)
{
	if (entry && !entry->waiting && !entry->owned &&
	    list_empty(&entry->refresh) && !entry->refreshing) {
		rb_erase(&entry->node, &mutex_tasks);
		moto_mutex_task_put(entry);
	}
}

static struct moto_mutex_state *moto_mutex_lookup(struct mutex *lock, bool create)
{
	struct rb_node **link = &mutex_waits.rb_node, *parent = NULL;
	struct moto_mutex_state *state;
	struct llist_node *free;
	unsigned long key = (unsigned long)lock;

	while (*link) {
		parent = *link;
		state = rb_entry(parent, struct moto_mutex_state, node);
		if (key == (unsigned long)state->key)
			return state;
		link = key < (unsigned long)state->key ? &parent->rb_left : &parent->rb_right;
	}

	if (!create)
		return NULL;
	free = moto_mutex_pool_get(&free_mutexes);
	if (!free)
		return NULL;

	state = llist_entry(free, struct moto_mutex_state, free);
	memset(state, 0, sizeof(*state));
	state->key = lock;
	rb_link_node(&state->node, parent, link);
	rb_insert_color(&state->node, &mutex_waits);
	return state;
}

static u8 moto_mutex_max(const struct moto_mutex_bin *bin, u8 exclude)
{
	u64 present = bin->present;

	if (exclude && bin->count[exclude - UX_PRIO_OTHER] == 1)
		present &= ~BIT_ULL(exclude - UX_PRIO_OTHER);
	return present ? UX_PRIO_OTHER - 1 + fls64(present) : 0;
}

static void moto_mutex_replace(struct moto_mutex_bin *bin, u8 old, u8 new)
{
	if (old == new)
		return;

	if (old && !--bin->count[old - UX_PRIO_OTHER])
		bin->present &= ~BIT_ULL(old - UX_PRIO_OTHER);
	if (new && ++bin->count[new - UX_PRIO_OTHER] == 1)
		bin->present |= BIT_ULL(new - UX_PRIO_OTHER);
}

static void moto_mutex_replace_vote(struct moto_mutex_state *state, unsigned int depth,
				    u8 old, u8 new)
{
	struct moto_mutex_bin *bin = &state->incoming[depth];
	u8 previous = moto_mutex_max(bin, 0);

	moto_mutex_replace(bin, old, new);
	if (state->owner)
		moto_mutex_replace(&state->owner->incoming[depth], previous,
				   moto_mutex_max(bin, 0));
}

static void moto_mutex_set_vote(struct moto_mutex_task *entry, unsigned int depth, u8 rank)
{
	if (entry->waiting && entry->waiting->owner != entry)
		moto_mutex_replace_vote(entry->waiting, depth, entry->vote[depth], rank);
	entry->vote[depth] = rank;
}

static void moto_mutex_set_owner(struct moto_mutex_state *state, struct moto_mutex_task *owner)
{
	struct moto_mutex_task *previous = state->owner;
	unsigned int depth;

	if (previous == owner)
		return;

	state->owner = NULL;
	if (previous)
		previous->owned--;
	if (owner)
		owner->owned++;

	for (depth = 0; depth < UX_DEPTH_MAX; depth++) {
		struct moto_mutex_bin *bin = &state->incoming[depth];

		if (previous) {
			moto_mutex_replace(&previous->incoming[depth], moto_mutex_max(bin, 0), 0);
			if (previous->waiting == state)
				moto_mutex_replace(bin, 0, previous->vote[depth]);
		}

		if (owner) {
			/* The handoff recipient must never donate to itself. */
			if (owner->waiting == state)
				moto_mutex_replace(bin, owner->vote[depth], 0);
			moto_mutex_replace(&owner->incoming[depth], 0, moto_mutex_max(bin, 0));
		}
	}
	state->owner = owner;
}

static struct moto_mutex_task *moto_mutex_next(struct moto_mutex_task *entry)
{
	struct moto_mutex_task *owner = entry->waiting ? entry->waiting->owner : NULL;

	return owner != entry ? owner : NULL;
}

static void moto_mutex_add_chain(struct moto_mutex_updates *updates, struct moto_mutex_task *entry)
{
	unsigned int depth;

	for (depth = 0; entry && depth < UX_DEPTH_MAX; depth++) {
		unsigned int i;

		for (i = 0; i < updates->count; i++)
			if (updates->tasks[i] == entry)
				break;
		if (i == updates->count)
			updates->tasks[updates->count++] = entry;
		entry = moto_mutex_next(entry);
	}
}

/*
 * Histograms count walks. A walk can revisit a task within the hop limit
 * only if the destination is on a short cycle: every task has one successor.
 * On that cycle, exclude each internal predecessor from both aggregation levels,
 * then consider only the simple paths from remaining inputs and native ranks.
 */
static u8 moto_mutex_rank(struct moto_mutex_task *entry)
{
	struct moto_mutex_task *cycle[UX_DEPTH_MAX];
	struct moto_mutex_task *next = entry;
	unsigned int len, depth, distance;
	u8 rank = 0;

	for (len = 0; next && len < UX_DEPTH_MAX; len++) {
		cycle[len] = next;
		next = moto_mutex_next(next);
		if (next == entry)
			break;
	}

	if (next != entry) {
		for (depth = 0; depth < UX_DEPTH_MAX; depth++)
			rank = max(rank, moto_mutex_max(&entry->incoming[depth], 0));
		return rank;
	}

	for (distance = 0; distance <= len; distance++) {
		unsigned int i = distance ? len + 1 - distance : 0;
		struct moto_mutex_task *task = cycle[i];
		struct moto_mutex_task *pred = cycle[i ? i - 1 : len];

		if (distance) {
			rank = max(rank, task->vote[0]);
			if (!task->propagate)
				break;
		}

		for (depth = 0; depth + distance < UX_DEPTH_MAX; depth++) {
			struct moto_mutex_bin *bin = &pred->waiting->incoming[depth];
			u8 lock_rank = moto_mutex_max(bin, 0);

			rank = max(rank, moto_mutex_max(bin, pred->vote[depth]));
			rank = max(rank, moto_mutex_max(&task->incoming[depth], lock_rank));
		}
	}
	return rank;
}

static void moto_mutex_update(struct moto_mutex_updates *updates,
			      struct moto_mutex_task *old, struct moto_mutex_task *owner)
{
	unsigned int depth, i;

	moto_mutex_add_chain(updates, old);
	if (owner != old)
		moto_mutex_add_chain(updates, owner);

	/* Each level reads only the preceding level, even when the graph cycles. */
	for (depth = 1; depth < UX_DEPTH_MAX; depth++) {
		for (i = 0; i < updates->count; i++) {
			struct moto_mutex_task *entry = updates->tasks[i];

			if (entry->waiting && entry->propagate)
				moto_mutex_set_vote(entry, depth,
						    moto_mutex_max(&entry->incoming[depth - 1], 0));
		}
	}

	for (i = 0; i < updates->count; i++) {
		struct moto_mutex_task *entry = updates->tasks[i];
		struct moto_task_struct *mts = get_moto_task_struct(entry->task);
		u8 rank = moto_mutex_rank(entry);

		if (mts->mutex_mvp_pending != rank) {
			WRITE_ONCE(mts->mutex_mvp_pending, rank);
			entry->generation++;
			if (list_empty(&entry->refresh) && !entry->refreshing) {
				refcount_inc(&entry->refs);
				list_add_tail(&entry->refresh, &refresh_tasks);
			}
		}
	}
}

static bool moto_mutex_policy_current(void)
{
	int mask = get_moto_sched_enabled();

	/* A published mask change invalidates the entire previous graph. */
	return (mask & MOTO_SCHED_LOCK_MASK) && mask == smp_load_acquire(&donor_mask);
}

int moto_mutex_mvp_prio(struct task_struct *task)
{
	if (!moto_mutex_policy_current())
		return 0;

	return READ_ONCE(get_moto_task_struct(task)->mutex_mvp_prio);
}

static void moto_mutex_refresh(struct moto_mutex_task *entry)
{
	struct task_struct *task = entry->task;
	struct moto_task_struct *mts = get_moto_task_struct(task);
	struct rq_flags flags;
	struct rq *rq = task_rq_lock(task, &flags);
	u8 rank = moto_mutex_policy_current() ? READ_ONCE(mts->mutex_mvp_pending) : 0;

	/* The task may have migrated or received a newer rank since it was queued. */
	if (rank != mts->mutex_mvp_prio)
		walt_refresh_inherited_mvp(rq, task, &mts->mutex_mvp_prio, rank);
	task_rq_unlock(rq, task, &flags);
}

static void moto_mutex_refresh_work(struct work_struct *work)
{
	unsigned int i;
	bool again;

	for (i = 0; i < MOTO_MUTEX_REFRESH_BATCH; i++) {
		struct moto_mutex_task *entry;
		u64 generation;
		bool retry;

		raw_spin_lock(&donation_lock);
		if (refresh_paused || list_empty(&refresh_tasks)) {
			raw_spin_unlock(&donation_lock);
			break;
		}

		entry = list_first_entry(&refresh_tasks, struct moto_mutex_task, refresh);
		list_del_init(&entry->refresh);
		entry->refreshing = true;
		generation = entry->generation;
		raw_spin_unlock(&donation_lock);

		moto_mutex_refresh(entry);

		raw_spin_lock(&donation_lock);
		entry->refreshing = false;
		retry = generation != entry->generation;
		if (retry)
			list_add_tail(&entry->refresh, &refresh_tasks);
		else
			moto_mutex_task_prune(entry);
		raw_spin_unlock(&donation_lock);

		if (!retry)
			moto_mutex_task_put(entry);
	}

	/* The same lock serializes disarming with publication and subsequent kicks. */
	raw_spin_lock(&donation_lock);
	again = !refresh_paused && !list_empty(&refresh_tasks);
	if (!again)
		refresh_armed = false;
	raw_spin_unlock(&donation_lock);

	if (again)
		queue_work(refresh_wq, &refresh_work);
}

static void moto_mutex_kick(void *unused, struct task_struct *task)
{
	bool queue = false;

	if (!moto_mutex_policy_current())
		return;

	raw_spin_lock(&donation_lock);
	if (moto_mutex_policy_current() && !refresh_paused &&
	    !refresh_armed && !list_empty(&refresh_tasks)) {
		refresh_armed = true;
		queue = true;
	}
	raw_spin_unlock(&donation_lock);

	if (queue)
		queue_work(refresh_wq, &refresh_work);
}

static void moto_mutex_lifecycle(void *unused, struct mutex *lock,
				 enum mutex_lifecycle_event event,
				 struct task_struct *task, struct task_struct *owner)
{
	struct moto_mutex_updates updates = {};
	struct moto_mutex_task *waiter = NULL, *old_owner = NULL, *new_owner = NULL;
	struct moto_mutex_state *state;
	bool changed = false, propagate = false;
	u64 generation = 0;
	u8 prio = 0;
	unsigned int i;

	if (!moto_mutex_policy_current())
		return;
	if (event == MUTEX_LIFECYCLE_WAIT) {
		/* Read the policy published before this generation was opened. */
		generation = smp_load_acquire(&donor_generation);
		if (READ_ONCE(refresh_paused))
			return;
		prio = moto_mutex_donor_prio(task, &propagate);
	}

	raw_spin_lock(&donation_lock);
	if (!moto_mutex_policy_current())
		goto unlock;

	state = moto_mutex_lookup(lock, false);
	if (state)
		old_owner = state->owner;

	switch (event) {
	case MUTEX_LIFECYCLE_WAIT:
		if (refresh_paused || generation != donor_generation ||
		    tracked_waiters == MOTO_MUTEX_WAIT_MAX)
			break;
		waiter = moto_mutex_task_lookup(task, true);
		if (!waiter || waiter->waiting)
			break;
		if (!state)
			state = moto_mutex_lookup(lock, true);
		if (!state)
			break;
		waiter->waiting = state;
		waiter->propagate = propagate;
		state->waiters++;
		tracked_waiters++;
		moto_mutex_set_vote(waiter, 0, prio);
		if (propagate) {
			for (i = 1; i < UX_DEPTH_MAX; i++)
				moto_mutex_set_vote(waiter, i,
						    moto_mutex_max(&waiter->incoming[i - 1], 0));
		}
		if (owner != (old_owner ? old_owner->task : NULL)) {
			new_owner = owner ? moto_mutex_task_lookup(owner, true) : NULL;
			moto_mutex_set_owner(state, new_owner);
		}
		changed = true;
		break;
	case MUTEX_LIFECYCLE_WAIT_ACQUIRED:
	case MUTEX_LIFECYCLE_WAIT_CANCEL:
		if (!state)
			break;
		waiter = moto_mutex_task_lookup(task, false);
		if (!waiter || waiter->waiting != state)
			break;
		for (i = 0; i < UX_DEPTH_MAX; i++)
			moto_mutex_set_vote(waiter, i, 0);
		waiter->waiting = NULL;
		tracked_waiters--;
		changed = true;
		if (!--state->waiters) {
			moto_mutex_set_owner(state, NULL);
			rb_erase(&state->node, &mutex_waits);
			moto_mutex_pool_put(&free_mutexes, &state->free);
			state = NULL;
		}
		break;
	case MUTEX_LIFECYCLE_ACQUIRE:
	case MUTEX_LIFECYCLE_STEAL:
	case MUTEX_LIFECYCLE_RELEASE:
	case MUTEX_LIFECYCLE_HANDOFF:
	case MUTEX_LIFECYCLE_PICKUP:
		if (state && owner != (old_owner ? old_owner->task : NULL)) {
			new_owner = owner ? moto_mutex_task_lookup(owner, true) : NULL;
			moto_mutex_set_owner(state, new_owner);
			changed = true;
		}
		break;
	}

	if (state)
		new_owner = state->owner;
	if (changed)
		moto_mutex_update(&updates, old_owner, new_owner);
	if (old_owner != new_owner)
		moto_mutex_task_prune(old_owner);
	if (waiter != old_owner && waiter != new_owner)
		moto_mutex_task_prune(waiter);
unlock:
	raw_spin_unlock(&donation_lock);
}

static void moto_mutex_clear_donations(void)
{
	struct rb_root states, tasks;
	struct rb_node *node;
	struct moto_mutex_task *entry, *next;
	LIST_HEAD(canceled);

	/* Drain kicks that armed refresh before the gate closed. */
	synchronize_rcu();
	cancel_work_sync(&refresh_work);

	raw_spin_lock(&donation_lock);
	list_splice_init(&refresh_tasks, &canceled);
	refresh_armed = false;
	states = mutex_waits;
	tasks = mutex_tasks;
	mutex_waits = RB_ROOT;
	mutex_tasks = RB_ROOT;
	tracked_waiters = 0;
	raw_spin_unlock(&donation_lock);

	list_for_each_entry_safe(entry, next, &canceled, refresh) {
		list_del_init(&entry->refresh);
		moto_mutex_task_put(entry);
	}
	while ((node = rb_first(&states))) {
		struct moto_mutex_state *state = rb_entry(node, struct moto_mutex_state, node);

		rb_erase(node, &states);
		moto_mutex_pool_put(&free_mutexes, &state->free);
	}
	while ((node = rb_first(&tasks))) {
		entry = rb_entry(node, struct moto_mutex_task, node);
		rb_erase(node, &tasks);
		WRITE_ONCE(get_moto_task_struct(entry->task)->mutex_mvp_pending, 0);
		moto_mutex_refresh(entry);
		moto_mutex_task_put(entry);
		cond_resched();
	}
}

static void moto_mutex_quiesce(void)
{
	/* Existing waiters can still depart until the graph is detached. */
	raw_spin_lock(&donation_lock);
	WRITE_ONCE(refresh_paused, true);
	raw_spin_unlock(&donation_lock);

	moto_mutex_clear_donations();
}

static void moto_mutex_publish_policy(int mask)
{
	raw_spin_lock(&donation_lock);
	/* Publish the cleared ranks before readers accept the new donor policy. */
	smp_store_release(&donor_mask, mask);
	/* Publish policy inputs before a waiter can sample the new generation. */
	smp_store_release(&donor_generation, donor_generation + 1);
	WRITE_ONCE(refresh_paused, false);
	raw_spin_unlock(&donation_lock);
}

void moto_mutex_mask_begin(void)
{
	mutex_lock(&mutex_policy_lock);
}

void moto_mutex_mask_finish(int old_mask, int mask)
{
	if (old_mask != mask) {
		if (old_mask & MOTO_SCHED_LOCK_MASK)
			moto_mutex_quiesce();
		moto_mutex_publish_policy(mask);
	}
	mutex_unlock(&mutex_policy_lock);
}

void moto_mutex_set_scene(int scene)
{
	mutex_lock(&mutex_policy_lock);
	if (READ_ONCE(moto_sched_scene) != scene) {
		int mask = get_moto_sched_enabled();

		if (mask & MOTO_SCHED_LOCK_MASK)
			moto_mutex_quiesce();
		WRITE_ONCE(moto_sched_scene, scene);
		if (mask & MOTO_SCHED_LOCK_MASK)
			moto_mutex_publish_policy(mask);
	}
	mutex_unlock(&mutex_policy_lock);
}

void moto_mutex_set_boost_pid(int pid)
{
	mutex_lock(&mutex_policy_lock);
	if (atomic_read(&global_boost_pid) != pid) {
		int mask = get_moto_sched_enabled();

		if (mask & MOTO_SCHED_LOCK_MASK)
			moto_mutex_quiesce();
		atomic_set(&global_boost_pid, pid);
		if (mask & MOTO_SCHED_LOCK_MASK)
			moto_mutex_publish_policy(mask);
	}
	mutex_unlock(&mutex_policy_lock);
}

int register_mutex_vendor_hooks(void)
{
	unsigned int i;
	int ret = -ENOMEM;

	BUILD_BUG_ON(MOTO_MUTEX_RANKS > 64 || MOTO_MUTEX_WAIT_MAX > U16_MAX);

	task_pool = kvcalloc(MOTO_MUTEX_TASK_MAX, sizeof(*task_pool), GFP_KERNEL);
	mutex_pool = kvcalloc(MOTO_MUTEX_WAIT_MAX, sizeof(*mutex_pool), GFP_KERNEL);
	if (!task_pool || !mutex_pool)
		goto free_pools;

	init_llist_head(&free_tasks);
	init_llist_head(&free_mutexes);
	for (i = 0; i < MOTO_MUTEX_TASK_MAX; i++)
		__llist_add(&task_pool[i].free, &free_tasks);
	for (i = 0; i < MOTO_MUTEX_WAIT_MAX; i++)
		__llist_add(&mutex_pool[i].free, &free_mutexes);

	refresh_wq = alloc_workqueue("moto_mutex_refresh", WQ_UNBOUND | WQ_HIGHPRI, 1);
	if (!refresh_wq)
		goto free_pools;
	INIT_WORK(&refresh_work, moto_mutex_refresh_work);

	ret = register_trace_android_vh_mutex_lifecycle_kick(moto_mutex_kick, NULL);
	if (ret)
		goto destroy_wq;
	ret = register_trace_android_vh_mutex_lifecycle(moto_mutex_lifecycle, NULL);
	if (!ret)
		return 0;

	unregister_trace_android_vh_mutex_lifecycle_kick(moto_mutex_kick, NULL);
	tracepoint_synchronize_unregister();
destroy_wq:
	destroy_workqueue(refresh_wq);
free_pools:
	kvfree(mutex_pool);
	kvfree(task_pool);
	return ret;
}

void unregister_mutex_vendor_hooks(void)
{
	unregister_trace_android_vh_mutex_lifecycle(moto_mutex_lifecycle, NULL);
	unregister_trace_android_vh_mutex_lifecycle_kick(moto_mutex_kick, NULL);
	tracepoint_synchronize_unregister();
	moto_mutex_quiesce();
	destroy_workqueue(refresh_wq);
	rcu_barrier();
	kvfree(mutex_pool);
	kvfree(task_pool);
}
