/*
 * kernel/shadowhook/shadow_syscall.c
 *
 * Custom syscall: shadowhook_ctl(cmd, arg).
 *
 * cmd values (SHADOW_CMD_*) are defined in uapi/linux/shadowhook.h.
 * All operations require CAP_SYS_ADMIN (root-only).
 *
 *   SHADOW_CMD_INSTALL  — arg: __user struct shadow_hook_install *
 *   SHADOW_CMD_REMOVE   — arg: target_va (unsigned long)
 *   SHADOW_CMD_QUERY    — arg: __user struct shadow_hook_query *
 */
#include <linux/kernel.h>
#include <linux/mm.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/capability.h>
#include <linux/syscalls.h>
#include <linux/atomic.h>
#include <linux/sched.h>
#include <asm/ptrace.h>
#include <uapi/linux/shadowhook.h>

#include "shadowhook.h"
#include "shadow_table.h"
#include "shadow_mm.h"
#include "shadow_emulate.h"

#define SHADOW_CMD_INSTALL  1
#define SHADOW_CMD_REMOVE   2
#define SHADOW_CMD_QUERY    3
#define SHADOW_CMD_RECORD   4   /* internal: called from stub SVC */

/*
 * Record entry/return event from EL0 stub SVC.
 * x0 = cookie (phys_addr_of_shadow_page | page_off), passed by stub.
 * pt_regs sits in kernel stack above: use task_pt_regs(current).
 */
static int do_record(unsigned long cookie)
{
	struct shadow_hook *hk;
	struct pt_regs *regs;
	struct shadow_record rec;
	unsigned int head, next;
	int i;

	hk = shadow_table_lookup_cookie((u64)cookie);
	if (!hk || !hk->ring)
		return 0;

	regs = task_pt_regs(current);
	memset(&rec, 0, sizeof(rec));
	rec.seq = ++hk->ring_seq;

	if (hk->caps & SHADOW_CAP_ARGS) {
		for (i = 0; i < SHADOW_ARG_REGS; i++)
			rec.u.args.x[i] = regs->regs[i];
	} else {
		/* SHADOW_CAP_RET_HOOK: x0/x1 from regs are already return values */
		rec.u.ret.x0 = regs->regs[0];
		rec.u.ret.x1 = regs->regs[1];
	}

	head = hk->ring_head;
	next = (head + 1) & (SHADOW_RING_DEPTH - 1);
	hk->ring[head] = rec;
	if (next == hk->ring_tail)
		hk->ring_tail = (hk->ring_tail + 1) & (SHADOW_RING_DEPTH - 1);
	hk->ring_head = next;
	return 0;
}

static int do_install(unsigned long __user arg_ptr)
{
	struct shadow_hook_install inst;
	struct shadow_hook *hk;
	int ret;

	if (copy_from_user(&inst, (void __user *)arg_ptr, sizeof(inst)))
		return -EFAULT;

	/* Validate caps: only defined bits. */
	if (inst.caps & ~(SHADOW_CAP_ARGS | SHADOW_CAP_RET_HOOK))
		return -EINVAL;

	/* Page-align the target address. */
	if (inst.target_va & 3UL)
		return -EINVAL;   /* must be instruction-aligned */

	hk = kzalloc(sizeof(*hk), GFP_KERNEL);
	if (!hk)
		return -ENOMEM;

	hk->mm   = current->mm;
	hk->va   = inst.target_va;
	hk->caps = inst.caps;

	/* Allocate ring buffer if any recording cap declared. */
	if (hk->caps) {
		hk->ring = kcalloc(SHADOW_RING_DEPTH, sizeof(*hk->ring),
				   GFP_KERNEL);
		if (!hk->ring) {
			kfree(hk);
			return -ENOMEM;
		}
	}

	/*
	 * Save the original instruction before shadow_mm_prepare overwrites
	 * the shadow page.  We read it from user space while the page is
	 * still normally mapped.
	 */
	if (copy_from_user(&hk->orig_insn,
			   (const void __user *)inst.target_va, 4)) {
		kfree(hk->ring);
		kfree(hk);
		return -EFAULT;
	}

	ret = shadow_mm_prepare(hk);
	if (ret) {
		kfree(hk->ring);
		kfree(hk);
		return ret;
	}
	hk->cookie = (u64)page_to_phys(hk->shadow_page)
		     | (u64)(inst.target_va & ~PAGE_MASK);

	ret = shadow_table_insert(hk);
	if (ret) {
		shadow_mm_release(hk);
		kfree(hk->ring);
		kfree(hk);
		return ret;
	}

	return 0;
}

static int do_remove(unsigned long target_va)
{
	struct shadow_hook *hk;

	hk = shadow_table_lookup(current->mm, target_va);
	if (!hk)
		return -ENOENT;

	shadow_table_remove(hk);
	shadow_mm_release(hk);
	kfree(hk->ring);
	kfree(hk);
	return 0;
}

static int do_query(unsigned long __user arg_ptr)
{
	struct shadow_hook_query q;
	struct shadow_hook *hk;
	unsigned int avail, to_copy, i;
	struct shadow_record *rec;
	int ret;

	if (copy_from_user(&q, (void __user *)arg_ptr, sizeof(q)))
		return -EFAULT;

	hk = shadow_table_lookup(current->mm, q.target_va);
	if (!hk)
		return -ENOENT;

	if (!hk->ring) {
		q.record_count = 0;
		return copy_to_user((void __user *)arg_ptr, &q, sizeof(q))
		       ? -EFAULT : 0;
	}

	/* Drain from tail to head (oldest first). */
	avail   = (hk->ring_head - hk->ring_tail) & (SHADOW_RING_DEPTH - 1);
	to_copy = min(avail, q.record_count);

	rec = kmalloc_array(to_copy, sizeof(*rec), GFP_KERNEL);
	if (!rec)
		return -ENOMEM;

	for (i = 0; i < to_copy; i++) {
		unsigned int idx = (hk->ring_tail + i) & (SHADOW_RING_DEPTH - 1);
		rec[i] = hk->ring[idx];
	}
	hk->ring_tail = (hk->ring_tail + to_copy) & (SHADOW_RING_DEPTH - 1);

	q.record_count = to_copy;
	if (copy_to_user((void __user *)arg_ptr, &q, sizeof(q))) {
		ret = -EFAULT;
		goto out;
	}
	if (copy_to_user((void __user *)q.records_ptr, rec,
			 to_copy * sizeof(*rec))) {
		ret = -EFAULT;
		goto out;
	}
	ret = 0;
out:
	kfree(rec);
	return ret;
}

/*
 * SYSCALL_DEFINE2(shadowhook_ctl, unsigned int, cmd, unsigned long, arg)
 */
SYSCALL_DEFINE2(shadowhook_ctl, unsigned int, cmd, unsigned long, arg)
{
	if (!capable(CAP_SYS_ADMIN))
		return -EPERM;

	/* 64-bit callers only. */
	if (is_compat_task())
		return -ENOSYS;

	switch (cmd) {
	case SHADOW_CMD_INSTALL:
		return do_install(arg);
	case SHADOW_CMD_REMOVE:
		return do_remove(arg);
	case SHADOW_CMD_QUERY:
		return do_query(arg);
	case SHADOW_CMD_RECORD:
		return do_record(arg);
	default:
		return -EINVAL;
	}
}
