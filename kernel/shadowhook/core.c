/* SPDX-License-Identifier: GPL-2.0 */
#include <linux/cred.h>
#include <linux/err.h>
#include <linux/errno.h>
#include <linux/hashtable.h>
#include <linux/kernel.h>
#include <linux/limits.h>
#include <linux/mm.h>
#include <linux/pid.h>
#include <linux/signal.h>
#include <linux/sched/mm.h>
#include <linux/sched/signal.h>
#include <linux/sched/task.h>
#include <linux/slab.h>
#include <linux/workqueue.h>
#include <asm/compat.h>
#include <asm/insn.h>
#include <asm/processor.h>

#include "internal.h"

#define SH_TASK_HASH_BITS 6

static DEFINE_MUTEX(sh_control_lock);
static DEFINE_HASHTABLE(sh_task_table, SH_TASK_HASH_BITS);
static struct sh_session *sh_active;
static struct sh_session *sh_last;
static u64 sh_next_id;

struct sh_task_snapshot {
	struct list_head node;
	struct task_struct *task;
};

static void sh_session_release(struct kref *ref)
{
	struct sh_session *session = container_of(ref, struct sh_session, refs);

	mmdrop(session->mm);
	put_pid(session->owner);
	kfree(session);
}

static void sh_session_get(struct sh_session *session)
{
	kref_get(&session->refs);
}

static void sh_session_put(struct sh_session *session)
{
	kref_put(&session->refs, sh_session_release);
}

static void sh_thread_free_rcu(struct rcu_head *rcu)
{
	struct sh_thread *thread = container_of(rcu, struct sh_thread, rcu);

	put_task_struct(thread->task);
	mmdrop(thread->mm);
	sh_session_put(thread->session);
	kfree(thread);
}

static void sh_thread_release(struct kref *ref)
{
	struct sh_thread *thread = container_of(ref, struct sh_thread, refs);

	call_rcu(&thread->rcu, sh_thread_free_rcu);
}

void sh_thread_get(struct sh_thread *thread)
{
	kref_get(&thread->refs);
}

void sh_thread_put(struct sh_thread *thread)
{
	kref_put(&thread->refs, sh_thread_release);
}

static struct sh_thread *sh_task_get(struct task_struct *task)
{
	struct sh_thread *thread;

	rcu_read_lock();
	hash_for_each_possible_rcu(sh_task_table, thread, task_node,
				   (unsigned long)task) {
		if (thread->task == task && kref_get_unless_zero(&thread->refs)) {
			rcu_read_unlock();
			return thread;
		}
	}
	rcu_read_unlock();
	return NULL;
}

struct sh_thread *sh_current_get(void)
{
	return sh_task_get(current);
}

static struct sh_thread *sh_task_find_locked(struct task_struct *task)
{
	struct sh_thread *thread;

	hash_for_each_possible(sh_task_table, thread, task_node,
			       (unsigned long)task) {
		if (thread->task == task)
			return thread;
	}
	return NULL;
}

void sh_request_close(struct sh_session *session, int error);

static const struct mmu_notifier_ops sh_notifier_ops;

static bool sh_address_in_range(u64 address, unsigned long start,
				unsigned long end)
{
	return address && address >= start && address < end;
}

static void sh_invalidate_range_start(struct mmu_notifier *mn,
				      struct mm_struct *mm,
				      unsigned long start,
				      unsigned long end)
{
	struct sh_session *session = container_of(mn, struct sh_session,
						   notifier);

	if (mm != session->mm)
		return;
	if (sh_address_in_range(session->address, start, end) ||
	    sh_address_in_range(session->entry_handler, start, end) ||
	    sh_address_in_range(session->return_handler, start, end) ||
	    sh_address_in_range(session->resume_gate, start, end) ||
	    sh_address_in_range(session->return_gate, start, end))
		sh_request_close(session, -EFAULT);
}

static void sh_notifier_release(struct mmu_notifier *mn,
				struct mm_struct *mm)
{
	struct sh_session *session = container_of(mn, struct sh_session,
						   notifier);

	if (mm == session->mm)
		sh_request_close(session, 0);
}

static const struct mmu_notifier_ops sh_notifier_ops = {
	.release = sh_notifier_release,
	.invalidate_range_start = sh_invalidate_range_start,
};

