/* SPDX-License-Identifier: GPL-2.0 */
#include <linux/err.h>
#include <linux/init.h>
#include <linux/hw_breakpoint.h>
#include <linux/kernel.h>
#include <linux/perf_event.h>
#include <linux/preempt.h>
#include <linux/sched/signal.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/uaccess.h>
#include <asm/hw_breakpoint.h>
#include <asm/vdso.h>
#include <asm/ptrace.h>

#include "internal.h"

static struct break_hook sh_break_resume_hook;
static struct break_hook sh_break_return_hook;

#define SH_NZCV_MASK (PSR_N_BIT | PSR_Z_BIT | PSR_C_BIT | PSR_V_BIT)

static bool sh_user_pc_sp_valid(struct pt_regs *regs)
{
	unsigned long task_size = TASK_SIZE_OF(current);

	return !(regs->sp & 0xf) && !(regs->pc & 3) &&
	       regs->sp < task_size && regs->pc < task_size;
}

static void sh_reinstall_suspended_bps(struct pt_regs *regs)
{
	preempt_disable();
	reinstall_suspended_bps(regs);
	preempt_enable();
}

static void sh_step_over_user(void)
{
	preempt_disable();
	hw_breakpoint_step_over_user();
	preempt_enable();
}

static void sh_context_from_regs(struct shadowhook_context *ctx,
				 struct pt_regs *regs, struct fpsimd_state *fp,
				 u32 type, u32 caps)
{
	memcpy(ctx->x, regs->regs, sizeof(ctx->x));
	ctx->sp = regs->sp;
	ctx->pc = regs->pc;
	ctx->nzcv = regs->pstate & SH_NZCV_MASK;
	memcpy(ctx->v, fp->vregs, sizeof(ctx->v));
	ctx->fpsr = fp->fpsr;
	ctx->fpcr = fp->fpcr;
	ctx->type = type;
	ctx->caps = caps;
}

static void sh_regs_from_context(struct pt_regs *regs,
				 struct fpsimd_state *fp,
				 const struct shadowhook_context *ctx,
				 u32 caps, u32 type)
{
	if (type == SHADOWHOOK_ENTRY) {
		if (caps & SHADOWHOOK_ARGS)
			memcpy(regs->regs, ctx->x, 8 * sizeof(u64));
	} else if (caps & SHADOWHOOK_RETVAL) {
		regs->regs[0] = ctx->x[0];
		regs->regs[1] = ctx->x[1];
		memcpy(fp->vregs, ctx->v, 4 * sizeof(fp->vregs[0]));
	}

	if (caps & SHADOWHOOK_REGS) {
		memcpy(regs->regs, ctx->x, sizeof(regs->regs));
		regs->sp = ctx->sp;
		regs->pc = ctx->pc;
		regs->pstate = (regs->pstate & ~SH_NZCV_MASK) |
			       (ctx->nzcv & SH_NZCV_MASK);
		memcpy(fp->vregs, ctx->v, sizeof(fp->vregs));
		fp->fpsr = ctx->fpsr;
		fp->fpcr = ctx->fpcr;
	}
	if (caps & SHADOWHOOK_REDIRECT)
		regs->pc = ctx->pc;
}

static int sh_context_apply(struct pt_regs *regs, struct fpsimd_state *fp,
				const struct shadowhook_context *ctx,
				u32 caps, u32 type)
{
	sh_regs_from_context(regs, fp, ctx, caps, type);
	if (!sh_user_pc_sp_valid(regs) ||
	    !valid_user_regs(&regs->user_regs, current))
		return -EINVAL;
	user_regs_reset_single_step(&regs->user_regs, current);
	return 0;
}

static void sh_callback_cache(struct sh_thread *thread,
				      struct sh_callback *callback)
{
	callback->next = thread->free_callbacks;
	thread->free_callbacks = callback;
}

