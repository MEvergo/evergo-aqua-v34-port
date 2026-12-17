/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __KERNEL_SHADOWHOOK_TABLE_H
#define __KERNEL_SHADOWHOOK_TABLE_H

#include "shadowhook.h"

void shadow_table_init(void);
struct shadow_hook *shadow_table_lookup_locked(struct mm_struct *mm,
					       unsigned long va);

int  shadow_table_insert(struct shadow_hook *hk);
void shadow_table_remove(struct shadow_hook *hk);

/* Exact lookup, RCU-safe for the fault path. */
struct shadow_hook *shadow_table_lookup(struct mm_struct *mm,
					unsigned long va);

/* For copy_pte_range: non-NULL pte is the pte to map in the child. */
bool shadow_table_child_pte(struct mm_struct *src_mm, unsigned long addr,
			     pte_t *out);

/* Release every hook of this mm; returns number released. */
int  shadow_table_release_mm(struct mm_struct *mm);

/* Lookup by phys-based cookie, within current->mm. */
struct shadow_hook *shadow_table_lookup_cookie(u64 cookie);

#endif
