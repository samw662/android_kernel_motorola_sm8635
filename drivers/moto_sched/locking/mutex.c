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
#include <trace/hooks/rwsem.h>

#include "../msched_common.h"
#include "locking_main.h"

#define MOTO_MUTEX_WAIT_MAX	4096
#define MOTO_MUTEX_TASK_MAX	(2 * MOTO_MUTEX_WAIT_MAX + 16)
#define MOTO_DONATION_DOMAINS	(1 + IS_ENABLED(CONFIG_MOTO_RWSEM_INHERIT))
#define MOTO_MUTEX_RANKS	(UX_PRIO_HIGHEST - UX_PRIO_OTHER + 1)
#define MOTO_MUTEX_REFRESH_BATCH	16

struct moto_mutex_bin {
	u64 present;
	u16 count[MOTO_MUTEX_RANKS];
};

enum donation_lock_type {
	DONATION_MUTEX,
	DONATION_RWSEM,
};

enum donation_event {
	DONATION_WAIT,
	DONATION_REMOVE,
	DONATION_SET_OWNER,
	DONATION_GRANT_WRITER,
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
#ifdef CONFIG_MOTO_RWSEM_INHERIT
	/* Cache this domain's vote for publication with the peer domain. */
	u8 rank;
	u8 domain;
#endif
	u8 vote[UX_DEPTH_MAX];
	struct moto_mutex_bin incoming[];
};

struct moto_mutex_state {
	struct rb_node node;
	const void *key; /* Compared only within the same lock type. */
	enum donation_lock_type type;
	struct moto_mutex_task *owner;
	struct llist_node free;
	u16 waiters;
#ifdef CONFIG_MOTO_RWSEM_INHERIT
	bool sync_pending;
	refcount_t refs;
	struct rcu_head sync_rcu;
#endif
	struct moto_mutex_bin incoming[];
};

/* A topology change modifies the inputs of at most two owners. */
struct moto_mutex_updates {
	struct moto_mutex_task *tasks[2 * UX_DEPTH_MAX];
	unsigned int count;
};

struct donation_pool {
	struct rb_root tasks;
	struct rb_root locks;
	void *task_pool;
	void *lock_pool;
	size_t task_bytes;
	size_t lock_bytes;
	struct llist_head free_tasks;
	struct llist_head free_locks;
	unsigned int waiters;
};

/* A task present in both domains uses one slot in each. Only ranks cross domains. */
static struct donation_pool pools[MOTO_DONATION_DOMAINS];
#ifdef CONFIG_MOTO_RWSEM_INHERIT
static bool rwsem_sync_closed;
#endif
static struct workqueue_struct *refresh_wq;
static LIST_HEAD(refresh_tasks);
static struct work_struct refresh_work;
static bool refresh_armed;
static bool refresh_paused;
static int donor_mask;
static u64 donor_generation;
/* Serialize proc policy writes with WALT mask transactions. */
static DEFINE_MUTEX(mutex_policy_lock);
/* Core wait_lock -> donation_lock. Reader grant callbacks can run with IRQs off. */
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

static enum donation_lock_type task_domain(const struct moto_mutex_task *entry)
{
#ifdef CONFIG_MOTO_RWSEM_INHERIT
	return entry->domain;
#else
	return DONATION_MUTEX;
#endif
}

static void moto_mutex_task_free(struct rcu_head *rcu)
{
	struct moto_mutex_task *entry = container_of(rcu, struct moto_mutex_task, rcu);

	put_task_struct(entry->task);
	moto_mutex_pool_put(&pools[task_domain(entry)].free_tasks, &entry->free);
}

static void moto_mutex_task_put(struct moto_mutex_task *entry)
{
	if (refcount_dec_and_test(&entry->refs))
		call_rcu(&entry->rcu, moto_mutex_task_free);
}