static struct sh_callback *sh_callback_alloc(struct sh_thread *thread)
{
	struct sh_callback *callback = thread->free_callbacks;

	if (callback)
		thread->free_callbacks = callback->next;
	else
		callback = kmalloc(sizeof(*callback), GFP_KERNEL);
	return callback;
}

static void sh_callback_free(struct sh_thread *thread,
				     struct sh_callback *callback)
{
	thread->callback_depth--;
	atomic_dec(&thread->session->nr_callbacks);
	sh_callback_cache(thread, callback);
}

static void sh_callback_discard(struct sh_thread *thread)
{
	struct sh_callback *callback;

	while (thread->callbacks) {
		callback = thread->callbacks;
		thread->callbacks = callback->next;
		sh_callback_free(thread, callback);
	}
	while (thread->free_callbacks) {
		callback = thread->free_callbacks;
		thread->free_callbacks = callback->next;
		kfree(callback);
	}
}

static void sh_restore_callback(struct sh_thread *thread,
				struct sh_callback *callback,
				struct pt_regs *regs)
{
	*regs = callback->saved;
	fpsimd_update_current_state(&callback->fp);
}

static int sh_context_user_sp(unsigned long sp, unsigned long *new_sp)
{
	if (sp < sizeof(struct shadowhook_context) + 16)
		return -EINVAL;
	*new_sp = (sp - sizeof(struct shadowhook_context)) & ~0xfUL;
	return sh_user_pc_sp_valid(&(struct pt_regs){ .sp = *new_sp,
		.pc = 4 }) ? 0 : -EINVAL;
}

static int sh_enter_handler(struct sh_thread *thread, struct pt_regs *regs)
{
	struct sh_session *session = thread->session;
	struct sh_callback *callback;
	struct shadowhook_context context;
	struct sh_return *old_returns = thread->returns;
	unsigned long context_sp;
	int ret;

	sh_reinstall_suspended_bps(regs);
	user_regs_reset_single_step(&regs->user_regs, current);
	if (!session->entry_handler)
		return sh_return_push(thread, regs);
	callback = sh_callback_alloc(thread);
	if (!callback)
		return -ENOMEM;
	fpsimd_preserve_current_state();
	callback->saved = *regs;
	callback->fp = current->thread.fpsimd_state;
	callback->return_base = old_returns;
	callback->type = SHADOWHOOK_ENTRY;
	ret = sh_context_user_sp(regs->sp, &context_sp);
	if (!ret)
		sh_context_from_regs(&context, regs, &callback->fp,
				     SHADOWHOOK_ENTRY, session->caps);
	if (!ret && copy_to_user((void __user *)context_sp, &context,
					 sizeof(context)))
		ret = -EFAULT;
	if (ret) {
		sh_callback_cache(thread, callback);
		return ret;
	}
	callback->user_sp = context_sp;
	callback->next = thread->callbacks;
	thread->callbacks = callback;
	thread->callback_depth++;
	atomic_inc(&session->nr_callbacks);
	regs->sp = context_sp;
	regs->regs[0] = context_sp;
	regs->regs[1] = session->data;
	regs->pc = session->entry_handler;
	regs->regs[30] = session->resume_gate;
	return 0;
}

static int sh_exit_handler(struct sh_thread *thread, struct pt_regs *regs);