static void sh_detach_thread_locked(struct sh_thread *thread)
{
	if (!hlist_unhashed(&thread->task_node))
		hash_del_rcu(&thread->task_node);
	if (!list_empty(&thread->node)) {
		list_del_init(&thread->node);
		atomic_dec(&thread->session->nr_threads);
	}
}

static bool sh_thread_idle_locked(struct sh_thread *thread)
{
	if (hlist_unhashed(&thread->task_node) && list_empty(&thread->node))
		return false;
	if (!thread->stopping || atomic_read(&thread->work_pending) ||
	    thread->callbacks ||
	    thread->returns || thread->callback_depth || thread->return_depth)
		return false;

	sh_arm_discard(thread);
	sh_return_discard(thread);
	sh_detach_thread_locked(thread);
	return true;
}

static struct sh_session *sh_retire_locked(struct sh_session *session)
{
	struct sh_session *old = NULL;

	if (sh_active != session || !READ_ONCE(session->closing) ||
	    session->notifier_live || !completion_done(&session->stopped) ||
	    !list_empty(&session->threads) || atomic_read(&session->nr_threads) ||
	    atomic_read(&session->nr_callbacks) || atomic_read(&session->nr_returns))
		return NULL;

	sh_active = NULL;
	old = sh_last;
	sh_last = session;
	complete_all(&session->drained);
	return old;
}

void sh_thread_idle(struct sh_thread *thread)
{
	struct sh_session *session = thread->session;
	struct sh_session *old = NULL;
	bool detached;

	if (!READ_ONCE(thread->stopping) &&
	    !READ_ONCE(session->closing))
		return;
	mutex_lock(&sh_control_lock);
	mutex_lock(&thread->lock);
	detached = sh_thread_idle_locked(thread);
	mutex_unlock(&thread->lock);
	if (detached)
		sh_thread_put(thread); /* task hash reference */
	if (detached)
		sh_thread_put(thread); /* session thread-list reference */
	old = sh_retire_locked(session);
	mutex_unlock(&sh_control_lock);
	if (old)
		sh_session_put(old);
}

int sh_queue_work(struct sh_thread *thread, unsigned int reason)
{
	int ret;

	if (atomic_cmpxchg(&thread->work_pending, 0, 1))
		return 0;
	thread->reason = reason;
	thread->work.func = sh_arm_work;
	sh_thread_get(thread);
	ret = task_work_add(thread->task, &thread->work, TWA_RESUME);
	if (!ret)
		return 0;

	atomic_set(&thread->work_pending, 0);
	sh_thread_put(thread);
	sh_request_close(thread->session, ret);
	return ret;
}

void sh_request_close(struct sh_session *session, int error)
{
	if (error)
		cmpxchg(&session->error, 0, error);
	WRITE_ONCE(session->closing, true);
	WRITE_ONCE(session->armed, false);
	if (atomic_cmpxchg(&session->close_queued, 0, 1))
		return;
	sh_session_get(session);
	schedule_work(&session->close_work);
}

static void sh_close_work(struct work_struct *work)
{
	struct sh_session *session = container_of(work, struct sh_session,
						   close_work);
	struct sh_thread *thread, *next;
	struct sh_session *old;
	bool unregister;

	mutex_lock(&sh_control_lock);
	WRITE_ONCE(session->armed, false);
	list_for_each_entry(thread, &session->threads, node) {
		mutex_lock(&thread->lock);
		if (!thread->stopping) {
			if (thread->bp)
				sh_arm_uninstall(thread);
			thread->stopping = true;
		}
		mutex_unlock(&thread->lock);
	}
	unregister = session->notifier_live;
	mutex_unlock(&sh_control_lock);

	if (unregister)
		mmu_notifier_unregister(&session->notifier, session->mm);

	mutex_lock(&sh_control_lock);
	session->notifier_live = false;
	complete_all(&session->stopped);
	list_for_each_entry_safe(thread, next, &session->threads, node) {
		bool detached;

		mutex_lock(&thread->lock);
		detached = sh_thread_idle_locked(thread);
		mutex_unlock(&thread->lock);
		if (detached) {
			sh_thread_put(thread); /* task hash reference */
			sh_thread_put(thread); /* session thread-list reference */
		}
	}
	old = sh_retire_locked(session);
	mutex_unlock(&sh_control_lock);

	if (old)
		sh_session_put(old);
	sh_session_put(session); /* close-work reference */
}

