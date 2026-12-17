/*
 * kernel/shadowhook/shadow_mm.c
 *
 * Page lifecycle for one hook:
 *   pin original page → allocate shadow page → copy → build stub →
 *   install execute-only PTE over target address.
 *
 * XOM PTE recipe for ARM64:
 *   Start from PAGE_READONLY_EXEC (_PAGE_DEFAULT | PTE_USER | PTE_RDONLY |
 *   PTE_NG | PTE_PXN) then:
 *     - clear PTE_USER  → AP[1]=0: EL0 data reads fault
 *     - clear PTE_PXN   → already clear in PAGE_READONLY_EXEC
 *     - UXN stays 0     → EL0 instruction fetch allowed
 *     - set  PTE_SPECIAL→ vm_normal_page returns NULL; zap/GUP/fork skip
 *     - retarget frame  → shadow page PFN
 *     - keep PTE_NG     → per-ASID TLB invalidation on flush
 */
#include <linux/kernel.h>
#include <linux/mm.h>
#include <linux/highmem.h>
#include <linux/pagemap.h>
#include <linux/slab.h>
#include <linux/mmu_notifier.h>
#include <linux/atomic.h>
#include <asm/pgtable.h>
#include <asm/pgtable-prot.h>
#include <asm/tlbflush.h>
#include <asm/cacheflush.h>

#include "shadowhook.h"
#include "shadow_mm.h"
#include "shadow_table.h"
#include "shadow_stub.h"

/*
 * Build the execute-only pte for the shadow page.
 * PAGE_READONLY_EXEC = _PAGE_DEFAULT | PTE_USER | PTE_RDONLY | PTE_NG | PTE_PXN
 * We want:                                 ^clear                           ^clear
 * We also want PTE_SPECIAL (bit 56) so the page is invisible to rmap/GUP.
 */
static pte_t sh_build_xom_pte(struct shadow_hook *hk, unsigned long addr)
{
	pgprot_t prot;
	pte_t pte;

	/*
	 * Preserve memory-type attributes from the original pte (bits [4:2]
	 * PTE_ATTRINDX), nG, AF, shareability. Overlay XOM permission bits.
	 */
	prot = __pgprot(
		  PTE_TYPE_PAGE                        /* valid, page descriptor  */
		| PTE_AF                               /* access flag             */
		| (pte_val(hk->saved_pte) & PTE_SHARED)   /* SH[1:0]             */
		| (pte_val(hk->saved_pte) & PTE_ATTRINDX_MASK) /* MT            */
		| PTE_NG                               /* non-global (per-ASID)   */
		| PTE_RDONLY                           /* AP[2]=1 → no writes     */
		| PTE_PXN                              /* EL1 no-execute          */
		/* PTE_USER (AP[1]) deliberately absent → EL0 data reads fault   */
		/* PTE_UXN absent → EL0 instruction fetch allowed                 */
		| PTE_SPECIAL                          /* hide from rmap/GUP/fork */
	);

	pte = pfn_pte(page_to_pfn(hk->shadow_page), prot);
	return pte;
}

/*
 * Walk page tables to find the pte_t * for addr in mm.
 * Caller holds mmap_sem read and the page-table spinlock for the pte.
 * Returns NULL if no pte exists or the page is not present.
 */
static pte_t *sh_find_pte(struct mm_struct *mm, unsigned long addr,
			   spinlock_t **ptlp)
{
	pgd_t *pgd;
	pud_t *pud;
	pmd_t *pmd;
	pte_t *ptep;

	pgd = pgd_offset(mm, addr);
	if (pgd_none(*pgd) || pgd_bad(*pgd))
		return NULL;

	pud = pud_offset(pgd, addr);
	if (pud_none(*pud) || pud_bad(*pud))
		return NULL;

	pmd = pmd_offset(pud, addr);
	if (pmd_none(*pmd) || pmd_bad(*pmd))
		return NULL;

	ptep = pte_offset_map_lock(mm, pmd, addr, ptlp);
	if (!pte_present(*ptep)) {
		pte_unmap_unlock(ptep, *ptlp);
		return NULL;
	}
	return ptep;
}

/*
 * Pin the page at hk->va, allocate a shadow copy, patch the trampoline
 * into it, then atomically swap the page-table entry to execute-only.
 */