static struct moto_mutex_task *
moto_mutex_task_lookup(struct task_struct *task, enum donation_lock_type type, bool create)
{
	struct rb_node **link = &pools[type].tasks.rb_node, *parent = NULL;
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
	free = moto_mutex_pool_get(&pools[type].free_tasks);
	if (!free)
		return NULL;

	entry = llist_entry(free, struct moto_mutex_task, free);
	memset(entry, 0, pools[type].task_bytes);
	if (!refcount_inc_not_zero(&task->usage)) {
		moto_mutex_pool_put(&pools[type].free_tasks, &entry->free);
		return NULL;
	}
#ifdef CONFIG_MOTO_RWSEM_INHERIT
	entry->domain = type;
#endif
	entry->task = task;
	INIT_LIST_HEAD(&entry->refresh);
	refcount_set(&entry->refs, 1);
	rb_link_node(&entry->node, parent, link);
	rb_insert_color(&entry->node, &pools[type].tasks);
	return entry;
}

static void moto_mutex_task_prune(struct moto_mutex_task *entry)
{
	if (entry && !entry->waiting && !entry->owned &&
	    list_empty(&entry->refresh) && !entry->refreshing) {
		rb_erase(&entry->node, &pools[task_domain(entry)].tasks);
		moto_mutex_task_put(entry);
	}
}

static struct moto_mutex_state *moto_mutex_lookup(const void *lock, enum donation_lock_type type,
						  bool create)
{
	struct rb_node **link = &pools[type].locks.rb_node, *parent = NULL;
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
	free = moto_mutex_pool_get(&pools[type].free_locks);
	if (!free)
		return NULL;

	state = llist_entry(free, struct moto_mutex_state, free);
	memset(state, 0, pools[type].lock_bytes);
	state->key = lock;
	state->type = type;
	rb_link_node(&state->node, parent, link);
	rb_insert_color(&state->node, &pools[type].locks);
#ifdef CONFIG_MOTO_RWSEM_INHERIT
	refcount_set(&state->refs, 1);
#endif
	return state;
}

static void donation_state_put(struct moto_mutex_state *state)
{
#ifdef CONFIG_MOTO_RWSEM_INHERIT
	if (!refcount_dec_and_test(&state->refs))
		return;
#endif
	moto_mutex_pool_put(&pools[state->type].free_locks, &state->free);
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

	for (depth = 0; depth < (state->type == DONATION_RWSEM ? 1 : UX_DEPTH_MAX); depth++) {
		struct moto_mutex_bin *bin = &state->incoming[depth];

		if (previous) {
			moto_mutex_replace(&previous->incoming[depth],
					   moto_mutex_max(bin, 0), 0);
			if (previous->waiting == state)
				moto_mutex_replace(bin, 0, previous->vote[depth]);
		}

		if (owner) {
			/* The handoff recipient must never donate to itself. */
			if (owner->waiting == state)
				moto_mutex_replace(bin, owner->vote[depth], 0);
			moto_mutex_replace(&owner->incoming[depth],
					   0, moto_mutex_max(bin, 0));
		}
	}
	state->owner = owner;
}

