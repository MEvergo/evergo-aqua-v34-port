/*
 * kernel/shadowhook/shadow_table.c
 *
 * Hook table: (mm, va) → struct shadow_hook *.
 *
 * 256-bucket hash protected by a spinlock.  Write path: install/uninstall
 * syscall handlers.  Read path: data-abort fault emulation and fork
 * copy_pte_range intercept.
 */
#include <linux/kernel.h>
#include <linux/mm.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/hashtable.h>
#include <linux/mmu_notifier.h>
#include <linux/atomic.h>
#include <asm/pgtable.h>

#include "shadowhook.h"
#include "shadow_table.h"
#include "shadow_mm.h"

#define SH_TABLE_BITS  8
static DEFINE_HASHTABLE(sh_table, SH_TABLE_BITS);
static DEFINE_SPINLOCK(sh_table_lock);

/* Per-mm mmu_notifier for automatic release when the mm goes away. */
struct sh_mm_ctx {
	struct mmu_notifier mn;
};

static void sh_mn_release(struct mmu_notifier *mn, struct mm_struct *mm)
{
	shadow_table_release_mm(mm);
}

static const struct mmu_notifier_ops sh_mn_ops = {
	.release = sh_mn_release,
};

static int sh_ensure_notifier(struct mm_struct *mm)
{
	struct sh_mm_ctx *ctx = kzalloc(sizeof(*ctx), GFP_KERNEL);

	if (!ctx)
		return -ENOMEM;
	ctx->mn.ops = &sh_mn_ops;
	return mmu_notifier_register(&ctx->mn, mm);
}

static u32 sh_key(struct mm_struct *mm, unsigned long va)
{
	return hash_32((u32)((uintptr_t)mm ^ (va >> PAGE_SHIFT)), SH_TABLE_BITS);
}

void shadow_table_init(void)
{
	hash_init(sh_table);
}

/*
 * Caller must not hold sh_table_lock.  Returns -EEXIST if a hook for
 * this (mm, page-aligned va) is already installed.
 */
int shadow_table_insert(struct shadow_hook *hk)
{
	unsigned long flags;
	bool is_first;
	int ret = 0;

	spin_lock_irqsave(&sh_table_lock, flags);
	if (shadow_table_lookup_locked(hk->mm, hk->va)) {
		ret = -EEXIST;
	} else {
		hash_add(sh_table, &hk->node, sh_key(hk->mm, hk->va));
	}
	spin_unlock_irqrestore(&sh_table_lock, flags);

	if (ret)
		return ret;

	is_first = (atomic_long_inc_return(&hk->mm->shadow_hook_count) == 1);
	if (is_first)
		sh_ensure_notifier(hk->mm);

	return 0;
}

void shadow_table_remove(struct shadow_hook *hk)
{
	unsigned long flags;

	spin_lock_irqsave(&sh_table_lock, flags);
	hash_del(&hk->node);
	spin_unlock_irqrestore(&sh_table_lock, flags);
	atomic_long_dec(&hk->mm->shadow_hook_count);
}

/*
 * Must be called with sh_table_lock held.
 */
struct shadow_hook *shadow_table_lookup_locked(struct mm_struct *mm,
					       unsigned long va)
{
	struct shadow_hook *hk;

	hash_for_each_possible(sh_table, hk, node, sh_key(mm, va)) {
		if (hk->mm == mm && hk->va == (va & PAGE_MASK))
			return hk;
	}
	return NULL;
}

struct shadow_hook *shadow_table_lookup(struct mm_struct *mm, unsigned long va)
{
	struct shadow_hook *hk;
	unsigned long flags;

	spin_lock_irqsave(&sh_table_lock, flags);
	hk = shadow_table_lookup_locked(mm, va);
	spin_unlock_irqrestore(&sh_table_lock, flags);
	return hk;
}

bool shadow_table_child_pte(struct mm_struct *src_mm, unsigned long addr,
			    pte_t *out)
{
	struct shadow_hook *hk;
	unsigned long flags;

	if (!atomic_long_read(&src_mm->shadow_hook_count))
		return false;

	spin_lock_irqsave(&sh_table_lock, flags);
	hk = shadow_table_lookup_locked(src_mm, addr);
	if (hk) {
		*out = hk->saved_pte;
		spin_unlock_irqrestore(&sh_table_lock, flags);
		return true;
	}
	spin_unlock_irqrestore(&sh_table_lock, flags);
	return false;
}

/*
 * Called from sh_mn_release on mm teardown.  Page tables are already
 * being torn down so we skip PTE restore; just drop all pages and records.
 */
struct shadow_hook *shadow_table_lookup_cookie(u64 cookie)
{
	struct shadow_hook *hk;
	struct mm_struct *mm = current->mm;
	unsigned long flags;
	int bkt;

	spin_lock_irqsave(&sh_table_lock, flags);
	hash_for_each(sh_table, bkt, hk, node) {
		if (hk->mm == mm && hk->cookie == cookie) {
			spin_unlock_irqrestore(&sh_table_lock, flags);
			return hk;
		}
	}
	spin_unlock_irqrestore(&sh_table_lock, flags);
	return NULL;
}

int shadow_table_release_mm(struct mm_struct *mm)
{
	struct shadow_hook *hk;
	struct hlist_node *tmp;
	int bkt, count = 0;
	unsigned long flags;

	spin_lock_irqsave(&sh_table_lock, flags);
	hash_for_each_safe(sh_table, bkt, tmp, hk, node) {
		if (hk->mm != mm)
			continue;
		hash_del(&hk->node);
		spin_unlock_irqrestore(&sh_table_lock, flags);

		if (hk->orig_page)
			put_page(hk->orig_page);
		if (hk->shadow_page)
			__free_page(hk->shadow_page);
		kfree(hk->ring);
		kfree(hk);
		count++;

		spin_lock_irqsave(&sh_table_lock, flags);
	}
	spin_unlock_irqrestore(&sh_table_lock, flags);
	return count;
}