static int sh_resume_handler(struct sh_thread *thread, struct pt_regs *regs)
{
	struct sh_callback *callback = thread->callbacks;
	struct sh_session *session = thread->session;
	struct shadowhook_context context;
	struct fpsimd_state fp;
	u32 type;
	bool skipped_return = false;
	int ret = -EFAULT;

	if (!callback || regs->sp != callback->user_sp)
		return -EINVAL;
	type = callback->type;
	if (copy_from_user(&context, (void __user *)callback->user_sp,
				   sizeof(context)))
		goto restore;
	*regs = callback->saved;
	fp = callback->fp;
	ret = sh_context_apply(regs, &fp, &context, session->caps, type);
	if (ret)
		goto restore;
	if (type == SHADOWHOOK_ENTRY &&
	    (session->caps & (SHADOWHOOK_RETURN | SHADOWHOOK_RETVAL)) &&
	    !session->closing && !thread->restore_only) {
		skipped_return = regs->pc != session->address &&
				 regs->pc == regs->regs[30];
		ret = sh_return_push(thread, regs);
		if (ret)
			goto restore;
	}
	fpsimd_update_current_state(&fp);
	thread->callbacks = callback->next;
	sh_callback_free(thread, callback);
	if (skipped_return) {
		ret = sh_return_pop(thread, regs);
		if (ret != 1)
			return -EINVAL;
		if (!session->closing)
			return sh_exit_handler(thread, regs);
		return 0;
	}
	if (type == SHADOWHOOK_ENTRY &&
	    regs->pc == session->address && thread->bp)
		sh_step_over_user();
	return 0;
restore:
	sh_restore_callback(thread, callback, regs);
	thread->callbacks = callback->next;
	sh_callback_free(thread, callback);
	return ret ? ret : -EFAULT;
}

static int sh_exit_handler(struct sh_thread *thread, struct pt_regs *regs)
{
	struct sh_session *session = thread->session;
	struct sh_callback *callback;
	struct shadowhook_context context;
	unsigned long context_sp;
	int ret;

	if (!session->return_handler || session->closing || thread->restore_only)
		return 0;
	callback = sh_callback_alloc(thread);
	if (!callback)
		return -ENOMEM;
	fpsimd_preserve_current_state();
	callback->saved = *regs;
	callback->fp = current->thread.fpsimd_state;
	callback->return_base = thread->returns;
	callback->type = SHADOWHOOK_EXIT;
	ret = sh_context_user_sp(regs->sp, &context_sp);
	if (!ret)
		sh_context_from_regs(&context, regs, &callback->fp,
				     SHADOWHOOK_EXIT, session->caps);
	if (!ret && copy_to_user((void __user *)context_sp, &context,
					 sizeof(context)))
		ret = -EFAULT;
	if (ret) {
		sh_callback_cache(thread, callback);
		return ret;
	}
	callback->user_sp = context_sp;
	callback->next = thread->callbacks;
	thread->callbacks = callback;
	thread->callback_depth++;
	atomic_inc(&session->nr_callbacks);
	regs->sp = context_sp;
	regs->regs[0] = context_sp;
	regs->regs[1] = session->data;
	regs->pc = session->return_handler;
	regs->regs[30] = session->resume_gate;
	return 0;
}

static void sh_bp_overflow(struct perf_event *bp,
			   struct perf_sample_data *data, struct pt_regs *regs)
{
	struct sh_thread *thread = bp->overflow_handler_context;
	struct sh_session *session = thread->session;

	if (thread->bp == bp && READ_ONCE(session->armed) &&
	    !READ_ONCE(session->closing) && current->mm == thread->mm &&
	    instruction_pointer(regs) == session->address)
		sh_queue_work(thread, SH_WORK_ENTRY);
}

static int sh_break(struct pt_regs *regs, unsigned int esr)
{
	struct sh_thread *thread;
	struct sh_session *session;
	unsigned int imm = esr & BRK64_ESR_MASK;
	unsigned int reason;
	int ret;

	if (imm != SH_BRK_RESUME && imm != SH_BRK_RETURN)
		return DBG_HOOK_ERROR;
	thread = sh_current_get();
	if (!thread || !user_mode(regs) || current->mm != thread->mm)
		goto invalid;
	session = thread->session;
	if (regs->pc != (imm == SH_BRK_RESUME ? session->resume_gate :
					 session->return_gate))
		goto invalid;
	if (imm == SH_BRK_RESUME) {
		if (!READ_ONCE(thread->callbacks))
			goto invalid;
		reason = SH_WORK_RESUME;
	} else {
		if (!READ_ONCE(thread->returns))
			goto invalid;
		reason = SH_WORK_RETURN;
	}
	ret = sh_queue_work(thread, reason);
	sh_thread_put(thread);
	return ret ? DBG_HOOK_ERROR : DBG_HOOK_HANDLED;
invalid:
	if (thread)
		sh_thread_put(thread);
	return DBG_HOOK_ERROR;
}

