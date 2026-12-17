/*
 * kernel/shadowhook/shadow_ret.c
 *
 * ret_trampoline for SHADOW_CAP_RET_HOOK.
 *
 * Entered when the hooked function executes RET: the entry stub replaced
 * x30 with this VA.  Saves x0/x1, records return values via syscall,
 * restores x0/x1, then loads the real caller LR from the per-hook
 * saved-LR slot (hk->ret_lr_slot_off) and RETurns.
 *
 * Layout emitted at shadow_kva + ret_off:
 *
 *   stp  x0,  x1,  [sp, #-16]!      // save return value regs
 *   mov  x0, #cookie                  // hook identifier (MOVZ/MOVK)
 *   mov  x8, #__NR_shadowhook_ctl
 *   svc  #0                           // kernel records x0/x1 from pt_regs
 *   ldp  x0,  x1,  [sp], #16         // restore return values
 *   movz x16, #slot_va[0:15]          // per-hook saved-LR slot
 *   movk x16, ...
 *   ldr  x30, [x16]                   // restore real caller LR
 *   ret                               // return to real caller
 */
#include <linux/kernel.h>
#include <linux/mm.h>
#include <linux/types.h>
#include <asm/page.h>

#include "shadowhook.h"
#include "shadow_ret.h"

#define SHADOW_SVC_NR_LOW  (__NR_shadowhook_ctl & 0xFFFFU)
#define SHADOW_SVC_NR_HI   ((__NR_shadowhook_ctl >> 16) & 0xFFFFU)
#define A64_SVC0           0xD4000001U
#define A64_RET            0xD65F03C0U

static u32 stp_sp_pre_8(int xn, int xm)
{
	/* stp Xn,Xm [sp,#-16]! : imm7 = -2 (0x7E in 7-bit 2s-comp) */
	return 0xA9800000U | (0x7EU << 15) | ((xm & 31) << 10) | (31 << 5) | (xn & 31);
}

static u32 ldp_sp_post_8(int xn, int xm)
{
	/* ldp Xn,Xm [sp],#16 : imm7 = +2 */
	return 0xA8C00000U | (0x02U << 15) | ((xm & 31) << 10) | (31 << 5) | (xn & 31);
}

static u32 movz(int xd, unsigned int imm16, int shift)
{
	return 0xD2800000U | ((unsigned)(shift / 16) << 21)
		| ((imm16 & 0xFFFFU) << 5) | (xd & 31);
}

static u32 movk(int xd, unsigned int imm16, int shift)
{
	return 0xF2800000U | ((unsigned)(shift / 16) << 21)
		| ((imm16 & 0xFFFFU) << 5) | (xd & 31);
}

/* LDR X30, [X16, #0] */
#define LDR_X30_X16  (0xF9400000U | (0 << 10) | (16 << 5) | 30)

/*
 * Emit ret_trampoline.
 * shadow_kva points to the mapping base of the shadow page (kmap result);
 * ret_off is the byte offset within the page where emission starts.
 * Returns bytes emitted or negative errno.
 */
long shadow_ret_build(struct shadow_hook *hk, void *shadow_kva,
		      unsigned long ret_off, u64 cookie)
{
	u32 *shadow  = (u32 *)shadow_kva;
	unsigned int si = (unsigned int)(ret_off / 4);
	unsigned long slot_va;
	unsigned long hook_page = hk->va & PAGE_MASK;

	/* Allocate the saved-LR slot: 8 bytes at end of trampoline + 4 pad,
	 * placed two words after the RET instruction.  Determined once here
	 * and stored in hk so the entry stub can reference it. */
	hk->ret_lr_slot_off = ret_off + 20 * 4; /* 20 insns max below + 1 pad */
	slot_va = hook_page + hk->ret_lr_slot_off;

	/* stp x0, x1, [sp, #-16]! */
	shadow[si++] = stp_sp_pre_8(0, 1);

	/* mov x0, #cookie */
	shadow[si++] = movz(0, (unsigned int)(cookie & 0xFFFFU), 0);
	if (cookie >> 16)
		shadow[si++] = movk(0, (unsigned int)((cookie >> 16) & 0xFFFFU), 16);
	if (cookie >> 32)
		shadow[si++] = movk(0, (unsigned int)((cookie >> 32) & 0xFFFFU), 32);
	if (cookie >> 48)
		shadow[si++] = movk(0, (unsigned int)((cookie >> 48) & 0xFFFFU), 48);

	/* mov x8, #__NR_shadowhook_ctl */
	shadow[si++] = movz(8, SHADOW_SVC_NR_LOW, 0);
	if (SHADOW_SVC_NR_HI)
		shadow[si++] = movk(8, SHADOW_SVC_NR_HI, 16);

	/* svc #0 */
	shadow[si++] = A64_SVC0;

	/* ldp x0, x1, [sp], #16 */
	shadow[si++] = ldp_sp_post_8(0, 1);

	/* movz/movk x16 = slot_va */
	shadow[si++] = movz(16, (unsigned int)(slot_va & 0xFFFFU), 0);
	shadow[si++] = movk(16, (unsigned int)((slot_va >> 16) & 0xFFFFU), 16);
	shadow[si++] = movk(16, (unsigned int)((slot_va >> 32) & 0xFFFFU), 32);
	if (slot_va >> 48)
		shadow[si++] = movk(16, (unsigned int)((slot_va >> 48) & 0xFFFFU), 48);

	/* ldr x30, [x16] */
	shadow[si++] = LDR_X30_X16;

	/* ret */
	shadow[si++] = A64_RET;

	/* NOP pad so ret_lr_slot_off is never within instruction stream */
	shadow[si++] = 0xD503201FU; /* NOP */
	shadow[si++] = 0xD503201FU;

	/* saved-LR slot: 8-byte slot initialized to 0 */
	shadow[si++] = 0;
	shadow[si++] = 0;

	return (long)(si * 4) - (long)ret_off;
}
