/* SPDX-License-Identifier: GPL-2.0 */
#undef TRACE_SYSTEM
#define TRACE_SYSTEM rwsem
#define TRACE_INCLUDE_PATH trace/hooks
#if !defined(_TRACE_HOOK_RWSEM_H) || defined(TRACE_HEADER_MULTI_READ)
#define _TRACE_HOOK_RWSEM_H
#include <trace/hooks/vendor_hooks.h>
/*
 * Following tracepoints are not exported in tracefs and provide a
 * mechanism for vendor modules to hook and extend functionality
 */
struct rw_semaphore;
struct rwsem_waiter;
struct task_struct;

#ifndef _TRACE_HOOK_RWSEM_LIFECYCLE_TYPES
#define _TRACE_HOOK_RWSEM_LIFECYCLE_TYPES
enum rwsem_lifecycle_event {
	RWSEM_WAIT_READ,
	RWSEM_WAIT_WRITE,
	RWSEM_WAIT_CANCEL,
	RWSEM_READ_GRANTED,
	RWSEM_WRITE_GRANTED,
	RWSEM_WRITER_ACQUIRED,
	RWSEM_WRITER_RETIRED,
};
#endif

/*
 * Called under wait_lock. actor is the waiter or transitioning writer.
 * Enrollment supplies a borrowed writer under RCU; take a live reference
 * before retaining it. WRITE_GRANTED consumes the actor's queued wait and
 * assigns it as writer in one operation. Observers must tolerate unknown
 * waiters after registration. A fast writer that acquired from zero does
 * not issue WRITER_ACQUIRED. An enrolled waiter with an unknown writer
 * can resample after a grace period while its enrollment pins the lock.
 * Defer scheduler work to the kick hook.
 */
DECLARE_HOOK(android_vh_rwsem_lifecycle,
	     TP_PROTO(struct rw_semaphore *sem, enum rwsem_lifecycle_event event,
		      struct task_struct *actor, struct task_struct *writer),
	     TP_ARGS(sem, event, actor, writer));
DECLARE_HOOK(android_vh_rwsem_lifecycle_kick,
	     TP_PROTO(struct task_struct *task),
	     TP_ARGS(task));
DECLARE_HOOK(android_vh_rwsem_init,
	TP_PROTO(struct rw_semaphore *sem),
	TP_ARGS(sem));
DECLARE_HOOK(android_vh_rwsem_wake,
	TP_PROTO(struct rw_semaphore *sem),
	TP_ARGS(sem));
DECLARE_HOOK(android_vh_rwsem_write_finished,
	TP_PROTO(struct rw_semaphore *sem),
	TP_ARGS(sem));
DECLARE_HOOK(android_vh_alter_rwsem_list_add,
	TP_PROTO(struct rwsem_waiter *waiter,
		 struct rw_semaphore *sem,
		 bool *already_on_list),
	TP_ARGS(waiter, sem, already_on_list));
DECLARE_HOOK(android_vh_rwsem_wake_finish,
	TP_PROTO(struct rw_semaphore *sem),
	TP_ARGS(sem));
DECLARE_HOOK(android_vh_rwsem_wakeup_patch,
	TP_PROTO(struct rw_semaphore *sem),
	TP_ARGS(sem));
DECLARE_HOOK(android_vh_rwsem_direct_rsteal,
	TP_PROTO(struct rw_semaphore *sem, bool *steal),
	TP_ARGS(sem, steal));
DECLARE_HOOK(android_vh_rwsem_optimistic_rspin,
	TP_PROTO(struct rw_semaphore *sem, long *adjustment, bool *rspin),
	TP_ARGS(sem, adjustment, rspin));
DECLARE_HOOK(android_vh_rwsem_read_trylock_failed,
	TP_PROTO(struct rw_semaphore *sem, long *cntp, int *ret),
	TP_ARGS(sem, cntp, ret));
DECLARE_HOOK(android_vh_record_rwsem_reader_owned,
	TP_PROTO(struct rw_semaphore *sem,
		 struct list_head *wlist),
	TP_ARGS(sem, wlist));
DECLARE_HOOK(android_vh_clear_rwsem_reader_owned,
	TP_PROTO(struct rw_semaphore *sem),
	TP_ARGS(sem));
DECLARE_HOOK(android_vh_record_rwsem_writer_owned,
	TP_PROTO(struct rw_semaphore *sem),
	TP_ARGS(sem));
DECLARE_HOOK(android_vh_clear_rwsem_writer_owned,
	TP_PROTO(struct rw_semaphore *sem),
	TP_ARGS(sem));
#endif /* _TRACE_HOOK_RWSEM_H */
/* This part must be outside protection */
#include <trace/define_trace.h>