static struct moto_mutex_task *moto_mutex_next(struct moto_mutex_task *entry)
{
	struct moto_mutex_task *owner = entry->waiting && entry->waiting->type == DONATION_MUTEX ?
					entry->waiting->owner : NULL;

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

static bool moto_mutex_policy_current(void)
{
	int mask = get_moto_sched_enabled();

	/* A published mask change invalidates the entire previous graph. */
	return (mask & MOTO_SCHED_LOCK_MASK) && mask == smp_load_acquire(&donor_mask);
}

/* Called under donation_lock with no refresh applying a rank to this task. */
static bool moto_refresh_obsolete(struct moto_task_struct *mts)
{
	return !refresh_paused && moto_mutex_policy_current() &&
		mts->mutex_mvp_pending == READ_ONCE(mts->mutex_mvp_prio);
}

static void moto_publish_rank(struct moto_mutex_task *entry)
{
	struct moto_task_struct *mts = get_moto_task_struct(entry->task);
	struct moto_mutex_task *carrier = entry;
	u8 rank;

#ifdef CONFIG_MOTO_RWSEM_INHERIT
	enum donation_lock_type type = task_domain(entry);
	struct moto_mutex_task *peer;

	rank = type == DONATION_MUTEX ? moto_mutex_rank(entry) :
					moto_mutex_max(&entry->incoming[0], 0);
	entry->rank = rank;
	peer = moto_mutex_task_lookup(entry->task,
				      type == DONATION_MUTEX ? DONATION_RWSEM : DONATION_MUTEX,
				      false);
	if (peer) {
		rank = max(rank, peer->rank);
		if (peer->refreshing || !list_empty(&peer->refresh))
			carrier = peer;
	}
#else
	rank = moto_mutex_rank(entry);
#endif
	if (mts->mutex_mvp_pending == rank)
		return;
	WRITE_ONCE(mts->mutex_mvp_pending, rank);
	carrier->generation++;
	if (carrier->refreshing)
		return;

	if (moto_refresh_obsolete(mts)) {
		if (!list_empty(&carrier->refresh)) {
			list_del_init(&carrier->refresh);
			moto_mutex_task_put(carrier);
			/* The caller still owns pruning in its own domain. */
			if (carrier != entry)
				moto_mutex_task_prune(carrier);
		}
	} else if (list_empty(&carrier->refresh)) {
		refcount_inc(&carrier->refs);
		list_add_tail(&carrier->refresh, &refresh_tasks);
	}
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

	for (i = 0; i < updates->count; i++)
		moto_publish_rank(updates->tasks[i]);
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
	struct rq *rq;
	u8 rank = moto_mutex_policy_current() ? READ_ONCE(mts->mutex_mvp_pending) : 0;

	/* One worker applies ranks; teardown drains it before clearing ranks. */
	if (rank == READ_ONCE(mts->mutex_mvp_prio))
		return;

	/* The task may have migrated or received a newer rank since it was queued. */
	rq = task_rq_lock(task, &flags);
	rank = moto_mutex_policy_current() ? READ_ONCE(mts->mutex_mvp_pending) : 0;
	if (rank != mts->mutex_mvp_prio)
		walt_refresh_inherited_mvp(rq, task, &mts->mutex_mvp_prio, rank);
	task_rq_unlock(rq, task, &flags);
}

static void moto_mutex_refresh_work(struct work_struct *work)
{
	unsigned long flags;
	unsigned int i;
	bool again;

	for (i = 0; i < MOTO_MUTEX_REFRESH_BATCH; i++) {
		struct moto_mutex_task *entry;
		u64 generation;
		bool retry;

		raw_spin_lock_irqsave(&donation_lock, flags);
		if (refresh_paused || list_empty(&refresh_tasks)) {
			refresh_armed = false;
			raw_spin_unlock_irqrestore(&donation_lock, flags);
			return;
		}

		entry = list_first_entry(&refresh_tasks, struct moto_mutex_task, refresh);
		list_del_init(&entry->refresh);
		entry->refreshing = true;
		generation = entry->generation;
		raw_spin_unlock_irqrestore(&donation_lock, flags);

		moto_mutex_refresh(entry);

		raw_spin_lock_irqsave(&donation_lock, flags);
		entry->refreshing = false;
		retry = generation != entry->generation &&
			!moto_refresh_obsolete(get_moto_task_struct(entry->task));
		if (retry)
			list_add_tail(&entry->refresh, &refresh_tasks);
		else
			moto_mutex_task_prune(entry);
		raw_spin_unlock_irqrestore(&donation_lock, flags);

		if (!retry)
			moto_mutex_task_put(entry);
	}

	/* The same lock serializes disarming with publication and subsequent kicks. */
	raw_spin_lock_irqsave(&donation_lock, flags);
	again = !refresh_paused && !list_empty(&refresh_tasks);
	if (!again)
		refresh_armed = false;
	raw_spin_unlock_irqrestore(&donation_lock, flags);

	if (again)
		queue_work(refresh_wq, &refresh_work);
}

void moto_mutex_kick(void *unused, struct task_struct *task)
{
	unsigned long flags;
	bool queue = false;

	/* Publishers kick after enqueue; the worker handles its own retries. */
	if (list_empty(&refresh_tasks) || !moto_mutex_policy_current())
		return;

	raw_spin_lock_irqsave(&donation_lock, flags);
	if (moto_mutex_policy_current() && !refresh_paused &&
	    !refresh_armed && !list_empty(&refresh_tasks)) {
		refresh_armed = true;
		queue = true;
	}
	raw_spin_unlock_irqrestore(&donation_lock, flags);

	if (queue)
		queue_work(refresh_wq, &refresh_work);
}

#ifdef CONFIG_MOTO_RWSEM_INHERIT
/*
 * An enrolled waiter keeps the semaphore alive until its removal hook.
 * Hold donation_lock from the identity check through the last dereference.
 * The callback reference pins the old record across cancellation and reuse
 * of the semaphore address. Never dereference the key of a detached record.
 */
static void rwsem_sync_writer(struct rcu_head *rcu)
{
	struct moto_mutex_state *state = container_of(rcu, struct moto_mutex_state, sync_rcu);
	struct moto_mutex_task *old, *owner = NULL;
	struct task_struct *writer;
	unsigned long flags;

	rcu_read_lock();
	raw_spin_lock_irqsave(&donation_lock, flags);
	state->sync_pending = false;
	if (rwsem_sync_closed || refresh_paused || !moto_mutex_policy_current() ||
	    moto_mutex_lookup(state->key, DONATION_RWSEM, false) != state)
		goto unlock;

	old = state->owner;
	writer = rwsem_writer_rcu(state->key);
	if (writer == (old ? old->task : NULL))
		goto unlock;
	if (writer)
		owner = moto_mutex_task_lookup(writer, DONATION_RWSEM, true);
	moto_mutex_set_owner(state, owner);
	if (old)
		moto_publish_rank(old);
	if (owner)
		moto_publish_rank(owner);
	moto_mutex_task_prune(old);
unlock:
	raw_spin_unlock_irqrestore(&donation_lock, flags);
	moto_mutex_kick(NULL, current);
	rcu_read_unlock();
	donation_state_put(state);
}

void moto_rwsem_close_sync(void)
{
	unsigned long flags;

	raw_spin_lock_irqsave(&donation_lock, flags);
	rwsem_sync_closed = true;
	raw_spin_unlock_irqrestore(&donation_lock, flags);
}
#endif

static void donation_lifecycle(const void *lock, enum donation_lock_type type,
			       enum donation_event event, struct task_struct *task,
			       struct task_struct *owner)
{
	unsigned long flags;
	struct moto_mutex_updates updates = {};
	struct moto_mutex_task *waiter = NULL, *old_owner = NULL, *new_owner = NULL;
	struct moto_mutex_state *state;
	bool changed = false, propagate = false;
	u64 generation = 0;
	u8 prio = 0;
	unsigned int i;