static int sh_snapshot_tasks(struct mm_struct *mm, struct list_head *tasks)
{
	struct task_struct *group, *task;
	int ret = 0;

	INIT_LIST_HEAD(tasks);
	rcu_read_lock();
	for_each_process_thread(group, task) {
		struct sh_task_snapshot *snapshot;

		if (READ_ONCE(task->flags) & (PF_KTHREAD | PF_IO_WORKER | PF_EXITING))
			continue;
		if (READ_ONCE(task->mm) != mm)
			continue;
		snapshot = kmalloc(sizeof(*snapshot), GFP_ATOMIC);
		if (!snapshot) {
			ret = -ENOMEM;
			break;
		}
		get_task_struct(task);
		snapshot->task = task;
		list_add_tail(&snapshot->node, tasks);
	}
	rcu_read_unlock();
	return ret;
}

static void sh_drop_snapshots(struct list_head *tasks)
{
	struct sh_task_snapshot *snapshot, *next;

	list_for_each_entry_safe(snapshot, next, tasks, node) {
		list_del(&snapshot->node);
		put_task_struct(snapshot->task);
		kfree(snapshot);
	}
}

static int sh_validate_exec(struct mm_struct *mm, u64 address)
{
	struct vm_area_struct *vma;
	int ret = -EFAULT;

	if (!address || (address & 3) || address >= mm->task_size) {
		pr_info("shadowhook: exec range reject %llx\n", address);
		return -EFAULT;
	}
	mmap_read_lock(mm);
	vma = find_vma(mm, address);
	if (vma && address >= vma->vm_start && (vma->vm_flags & VM_EXEC))
		ret = 0;
	else
		pr_info("shadowhook: exec map reject %llx vma=%px\n", address, vma);
	mmap_read_unlock(mm);
	return ret;
}

static int sh_validate_mappings(struct sh_session *session)
{
	int ret;

	ret = sh_validate_exec(session->mm, session->address);
	if (ret)
		return ret;
	if (session->entry_handler) {
		ret = sh_validate_exec(session->mm, session->entry_handler);
		if (ret)
			return ret;
	}
	if (session->return_handler) {
		ret = sh_validate_exec(session->mm, session->return_handler);
		if (ret)
			return ret;
	}
	ret = sh_validate_exec(session->mm, session->resume_gate);
	if (ret)
		return ret;
	return sh_validate_exec(session->mm, session->return_gate);
}

static int sh_attach_thread_locked(struct sh_session *session,
				   struct task_struct *task,
				   struct mm_struct *mm, bool enable)
{
	struct sh_thread *thread;
	int ret;

	if (sh_task_find_locked(task))
		return 0;
	thread = kzalloc(sizeof(*thread), GFP_KERNEL);
	if (!thread)
		return -ENOMEM;
	kref_init(&thread->refs);
	thread->task = task;
	get_task_struct(task);
	thread->mm = mm;
	mmgrab(thread->mm);
	thread->session = session;
	sh_session_get(session);
	INIT_LIST_HEAD(&thread->node);
	INIT_HLIST_NODE(&thread->task_node);
	mutex_init(&thread->lock);
	atomic_set(&thread->work_pending, 0);
	thread->work.func = sh_arm_work;

	mutex_lock(&thread->lock);
	ret = sh_arm_install(thread);
	if (ret) {
		if (thread->bp)
			sh_arm_uninstall(thread);
		sh_arm_discard(thread);
	}
	mutex_unlock(&thread->lock);
	if (ret) {
		sh_thread_put(thread);
		return ret;
	}

	sh_thread_get(thread);
	list_add_tail(&thread->node, &session->threads);
	atomic_inc(&session->nr_threads);
	sh_thread_get(thread);
	hash_add_rcu(sh_task_table, &thread->task_node, (unsigned long)task);
	if (enable) {
		mutex_lock(&thread->lock);
		sh_arm_enable(thread);
		mutex_unlock(&thread->lock);
	}
	sh_thread_put(thread); /* construction reference */
	return 0;
}

static int sh_inherit_thread_locked(struct sh_session *session,
				    struct task_struct *task,
				    struct mm_struct *mm,
				    struct sh_thread *parent)
{
	struct sh_thread *child;
	int ret;

