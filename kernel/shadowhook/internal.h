/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _SHADOWHOOK_INTERNAL_H
#define _SHADOWHOOK_INTERNAL_H

#include <linux/atomic.h>
#include <linux/completion.h>
#include <linux/kref.h>
#include <linux/list.h>
#include <linux/mmu_notifier.h>
#include <linux/mutex.h>
#include <linux/rcupdate.h>
#include <linux/task_work.h>
#include <linux/workqueue.h>
#include <uapi/linux/shadowhook.h>
#include <asm/debug-monitors.h>
#include <asm/fpsimd.h>
#include <asm/ptrace.h>

struct perf_event;
struct pid;

#define SH_WORK_ENTRY  1
#define SH_WORK_RESUME 2
#define SH_WORK_RETURN 3

struct sh_callback {
	struct sh_callback *next;
	struct sh_return *return_base;
	struct pt_regs saved;
	struct fpsimd_state fp;
	unsigned long user_sp;
	u32 type;
};

struct sh_return {
	struct sh_return *next;
	unsigned long lr;
	unsigned long sp;
};

struct sh_session {
	struct kref refs;
	struct mm_struct *mm;
	struct pid *owner;
	u64 id;
	u64 address;
	u64 entry_handler;
	u64 return_handler;
	u64 data;
	u64 resume_gate;
	u64 return_gate;
	u32 caps;
	bool armed;
	bool closing;
	bool notifier_live;
	int error;
	struct mmu_notifier notifier;
	struct work_struct close_work;
	atomic_t close_queued;
	struct completion stopped;
	struct completion drained;
	struct list_head threads;
	atomic_t nr_threads;
	atomic_t nr_callbacks;
	atomic_t nr_returns;
};

struct sh_thread {
	struct kref refs;
	struct rcu_head rcu;
	struct task_struct *task;
	struct mm_struct *mm;
	struct sh_session *session;
	struct list_head node;
	struct hlist_node task_node;
	/* Lock order: core control mutex, then this mutex. */
	struct mutex lock;
	struct perf_event *bp;
	struct callback_head work;
	atomic_t work_pending;
	unsigned int reason;
	bool stopping;
	bool restore_only;
	struct sh_callback *callbacks;
	struct sh_return *returns;
	struct sh_callback *free_callbacks;
	struct sh_return *free_returns;
	unsigned int callback_depth;
	unsigned int return_depth;
};

/* core.c: the task index is RCU-published; returned objects own a ref. */
void sh_thread_get(struct sh_thread *thread);
void sh_thread_put(struct sh_thread *thread);
struct sh_thread *sh_current_get(void);
int sh_queue_work(struct sh_thread *thread, unsigned int reason);
void sh_thread_idle(struct sh_thread *thread);
void sh_request_close(struct sh_session *session, int error);
long sh_install(const struct shadowhook_install *request);
int sh_remove(u64 id);
int sh_query(struct shadowhook_query *query);
int sh_sync(u64 id);

/* arm64.c: install/uninstall/discard run with thread->lock held. */
int sh_arm_install(struct sh_thread *thread);
void sh_arm_enable(struct sh_thread *thread);
void sh_arm_uninstall(struct sh_thread *thread);
void sh_arm_discard(struct sh_thread *thread);
void sh_arm_work(struct callback_head *work);
int sh_arm_gates(struct mm_struct *mm, u64 *resume, u64 *ret);
int sh_arm_inherit(struct sh_thread *child, const struct sh_thread *parent);
void sh_arm_fork_step(struct task_struct *child);

/* returns.c: target-thread work only, with thread->lock held. */
int sh_return_push(struct sh_thread *thread, struct pt_regs *regs);
int sh_return_pop(struct sh_thread *thread, struct pt_regs *regs);
void sh_return_discard(struct sh_thread *thread);

#endif
