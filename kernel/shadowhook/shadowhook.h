#ifndef _LINUX_SHADOWHOOK_H
#define _LINUX_SHADOWHOOK_H

#include <linux/types.h>
#include <asm/pgtable-types.h>
#include <asm/ptrace.h>

struct mm_struct;
struct page;
struct vm_area_struct;

#ifdef CONFIG_SHADOW_HOOK

struct shadow_hook {
	struct mm_struct *mm;
	unsigned long va;		/* target_va */
	unsigned int caps;
	struct page *orig_page;		/* pinned original page */
	struct page *shadow_page;	/* kernel-private patched copy */
	unsigned long orig_pa;		/* page_to_phys(orig_page) */
	pte_t saved_pte;		/* original mapping, restored on unhook */
	pte_t shadow_pte;		/* installed execute-only pte */
	unsigned long stub_va;		/* ret_trampoline VA in target mm */
	unsigned long orig_insn;
	u64 cookie;			/* phys(shadow_page)|page_off, used in SVC */
	unsigned long ret_lr_slot_off;	/* byte offset in shadow page of saved-LR slot */
	unsigned int ring_head;
	unsigned int ring_tail;
	u64 ring_seq;
	struct shadow_record *ring;	/* SHADOW_RING_DEPTH entries */
	struct hlist_node node;		/* mm's hook list */
};

#endif /* CONFIG_SHADOW_HOOK */
#endif /* _LINUX_SHADOWHOOK_H */