	if (sh_task_find_locked(task))
		return 0;
	child = kzalloc(sizeof(*child), GFP_KERNEL);
	if (!child)
		return -ENOMEM;
	kref_init(&child->refs);
	child->task = task;
	get_task_struct(task);
	child->mm = mm;
	mmgrab(child->mm);
	child->session = session;
	sh_session_get(session);
	child->restore_only = true;
	child->stopping = true;
	INIT_LIST_HEAD(&child->node);
	INIT_HLIST_NODE(&child->task_node);
	mutex_init(&child->lock);
	atomic_set(&child->work_pending, 0);
	child->work.func = sh_arm_work;

	mutex_lock(&child->lock);
	ret = sh_arm_inherit(child, parent);
	if (ret) {
		sh_arm_discard(child);
		sh_return_discard(child);
	}
	mutex_unlock(&child->lock);
	if (ret) {
		sh_thread_put(child);
		return ret;
	}

	sh_thread_get(child);
	list_add_tail(&child->node, &session->threads);
	atomic_inc(&session->nr_threads);
	sh_thread_get(child);
	hash_add_rcu(sh_task_table, &child->task_node, (unsigned long)task);
	sh_thread_put(child); /* construction reference */
	return 0;
}

static void sh_rollback_locked(struct sh_session *session)
{
	struct sh_thread *thread, *next;

	WRITE_ONCE(session->armed, false);
	list_for_each_entry_safe(thread, next, &session->threads, node) {
		bool canceled;

		mutex_lock(&thread->lock);
		if (thread->bp)
			sh_arm_uninstall(thread);
		thread->stopping = true;
		canceled = task_work_cancel(thread->task, &thread->work);
		if (canceled)
			atomic_set(&thread->work_pending, 0);
		sh_arm_discard(thread);
		sh_return_discard(thread);
		sh_detach_thread_locked(thread);
		mutex_unlock(&thread->lock);
		if (canceled)
			sh_thread_put(thread); /* queued-work reference */
		sh_thread_put(thread); /* task hash reference */
		sh_thread_put(thread); /* session thread-list reference */
	}
	if (session->notifier_live) {
		session->notifier_live = false;
		mmu_notifier_unregister(&session->notifier, session->mm);
	}
}

static int sh_validate_request(const struct shadowhook_install *request)
{
	u32 entry_caps = SHADOWHOOK_ARGS | SHADOWHOOK_REGS | SHADOWHOOK_REDIRECT;
	u32 return_caps = SHADOWHOOK_RETVAL | SHADOWHOOK_RETURN;

	if (!request->caps || (request->caps & ~SHADOWHOOK_CAPS))
		return -EINVAL;
	if (request->entry_handler && !(request->caps & entry_caps))
		return -EINVAL;
	if ((request->caps & SHADOWHOOK_ARGS) && !request->entry_handler)
		return -EINVAL;
	if (!request->entry_handler && !request->return_handler)
		return -EINVAL;
	if (!!request->return_handler != !!(request->caps & return_caps))
		return -EINVAL;
	if (request->pid < 0)
		return -EINVAL;
	return 0;
}