static int __init sh_arm_init(void)
{
	sh_break_resume_hook.esr_val = SH_BRK_RESUME;
	sh_break_resume_hook.esr_mask = BRK64_ESR_MASK;
	sh_break_resume_hook.fn = sh_break;
	register_break_hook(&sh_break_resume_hook);
	sh_break_return_hook.esr_val = SH_BRK_RETURN;
	sh_break_return_hook.esr_mask = BRK64_ESR_MASK;
	sh_break_return_hook.fn = sh_break;
	register_break_hook(&sh_break_return_hook);
	return 0;
}
arch_initcall(sh_arm_init);

int sh_arm_gates(struct mm_struct *mm, u64 *resume, u64 *ret)
{
	if (!mm->context.vdso)
		return -EFAULT;
	*resume = (u64)VDSO_SYMBOL(mm->context.vdso, shadowhook_resume);
	*ret = (u64)VDSO_SYMBOL(mm->context.vdso, shadowhook_return);
	return 0;
}

int sh_arm_install(struct sh_thread *thread)
{
	struct perf_event_attr attr;
	struct sh_return *ret;
	struct sh_callback *callback;

	hw_breakpoint_init(&attr);
	attr.bp_addr = thread->session->address;
	attr.bp_type = HW_BREAKPOINT_X;
	attr.bp_len = HW_BREAKPOINT_LEN_4;
	attr.disabled = 1;
	attr.inherit = 0;
	attr.exclude_kernel = 1;
	attr.exclude_user = 0;
	callback = kmalloc(sizeof(*callback), GFP_KERNEL);
	if (thread->session->caps & (SHADOWHOOK_RETURN | SHADOWHOOK_RETVAL))
		ret = kmalloc(sizeof(*ret), GFP_KERNEL);
	else
		ret = NULL;
	if (!callback || ((thread->session->caps &
			  (SHADOWHOOK_RETURN | SHADOWHOOK_RETVAL)) && !ret)) {
		kfree(callback);
		kfree(ret);
		return -ENOMEM;
	}
	callback->next = NULL;
	if (ret)
		ret->next = NULL;
	thread->free_callbacks = callback;
	thread->free_returns = ret;
	thread->bp = register_user_hw_breakpoint_flags(&attr, sh_bp_overflow,
						 thread, thread->task,
						 HW_BREAKPOINT_FLAG_STEP_ON_HIT);
	if (IS_ERR(thread->bp)) {
		int err = PTR_ERR(thread->bp);

		thread->bp = NULL;
		kfree(callback);
		kfree(ret);
		thread->free_callbacks = NULL;
		thread->free_returns = NULL;
		return err;
	}
	return 0;
}

void sh_arm_enable(struct sh_thread *thread)
{
	if (thread->bp)
		perf_event_enable(thread->bp);
}

void sh_arm_uninstall(struct sh_thread *thread)
{
	if (thread->bp) {
		unregister_hw_breakpoint(thread->bp);
		thread->bp = NULL;
	}
}

void sh_arm_discard(struct sh_thread *thread)
{
	sh_arm_uninstall(thread);
	sh_callback_discard(thread);
}

static int sh_arm_entry(struct sh_thread *thread, struct pt_regs *regs)
{
	int ret;

	if (thread->session->closing || !thread->session->armed ||
	    current->mm != thread->mm) {
		sh_reinstall_suspended_bps(regs);
		return 0;
	}
	ret = sh_enter_handler(thread, regs);
	if (ret) {
		sh_reinstall_suspended_bps(regs);
		sh_request_close(thread->session, ret);
		return ret;
	}
	if (!thread->session->entry_handler)
		sh_step_over_user();
	return 0;
}

