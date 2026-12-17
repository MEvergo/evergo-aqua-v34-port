/* SPDX-License-Identifier: GPL-2.0 */
#include <linux/errno.h>
#include <linux/slab.h>

#include "internal.h"

static struct sh_return *sh_return_alloc(struct sh_thread *thread)
{
	struct sh_return *ret;

	ret = thread->free_returns;
	if (ret)
		thread->free_returns = ret->next;
	else
		ret = kmalloc(sizeof(*ret), GFP_KERNEL);
	return ret;
}

static void sh_return_cache(struct sh_thread *thread, struct sh_return *ret)
{
	ret->next = thread->free_returns;
	thread->free_returns = ret;
}

static void sh_return_free(struct sh_thread *thread, struct sh_return *ret)
{
	thread->return_depth--;
	atomic_dec(&thread->session->nr_returns);
	sh_return_cache(thread, ret);
}

int sh_return_push(struct sh_thread *thread, struct pt_regs *regs)
{
	struct sh_return *ret;

	ret = sh_return_alloc(thread);
	if (!ret)
		return -ENOMEM;

	ret->lr = regs->regs[30];
	ret->sp = regs->sp;
	ret->next = thread->returns;
	thread->returns = ret;
	thread->return_depth++;
	atomic_inc(&thread->session->nr_returns);
	regs->regs[30] = thread->session->return_gate;
	return 0;
}

int sh_return_pop(struct sh_thread *thread, struct pt_regs *regs)
{
	struct sh_return *ret, *next, *boundary = NULL;

	/* Do not consume an outer call while an interrupted callback is live. */
	if (thread->callbacks)
		boundary = thread->callbacks->return_base;
	for (ret = thread->returns; ret && ret != boundary; ret = ret->next)
		if (ret->sp == regs->sp)
			break;
	if (!ret || ret == boundary)
		return 0;

	next = ret->next;
	/* Drop younger calls abandoned by a longjmp before restoring this one. */
	while (thread->returns != next) {
		ret = thread->returns;
		thread->returns = ret->next;
		sh_return_free(thread, ret);
	}

	/* Tail chains preserve the gate in LR and deliberately visit it again. */
	if (ret->lr == thread->session->return_gate) {
		regs->pc = thread->session->return_gate;
		regs->regs[30] = thread->session->return_gate;
	} else {
		regs->pc = ret->lr;
		regs->regs[30] = ret->lr;
	}
	return 1;
}

void sh_return_discard(struct sh_thread *thread)
{
	struct sh_return *ret;

	while (thread->returns) {
		ret = thread->returns;
		thread->returns = ret->next;
		sh_return_free(thread, ret);
	}
	while (thread->free_returns) {
		ret = thread->free_returns;
		thread->free_returns = ret->next;
		kfree(ret);
	}
}