long sh_install(const struct shadowhook_install *request)
{
	struct sh_session *session, *old_last = NULL;
	struct sh_task_snapshot *snapshot;
	struct task_struct *target;
	struct pid *pid;
	struct mm_struct *mm;
	LIST_HEAD(tasks);
	long id;
	int ret;

	ret = sh_validate_request(request);
	if (ret)
		return ret;

	pid = request->pid ? find_get_pid(request->pid) :
		get_task_pid(current, PIDTYPE_PID);
	if (!pid)
		return -ESRCH;
	target = get_pid_task(pid, PIDTYPE_PID);
	put_pid(pid);
	if (!target)
		return -ESRCH;
	if (is_compat_thread(task_thread_info(target))) {
		put_task_struct(target);
		return -EINVAL;
	}
	mm = get_task_mm(target);
	if (!mm) {
		put_task_struct(target);
		return -ESRCH;
	}

	session = kzalloc(sizeof(*session), GFP_KERNEL);
	if (!session) {
		mmput(mm);
		put_task_struct(target);
		return -ENOMEM;
	}
	kref_init(&session->refs);
	mmgrab(mm);
	session->mm = mm;
	session->owner = get_pid(task_tgid(current));
	session->address = request->address;
	session->entry_handler = request->entry_handler;
	session->return_handler = request->return_handler;
	session->data = request->data;
	session->caps = request->caps;
	INIT_LIST_HEAD(&session->threads);
	atomic_set(&session->close_queued, 0);
	atomic_set(&session->nr_threads, 0);
	atomic_set(&session->nr_callbacks, 0);
	atomic_set(&session->nr_returns, 0);
	init_completion(&session->stopped);
	init_completion(&session->drained);
	INIT_WORK(&session->close_work, sh_close_work);
	session->notifier.ops = &sh_notifier_ops;

	ret = sh_arm_gates(session->mm, &session->resume_gate,
			   &session->return_gate);
	if (ret) {
		pr_info("shadowhook: gates failed %d\n", ret);
		goto out_free;
	}
	pr_info("shadowhook: gate=%llx retgate=%llx target=%llx handler=%llx/%llx\n",
		session->resume_gate, session->return_gate, session->address,
		session->entry_handler, session->return_handler);
	ret = sh_validate_mappings(session);
	if (ret) {
		pr_info("shadowhook: mappings failed %d\n", ret);
		goto out_free;
	}

	pr_err("shadowhook: stage pre-lock\n");
	mutex_lock(&sh_control_lock);
	if (sh_active) {
		ret = -EBUSY;
		goto out_unlock_free;
	}
	if (sh_next_id >= LONG_MAX) {
		ret = -EOVERFLOW;
		goto out_unlock_free;
	}
	session->id = ++sh_next_id;

	ret = mmu_notifier_register(&session->notifier, session->mm);
	pr_err("shadowhook: stage notifier=%d\n", ret);
	if (ret)
		goto out_unlock_free;
	session->notifier_live = true;
	ret = sh_validate_mappings(session);
	pr_err("shadowhook: stage mappings2=%d closing=%d err=%d\n", ret,
	       READ_ONCE(session->closing), READ_ONCE(session->error));
	if (ret)
		goto out_rollback;
	{
		u32 insn;

		ret = access_remote_vm(session->mm, session->address, &insn,
				       sizeof(insn), FOLL_FORCE);
		pr_err("shadowhook: stage access=%d closing=%d err=%d\n", ret,
		       READ_ONCE(session->closing), READ_ONCE(session->error));
		if (ret != (int)sizeof(insn)) {
			pr_info("shadowhook: opcode read failed %d\n", ret);
			ret = -EFAULT;
			goto out_rollback;
		}
		if (aarch64_insn_is_exclusive(le32_to_cpu(insn))) {
			ret = -EOPNOTSUPP;
			goto out_rollback;
		}
	}

	ret = sh_snapshot_tasks(session->mm, &tasks);
	pr_err("shadowhook: stage snapshot=%d closing=%d err=%d\n", ret,
	       READ_ONCE(session->closing), READ_ONCE(session->error));
	if (ret)
		goto out_rollback;
	if (list_empty(&tasks)) {
		ret = -ESRCH;
		goto out_rollback;
	}
	list_for_each_entry(snapshot, &tasks, node) {
		struct mm_struct *task_mm;

		task_mm = get_task_mm(snapshot->task);
		if (!task_mm || task_mm != session->mm) {
			if (task_mm)
				mmput(task_mm);
			continue;
		}
		if (is_compat_thread(task_thread_info(snapshot->task)))
			ret = -EINVAL;
		else
			ret = sh_attach_thread_locked(session, snapshot->task,
						      task_mm, false);
		pr_err("shadowhook: stage attach task=%px ret=%d nr=%d closing=%d err=%d\n",
		       snapshot->task, ret, atomic_read(&session->nr_threads),
		       READ_ONCE(session->closing), READ_ONCE(session->error));
		mmput(task_mm);
		if (ret) {
			pr_info("shadowhook: attach failed %d task=%px\n", ret, snapshot->task);
			break;
		}
	}
	sh_drop_snapshots(&tasks);
	if (ret)
		goto out_rollback;
	if (!atomic_read(&session->nr_threads)) {
		ret = -ESRCH;
		goto out_rollback;
	}
	if (READ_ONCE(session->closing)) {
		ret = READ_ONCE(session->error) ? READ_ONCE(session->error) :
			-ECANCELED;
		pr_err("shadowhook: stage closing1 ret=%d\n", ret);
		goto out_rollback;
	}

	{
		struct sh_thread *thread;

		list_for_each_entry(thread, &session->threads, node) {
			mutex_lock(&thread->lock);
			sh_arm_enable(thread);
			mutex_unlock(&thread->lock);
		}
	}
	pr_err("shadowhook: stage armed nr=%d closing=%d err=%d\n",
	       atomic_read(&session->nr_threads), READ_ONCE(session->closing),
	       READ_ONCE(session->error));
	if (READ_ONCE(session->closing)) {
		ret = READ_ONCE(session->error) ? READ_ONCE(session->error) :
			-ECANCELED;
		pr_err("shadowhook: stage closing2 ret=%d\n", ret);
		goto out_rollback;
	}
	sh_active = session;
	id = session->id;
	smp_store_release(&session->armed, true);
	if (READ_ONCE(session->closing))
		WRITE_ONCE(session->armed, false);
	old_last = sh_last;
	sh_last = NULL;
	mutex_unlock(&sh_control_lock);
	if (old_last)
		sh_session_put(old_last);
	mmput(mm);
	put_task_struct(target);
	return id;

out_rollback:
	pr_info("shadowhook: rollback %d\n", ret);
	sh_drop_snapshots(&tasks);
	if (sh_active == session)
		sh_active = NULL;
	sh_rollback_locked(session);
out_unlock_free:
	mutex_unlock(&sh_control_lock);
	goto out_free;
out_free:
	mmput(mm);
	put_task_struct(target);
	sh_session_put(session);
	return ret;
}