	/* Removal must serialize with a deferred reader even during mask changes. */
	if (type == DONATION_MUTEX && !moto_mutex_policy_current())
		return;
	if (event == DONATION_WAIT) {
		/* Read the policy published before this generation was opened. */
		generation = smp_load_acquire(&donor_generation);
		if (!moto_mutex_policy_current() || READ_ONCE(refresh_paused))
			return;
		prio = moto_mutex_donor_prio(task, &propagate);
		if (type == DONATION_RWSEM && !prio)
			return;
	}

	raw_spin_lock_irqsave(&donation_lock, flags);
	if (!moto_mutex_policy_current() &&
	    !(type == DONATION_RWSEM &&
	      (event == DONATION_REMOVE || event == DONATION_GRANT_WRITER)))
		goto unlock;

	state = moto_mutex_lookup(lock, type, false);
	if (state)
		old_owner = state->owner;

	switch (event) {
	case DONATION_WAIT:
		if (refresh_paused || generation != donor_generation)
			goto unlock;
		if (pools[type].waiters == MOTO_MUTEX_WAIT_MAX)
			break;
		waiter = moto_mutex_task_lookup(task, type, true);
		if (!waiter || waiter->waiting)
			break;
		if (!state)
			state = moto_mutex_lookup(lock, type, true);
		if (!state)
			break;
#ifdef CONFIG_MOTO_RWSEM_INHERIT
		if (type == DONATION_RWSEM && !owner && !rwsem_sync_closed &&
		    !state->sync_pending) {
			state->sync_pending = true;
			refcount_inc(&state->refs);
			call_rcu(&state->sync_rcu, rwsem_sync_writer);
		}
#endif
		waiter->waiting = state;
		waiter->propagate = type == DONATION_MUTEX && propagate;
		state->waiters++;
		pools[type].waiters++;
		moto_mutex_set_vote(waiter, 0, prio);
		if (waiter->propagate) {
			for (i = 1; i < UX_DEPTH_MAX; i++)
				moto_mutex_set_vote(waiter, i,
						    moto_mutex_max(&waiter->incoming[i - 1], 0));
		}
		changed = true;
		break;
	case DONATION_REMOVE:
	case DONATION_GRANT_WRITER:
		if (!state)
			break;
		waiter = moto_mutex_task_lookup(task, type, false);
		if (!waiter || waiter->waiting != state)
			break;
		for (i = 0; i < (type == DONATION_RWSEM ? 1 : UX_DEPTH_MAX); i++)
			moto_mutex_set_vote(waiter, i, 0);
		waiter->waiting = NULL;
		pools[type].waiters--;
		changed = true;
		if (!--state->waiters) {
			moto_mutex_set_owner(state, NULL);
			rb_erase(&state->node, &pools[type].locks);
			donation_state_put(state);
			state = NULL;
		}
		break;
	case DONATION_SET_OWNER:
		break;
	}