int shadow_mm_prepare(struct shadow_hook *hk)
{
	struct mm_struct *mm = hk->mm;
	struct vm_area_struct *vma;
	struct page *orig_pages[1];
	spinlock_t *ptl;
	pte_t *ptep, shadow_pte;
	int ret;

	/* Must be a 64-bit (non-compat) mm. */
	if (is_compat_task())
		return -EPERM;

	down_read(&mm->mmap_sem);

	vma = find_vma(mm, hk->va);
	if (!vma || vma->vm_start > hk->va ||
	    !(vma->vm_flags & VM_EXEC)) {
		up_read(&mm->mmap_sem);
		return -EINVAL;
	}

	/* GUP the original page while pte is still readable. */
	ret = get_user_pages(hk->va & PAGE_MASK, 1,
			     FOLL_GET, orig_pages, NULL);
	if (ret != 1) {
		up_read(&mm->mmap_sem);
		return ret < 0 ? ret : -EFAULT;
	}
	hk->orig_page = orig_pages[0];
	hk->orig_pa   = page_to_phys(hk->orig_page);

	/* Allocate the shadow page. */
	hk->shadow_page = alloc_page(GFP_KERNEL);
	if (!hk->shadow_page) {
		put_page(hk->orig_page);
		up_read(&mm->mmap_sem);
		return -ENOMEM;
	}

	/* Copy original page content into shadow. */
	{
		void *orig_kva = kmap(hk->orig_page);

		shadow_kva = kmap_atomic(hk->shadow_page);
		memcpy(shadow_kva, orig_kva, PAGE_SIZE);
		kunmap_atomic(shadow_kva);
		kunmap(hk->orig_page);
	}

	/* Patch trampoline bytes into shadow page at target offset. */
	ret = shadow_stub_build(hk, hk->shadow_page,
				hk->va & ~PAGE_MASK);
	if (ret < 0)
		goto err_free_shadow;

	/*
	 * Flush D-cache and I-cache over the shadow page's kernel alias so
	 * the CPU observes the patched instructions when the pte is live.
	 */
	{
		unsigned long kva = (unsigned long)page_address(hk->shadow_page);
		flush_icache_range(kva, kva + PAGE_SIZE);
	}

	/* Find the existing pte; take the page-table spinlock. */
	ptep = sh_find_pte(mm, hk->va & PAGE_MASK, &ptl);
	if (!ptep) {
		ret = -EFAULT;
		goto err_free_shadow;
	}

	hk->saved_pte  = *ptep;
	shadow_pte     = sh_build_xom_pte(hk, hk->va & PAGE_MASK);
	hk->shadow_pte = shadow_pte;

	set_pte_at(mm, hk->va & PAGE_MASK, ptep, shadow_pte);
	pte_unmap_unlock(ptep, ptl);

	/* Flush the stale TLB entry for this mm:va. */
	flush_tlb_page(vma, hk->va & PAGE_MASK);

	up_read(&mm->mmap_sem);
	return 0;

err_free_shadow:
	__free_page(hk->shadow_page);
	hk->shadow_page = NULL;
	put_page(hk->orig_page);
	hk->orig_page = NULL;
	up_read(&mm->mmap_sem);
	return ret;
}

/*
 * Restore the original pte and free all associated pages.
 * Called from the uninstall syscall path; mm is still live.
 */
void shadow_mm_release(struct shadow_hook *hk)
{
	struct mm_struct *mm = hk->mm;
	struct vm_area_struct *vma;
	spinlock_t *ptl;
	pte_t *ptep;

	down_read(&mm->mmap_sem);

	vma = find_vma(mm, hk->va);

	ptep = sh_find_pte(mm, hk->va & PAGE_MASK, &ptl);
	if (ptep) {
		/*
		 * Only restore if the pte still matches what we installed;
		 * a concurrent munmap may have already zapped it.
		 */
		if (pte_val(*ptep) == pte_val(hk->shadow_pte)) {
			set_pte_at(mm, hk->va & PAGE_MASK, ptep,
				   hk->saved_pte);
			if (vma)
				flush_tlb_page(vma, hk->va & PAGE_MASK);
		}
		pte_unmap_unlock(ptep, ptl);
	}

	up_read(&mm->mmap_sem);

	put_page(hk->orig_page);
	__free_page(hk->shadow_page);
	hk->orig_page   = NULL;
	hk->shadow_page = NULL;
}