static struct sh_session *sh_find_session_locked(u64 id)
{
	if (!id)
		return sh_active ? sh_active : sh_last;
	if (sh_active && sh_active->id == id)
		return sh_active;
	if (sh_last && sh_last->id == id)
		return sh_last;
	return NULL;
}

int sh_remove(u64 id)
{
	struct sh_session *session;
	int ret;

	if (!id)
		return -EINVAL;
	mutex_lock(&sh_control_lock);
	session = sh_find_session_locked(id);
	if (!session) {
		mutex_unlock(&sh_control_lock);
		return -ENOENT;
	}
	sh_session_get(session);
	if (session == sh_last) {
		ret = READ_ONCE(session->error);
		mutex_unlock(&sh_control_lock);
		sh_session_put(session);
		return ret;
	}
	sh_request_close(session, 0);
	mutex_unlock(&sh_control_lock);
	wait_for_completion(&session->stopped);
	ret = READ_ONCE(session->error);
	sh_session_put(session);
	return ret;
}

int sh_query(struct shadowhook_query *query)
{
	struct sh_session *session;

	mutex_lock(&sh_control_lock);
	session = sh_find_session_locked(query->id);
	if (!session) {
		mutex_unlock(&sh_control_lock);
		return -ENOENT;
	}
	query->id = session->id;
	query->address = session->address;
	query->caps = session->caps;
	query->state = session == sh_last ? SHADOWHOOK_COMPLETE :
		(READ_ONCE(session->closing) ? SHADOWHOOK_DRAINING :
		 SHADOWHOOK_ACTIVE);
	query->threads = atomic_read(&session->nr_threads);
	query->callbacks = atomic_read(&session->nr_callbacks);
	query->returns = atomic_read(&session->nr_returns);
	query->error = READ_ONCE(session->error);
	mutex_unlock(&sh_control_lock);
	return 0;
}

int sh_sync(u64 id)
{
	struct sh_session *session;
	struct sh_thread *thread;
	int ret;

	if (!id)
		return -EINVAL;
	thread = sh_current_get();
	mutex_lock(&sh_control_lock);
	session = sh_find_session_locked(id);
	if (!session) {
		mutex_unlock(&sh_control_lock);
		if (thread)
			sh_thread_put(thread);
		return -ENOENT;
	}
	if (thread && thread->session == session) {
		mutex_lock(&thread->lock);
		if (thread->callback_depth || thread->return_depth) {
			mutex_unlock(&thread->lock);
			mutex_unlock(&sh_control_lock);
			sh_thread_put(thread);
			return -EDEADLK;
		}
		mutex_unlock(&thread->lock);
	}
	sh_session_get(session);
	mutex_unlock(&sh_control_lock);
	if (thread)
		sh_thread_put(thread);
	wait_for_completion(&session->drained);
	ret = READ_ONCE(session->error);
	mutex_lock(&sh_control_lock);
	if (sh_last == session) {
		sh_last = NULL;
		mutex_unlock(&sh_control_lock);
		sh_session_put(session); /* last-completed reference */
	} else {
		mutex_unlock(&sh_control_lock);
	}
	sh_session_put(session); /* waiter reference */
	return ret;
}