	/* A queued writer can win even if its own enrollment exhausted the pool. */
	if (event == DONATION_WAIT && !changed)
		goto prune;
	if (state && event != DONATION_REMOVE && owner != (old_owner ? old_owner->task : NULL)) {
		new_owner = owner ? moto_mutex_task_lookup(owner, type, true) : NULL;
		moto_mutex_set_owner(state, new_owner);
		changed = true;
	}

	if (state)
		new_owner = state->owner;
	if (changed && type == DONATION_MUTEX) {
		moto_mutex_update(&updates, old_owner, new_owner);
	} else if (changed) {
		if (old_owner)
			moto_publish_rank(old_owner);
		if (new_owner && old_owner != new_owner)
			moto_publish_rank(new_owner);
	}
prune:
	if (old_owner != new_owner)
		moto_mutex_task_prune(old_owner);
	if (waiter != old_owner && waiter != new_owner)
		moto_mutex_task_prune(waiter);
unlock:
	raw_spin_unlock_irqrestore(&donation_lock, flags);
}

static void moto_mutex_lifecycle(void *unused, struct mutex *lock,
				 enum mutex_lifecycle_event event,
				 struct task_struct *task, struct task_struct *owner)
{
	enum donation_event op = DONATION_SET_OWNER;

	if (event == MUTEX_LIFECYCLE_WAIT)
		op = DONATION_WAIT;
	else if (event == MUTEX_LIFECYCLE_WAIT_ACQUIRED || event == MUTEX_LIFECYCLE_WAIT_CANCEL)
		op = DONATION_REMOVE;
	donation_lifecycle(lock, DONATION_MUTEX, op, task, owner);
}

#ifdef CONFIG_MOTO_RWSEM_INHERIT
void moto_rwsem_lifecycle(void *unused, struct rw_semaphore *sem,
			  enum rwsem_lifecycle_event event,
			  struct task_struct *actor, struct task_struct *writer)
{
	enum donation_event op;