void sh_arm_work(struct callback_head *work)
{
	struct sh_thread *thread = container_of(work, struct sh_thread, work);
	struct pt_regs *regs = current_pt_regs();
	unsigned int reason = thread->reason;
	int ret = 0;

	mutex_lock(&thread->lock);
	switch (reason) {
	case SH_WORK_ENTRY:
		ret = sh_arm_entry(thread, regs);
		break;
	case SH_WORK_RESUME: {
		struct sh_callback *callback = thread->callbacks;
		bool still_live;

		ret = sh_resume_handler(thread, regs);
		still_live = thread->callbacks == callback;
		if (ret) {
			if (still_live && callback) {
				sh_restore_callback(thread, callback, regs);
				thread->callbacks = callback->next;
				sh_callback_free(thread, callback);
				regs->pc = 0;
			}
			force_sig(SIGSEGV, current);
			sh_request_close(thread->session, ret);
		}
		break;
	}
	case SH_WORK_RETURN:
		ret = sh_return_pop(thread, regs);
		if (ret > 0) {
			if (!thread->session->closing)
				ret = sh_exit_handler(thread, regs);
			else
				ret = 0;
		} else {
			regs->pc = 0;
			force_sig(SIGSEGV, current);
			ret = -EINVAL;
		}
		if (ret < 0)
			sh_request_close(thread->session, ret);
		break;
	default:
		ret = -EINVAL;
		sh_request_close(thread->session, ret);
		break;
	}
	atomic_set(&thread->work_pending, 0);
	mutex_unlock(&thread->lock);
	sh_thread_idle(thread);
	sh_thread_put(thread);
}

void sh_arm_fork_step(struct task_struct *child)
{
	struct debug_info *debug_info = &current->thread.debug;
	struct pt_regs *regs = task_pt_regs(child);

	if ((debug_info->bps_disabled || debug_info->wps_disabled) &&
	    !debug_info->suspended_step) {
		clear_tsk_thread_flag(child, TIF_SINGLESTEP);
		regs->pstate &= ~DBG_SPSR_SS;
	}
}

int sh_arm_inherit(struct sh_thread *child, const struct sh_thread *parent)
{
	const struct sh_callback *pc;
	const struct sh_return *pr;
	struct sh_callback *cc, **cc_tail = &child->callbacks;
	struct sh_return *cr, **cr_tail = &child->returns;

	for (pr = parent->returns; pr; pr = pr->next) {
		cr = kmalloc(sizeof(*cr), GFP_KERNEL);
		if (!cr)
			goto fail;
		*cr = *pr;
		cr->next = NULL;
		*cr_tail = cr;
		cr_tail = &cr->next;
		child->return_depth++;
		atomic_inc(&child->session->nr_returns);
	}
	for (pc = parent->callbacks; pc; pc = pc->next) {
		const struct sh_return *pbase;
		const struct sh_return *pwalk;
		struct sh_return *cbase;

		cc = kmalloc(sizeof(*cc), GFP_KERNEL);
		if (!cc)
			goto fail;
		*cc = *pc;
		pbase = pc->return_base;
		cbase = NULL;
		if (pbase) {
			pwalk = parent->returns;
			cr = child->returns;
			while (pwalk && pwalk != pbase) {
				pwalk = pwalk->next;
				cr = cr->next;
			}
			if (!pwalk) {
				kfree(cc);
				goto fail;
			}
			cbase = cr;
		}
		cc->return_base = cbase;
		cc->next = NULL;
		*cc_tail = cc;
		cc_tail = &cc->next;
		child->callback_depth++;
		atomic_inc(&child->session->nr_callbacks);
	}
	return 0;
fail:
	sh_callback_discard(child);
	sh_return_discard(child);
	return -ENOMEM;
}