static void sh_force_task_state(struct sh_thread *thread)
{
	bool canceled;

	mutex_lock(&thread->lock);
	canceled = task_work_cancel(thread->task, &thread->work);
	if (canceled)
		atomic_set(&thread->work_pending, 0);
	sh_arm_discard(thread);
	sh_return_discard(thread);
	mutex_unlock(&thread->lock);
	if (canceled)
		sh_thread_put(thread); /* queued-work reference */
}

void shadowhook_task_fork(struct task_struct *task)
{
	struct sh_thread *parent = sh_current_get();
	struct sh_session *session;
	struct mm_struct *mm;
	bool inherit = false;
	int ret = 0;

	sh_arm_fork_step(task);
	if (task->flags & (PF_KTHREAD | PF_IO_WORKER)) {
		if (parent)
			sh_thread_put(parent);
		return;
	}
	mm = get_task_mm(task);
	if (!mm) {
		if (parent)
			sh_thread_put(parent);
		return;
	}

	mutex_lock(&sh_control_lock);
	if (parent) {
		mutex_lock(&parent->lock);
		inherit = (parent->callbacks || parent->returns ||
			   parent->callback_depth || parent->return_depth) &&
			  task_pt_regs(task)->sp == task_pt_regs(current)->sp;
		if (inherit) {
			session = parent->session;
			ret = sh_inherit_thread_locked(session, task, mm, parent);
		} else if (sh_active && READ_ONCE(sh_active->armed) &&
			   !READ_ONCE(sh_active->closing) &&
			   sh_active->mm == mm) {
			session = sh_active;
			if (is_compat_thread(task_thread_info(task)))
				ret = -EINVAL;
			else
				ret = sh_attach_thread_locked(session, task, mm, true);
		}
		if (inherit && ret) {
			sh_request_close(parent->session, ret);
			force_sig(SIGKILL, task);
		}
		mutex_unlock(&parent->lock);
	} else if (sh_active && READ_ONCE(sh_active->armed) &&
		   !READ_ONCE(sh_active->closing) && sh_active->mm == mm) {
		session = sh_active;
		if (is_compat_thread(task_thread_info(task)))
			ret = -EINVAL;
		else
			ret = sh_attach_thread_locked(session, task, mm, true);
	}
	if (ret && !inherit && sh_active)
		sh_request_close(sh_active, ret);
	mutex_unlock(&sh_control_lock);
	mmput(mm);
	if (parent)
		sh_thread_put(parent);
}

static bool sh_has_target_threads_locked(struct sh_session *session)
{
	struct sh_thread *thread;

	list_for_each_entry(thread, &session->threads, node) {
		if (!thread->restore_only && !thread->stopping)
			return true;
	}
	return false;
}

void shadowhook_task_exit(struct task_struct *task, bool group_dead)
{
	struct sh_thread *thread;

	mutex_lock(&sh_control_lock);
	if (group_dead && sh_active && sh_active->owner == task_tgid(task))
		sh_request_close(sh_active, 0);
	thread = sh_task_find_locked(task);
	if (thread) {
		sh_thread_get(thread);
		mutex_lock(&thread->lock);
		if (thread->bp)
			sh_arm_uninstall(thread);
		thread->stopping = true;
		mutex_unlock(&thread->lock);
		sh_force_task_state(thread);
		if (!thread->restore_only &&
		    !READ_ONCE(thread->session->closing) &&
		    !sh_has_target_threads_locked(thread->session))
			sh_request_close(thread->session, -ESRCH);
	}
	mutex_unlock(&sh_control_lock);
	if (!thread)
		return;
	sh_thread_idle(thread);
	sh_thread_put(thread);
}

void shadowhook_task_exec(struct task_struct *task)
{
	struct sh_thread *thread;
	bool restore_only;

	mutex_lock(&sh_control_lock);
	thread = sh_task_find_locked(task);
	if (thread) {
		sh_thread_get(thread);
		restore_only = thread->restore_only;
		if (restore_only) {
			mutex_lock(&thread->lock);
			thread->stopping = true;
			mutex_unlock(&thread->lock);
		} else {
			sh_request_close(thread->session, -ESTALE);
		}
		sh_force_task_state(thread);
	}
	mutex_unlock(&sh_control_lock);
	if (!thread)
		return;
	if (restore_only)
		sh_thread_idle(thread);
	sh_thread_put(thread);
}
