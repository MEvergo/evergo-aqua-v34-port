/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _LINUX_SHADOWHOOK_H
#define _LINUX_SHADOWHOOK_H

#include <linux/types.h>

struct task_struct;
struct mm_struct;

#ifdef CONFIG_SHADOW_HOOK
void shadowhook_invalidate_range(struct mm_struct *mm, unsigned long start,
				unsigned long end);
void shadowhook_task_fork(struct task_struct *task);
void shadowhook_task_exit(struct task_struct *task, bool group_dead);
void shadowhook_task_exec(struct task_struct *task);
#else
static inline void shadowhook_invalidate_range(struct mm_struct *mm,
		unsigned long start, unsigned long end) { }
static inline void shadowhook_task_fork(struct task_struct *task) { }
static inline void shadowhook_task_exit(struct task_struct *task, bool group_dead) { }
static inline void shadowhook_task_exec(struct task_struct *task) { }
#endif

#endif