	switch (event) {
	case RWSEM_WAIT_READ:
	case RWSEM_WAIT_WRITE:
		op = DONATION_WAIT;
		break;
	case RWSEM_READ_GRANTED:
	case RWSEM_WAIT_CANCEL:
		op = DONATION_REMOVE;
		break;
	case RWSEM_WRITE_GRANTED:
		op = DONATION_GRANT_WRITER;
		break;
	case RWSEM_WRITER_ACQUIRED:
	case RWSEM_WRITER_RETIRED:
		op = DONATION_SET_OWNER;
		break;
	default:
		return;
	}
	donation_lifecycle(sem, DONATION_RWSEM, op, actor, writer);
}
#endif

static void moto_mutex_clear_donations(void)
{
	unsigned long flags;
	struct rb_root states[MOTO_DONATION_DOMAINS], tasks[MOTO_DONATION_DOMAINS];
	unsigned int i;
	struct rb_node *node;
	struct moto_mutex_task *entry, *next;
	LIST_HEAD(canceled);

	/* Drain kicks that armed refresh before the gate closed. */
	synchronize_rcu();
	cancel_work_sync(&refresh_work);

	raw_spin_lock_irqsave(&donation_lock, flags);
	list_splice_init(&refresh_tasks, &canceled);
	refresh_armed = false;
	for (i = 0; i < ARRAY_SIZE(pools); i++) {
		states[i] = pools[i].locks;
		tasks[i] = pools[i].tasks;
		pools[i].locks = RB_ROOT;
		pools[i].tasks = RB_ROOT;
		pools[i].waiters = 0;
	}
	raw_spin_unlock_irqrestore(&donation_lock, flags);

	list_for_each_entry_safe(entry, next, &canceled, refresh) {
		list_del_init(&entry->refresh);
		moto_mutex_task_put(entry);
	}
	for (i = 0; i < ARRAY_SIZE(pools); i++) {
		while ((node = rb_first(&states[i]))) {
			struct moto_mutex_state *state;

			state = rb_entry(node, struct moto_mutex_state, node);
			rb_erase(node, &states[i]);
			donation_state_put(state);
		}
		while ((node = rb_first(&tasks[i]))) {
			entry = rb_entry(node, struct moto_mutex_task, node);
			rb_erase(node, &tasks[i]);
			WRITE_ONCE(get_moto_task_struct(entry->task)->mutex_mvp_pending, 0);
			moto_mutex_refresh(entry);
			moto_mutex_task_put(entry);
			cond_resched();
		}
	}
}

static void moto_mutex_quiesce(void)
{
	unsigned long flags;
	/* Existing waiters can still depart until the graph is detached. */
	raw_spin_lock_irqsave(&donation_lock, flags);
	WRITE_ONCE(refresh_paused, true);
	raw_spin_unlock_irqrestore(&donation_lock, flags);

	moto_mutex_clear_donations();
}

static void moto_mutex_publish_policy(int mask)
{
	unsigned long flags;

	raw_spin_lock_irqsave(&donation_lock, flags);
	/* Publish the cleared ranks before readers accept the new donor policy. */
	smp_store_release(&donor_mask, mask);
	/* Publish policy inputs before a waiter can sample the new generation. */
	smp_store_release(&donor_generation, donor_generation + 1);
	WRITE_ONCE(refresh_paused, false);
	raw_spin_unlock_irqrestore(&donation_lock, flags);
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

static void donation_free_pools(void)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(pools); i++) {
		kvfree(pools[i].lock_pool);
		kvfree(pools[i].task_pool);
	}
}

int register_mutex_vendor_hooks(void)
{
	unsigned int i, j;
	int ret = -ENOMEM;

	BUILD_BUG_ON(MOTO_MUTEX_RANKS > 64 || MOTO_MUTEX_WAIT_MAX > U16_MAX);

	for (i = 0; i < ARRAY_SIZE(pools); i++) {
		struct donation_pool *pool = &pools[i];
		struct moto_mutex_task *task;
		struct moto_mutex_state *lock;
		unsigned int depths = i == DONATION_MUTEX ? UX_DEPTH_MAX : 1;

		pool->task_bytes = struct_size(task, incoming, depths);
		pool->lock_bytes = struct_size(lock, incoming, depths);
		pool->task_pool = kvcalloc(MOTO_MUTEX_TASK_MAX, pool->task_bytes, GFP_KERNEL);
		pool->lock_pool = kvcalloc(MOTO_MUTEX_WAIT_MAX, pool->lock_bytes, GFP_KERNEL);
		if (!pool->task_pool || !pool->lock_pool)
			goto free_pools;

		for (j = 0; j < MOTO_MUTEX_TASK_MAX; j++) {
			task = pool->task_pool + j * pool->task_bytes;
			__llist_add(&task->free, &pool->free_tasks);
		}
		for (j = 0; j < MOTO_MUTEX_WAIT_MAX; j++) {
			lock = pool->lock_pool + j * pool->lock_bytes;
			__llist_add(&lock->free, &pool->free_locks);
		}
	}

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
	donation_free_pools();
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
	donation_free_pools();
}
