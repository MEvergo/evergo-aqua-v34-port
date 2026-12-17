/*
 * kernel/shadowhook/shadow_stub.c
 *
 * Encodes the entry trampoline into the shadow page at the hook offset,
 * and the stub body immediately after it.
 *
 * Layout (all ARM64 instructions = u32 words):
 *
 *   [page_off]                 ← hook VA within page
 *     BL  stub_body_va          (or LDR X16,#8; BLR X16 when >±128 MB)
 *     (pad / LDR+BLR operands)
 *
 *   [page_off + TRAMP_WORDS*4] ← stub_body_va
 *     stp  x29, x30, [sp, #-96]!     // frame + spill space
 *     stp  x0, x1,   [sp, #16]       // save x0-x7 (always; cheap)
 *     stp  x2, x3,   [sp, #32]
 *     stp  x4, x5,   [sp, #48]
 *     stp  x6, x7,   [sp, #64]
 *     str  x8,       [sp, #80]       // save syscall-nr slot
 *     mov  x0, #SHADOW_COOKIE        // hook identifier (low 16 bits)
 *     movk x0, #..., lsl #16         // hook identifier (high bits if needed)
 *     mov  x8, #__NR_shadowhook_ctl  // syscall number
 *     svc  #0                        // → sys_shadowhook_ctl(SHADOW_CMD_RECORD,…)
 *     ldp  x0, x1,   [sp, #16]       // restore x0-x7
 *     ldp  x2, x3,   [sp, #32]
 *     ldp  x4, x5,   [sp, #48]
 *     ldp  x6, x7,   [sp, #64]
 *     ldr  x8,       [sp, #80]
 *     ldp  x29, x30, [sp], #96       // pop frame
 *     <relocated original instruction>
 *     b    hook_va + 4               // back to function body
 *
 * When SHADOW_CAP_RET_HOOK:
 *   Before the relocated instruction, overwrite x30 with ret_trampoline_va.
 *   The ret_trampoline follows the stub body (see shadow_ret.c).
 *
 * SVC semantics inside stub:
 *   The stub is EL0 user code.  It issues svc #0 with x8 = __NR_shadowhook_ctl
 *   and x0 = packed hook cookie (phys_addr_of_shadow_page | page_off).
 *   shadow_syscall.c SHADOW_CMD_RECORD (cmd=4, internal) records the
 *   register snapshot from pt_regs and returns.
 *
 * ARM64 encoding quick reference used below:
 *   MOV  Xd, #imm16          = ORR Xd, XZR, #imm (or MOVZ for zero-extend)
 *   MOVZ Xd, #imm16, lsl #N  = 0xD2800000 | (N/16)<<21 | imm16<<5 | Xd
 *   MOVK Xd, #imm16, lsl #N  = 0xF2800000 | (N/16)<<21 | imm16<<5 | Xd
 *   STP  Xn, Xm, [Xd, #imm7*8] unsigned = 0xA9000000|(imm7<<15)|(Xm<<10)|(Xd<<5)|Xn
 *   STP  pre-index -96        = 0xA9BC0000 | ...  imm7=-12 (0x74 in 7-bit 2s-comp)
 *   LDP  post-index +96       = 0xA8C40000 | ...  imm7=+12
 *   STR  Xn, [Xd, #imm9*1]   = 0xF9000000 | (imm12/8 << 10) | (Xd<<5) | Xn
 *   LDR  Xn, [Xd, #imm12*8]  = 0xF9400000 | (imm12/8 << 10) | (Xd<<5) | Xn
 *   SVC  #0                   = 0xD4000001
 *   B    #off26               = 0x14000000 | ((off>>2)&0x03FFFFFF)
 *   BL   #off26               = 0x94000000 | ((off>>2)&0x03FFFFFF)
 */
#include <linux/kernel.h>
#include <linux/mm.h>
#include <linux/highmem.h>
#include <linux/slab.h>
#include <asm/page.h>

#include "shadowhook.h"
#include "shadow_stub.h"
#include "shadow_ret.h"

#define SHADOW_SVC_NR_LOW  (__NR_shadowhook_ctl & 0xFFFFU)
#define SHADOW_SVC_NR_HI   ((__NR_shadowhook_ctl >> 16) & 0xFFFFU)

/* ARM64 encodings */
#define A64_SVC0        0xD4000001U
#define A64_NOP         0xD503201FU
#define A64_RET         0xD65F03C0U

/*
 * STP Xn,Xm [sp,#off8]: unsigned offset variant.
 * off8 must be multiple of 8; imm7 = off8/8.
 */
static u32 stp_sp(int xn, int xm, int off8)
{
	unsigned int imm7 = (unsigned int)(off8 / 8) & 0x7FU;
	return 0xA9000000U | (imm7 << 15) | ((xm & 31) << 10) | (31 << 5) | (xn & 31);
}

/* STP Xn,Xm [sp, #-frame]!  — pre-index; imm7 is 2s-complement of frame/8 */
static u32 stp_sp_pre(int xn, int xm, int frame)
{
	unsigned int imm7 = (unsigned int)((-frame / 8)) & 0x7FU;
	return 0xA9800000U | (imm7 << 15) | ((xm & 31) << 10) | (31 << 5) | (xn & 31);
}

/* LDP Xn,Xm [sp, #off8]: unsigned offset */
static u32 ldp_sp(int xn, int xm, int off8)
{
	unsigned int imm7 = (unsigned int)(off8 / 8) & 0x7FU;
	return 0xA9400000U | (imm7 << 15) | ((xm & 31) << 10) | (31 << 5) | (xn & 31);
}

/* LDP Xn,Xm [sp], #frame  — post-index */
static u32 ldp_sp_post(int xn, int xm, int frame)
{
	unsigned int imm7 = (unsigned int)(frame / 8) & 0x7FU;
	return 0xA8C00000U | (imm7 << 15) | ((xm & 31) << 10) | (31 << 5) | (xn & 31);
}

/* STR Xn, [sp, #off8]: unsigned offset; off8 multiple of 8 */
static u32 str_sp(int xn, int off8)
{
	unsigned int imm12 = (unsigned int)(off8 / 8) & 0xFFFU;
	return 0xF9000000U | (imm12 << 10) | (31 << 5) | (xn & 31);
}

/* LDR Xn, [sp, #off8]: unsigned offset */
static u32 ldr_sp(int xn, int off8)
{
	unsigned int imm12 = (unsigned int)(off8 / 8) & 0xFFFU;
	return 0xF9400000U | (imm12 << 10) | (31 << 5) | (xn & 31);
}

/* MOVZ Xd, #imm16, lsl #shift (shift=0,16,32,48) */
static u32 movz(int xd, unsigned int imm16, int shift)
{
	return 0xD2800000U | ((unsigned)(shift / 16) << 21)
		| ((imm16 & 0xFFFFU) << 5) | (xd & 31);
}

/* MOVK Xd, #imm16, lsl #shift */
static u32 movk(int xd, unsigned int imm16, int shift)
{
	return 0xF2800000U | ((unsigned)(shift / 16) << 21)
		| ((imm16 & 0xFFFFU) << 5) | (xd & 31);
}

/* B to absolute target from from_va */
static u32 b_abs(unsigned long from_va, unsigned long to_va)
{
	long off = (long)(to_va - from_va);
	return 0x14000000U | (u32)((off >> 2) & 0x03FFFFFFL);
}

/* BL to absolute target */
static u32 bl_abs(unsigned long from_va, unsigned long to_va)
{
	long off = (long)(to_va - from_va);
	return 0x94000000U | (u32)((off >> 2) & 0x03FFFFFFL);
}

/* LDR X16, #8 (pc-relative: imm19=2 → offset=8) */
#define LDR_X16_8   (0x58000000U | (2U << 5) | 16U)
#define BLR_X16     0xD63F0200U

/* PC-relative LDR Xd, #imm_bytes */
static u32 ldr_pcrel(int xd, int imm_bytes)
{
	u32 imm19 = (u32)((imm_bytes >> 2) & 0x7FFFFU);
	return 0x58000000U | (imm19 << 5) | (xd & 31U);
}

static bool insn_is_pc_relative(u32 insn)
{
	if ((insn & 0x7C000000U) == 0x14000000U) return true; /* B/BL */
	if ((insn & 0xFF000010U) == 0x54000000U) return true; /* B.cond */
	if ((insn & 0x7E000000U) == 0x34000000U) return true; /* CBZ/CBNZ */
	if ((insn & 0x7E000000U) == 0x36000000U) return true; /* TBZ/TBNZ */
	if ((insn & 0x1F000000U) == 0x10000000U) return true; /* ADR/ADRP */
	if ((insn & 0x3B000000U) == 0x18000000U) return true; /* LDR literal */
	return false;
}

/*
 * Number of words reserved at [page_off] for the trampoline jump.
 * BL path uses 1 word; LDR+BLR path uses 4 words.  Reserve 4 always.
 */
#define TRAMP_WORDS  4

/*
 * Stub frame size: x29/x30 + x0-x7 + x8 = 10 regs = 80 bytes → round to 96.
 * Layout on stack (from new SP after stp pre-index):
 *   [sp +  0] = x29 (saved by stp pre-index)
 *   [sp +  8] = x30
 *   [sp + 16] = x0
 *   [sp + 24] = x1
 *   [sp + 32] = x2
 *   [sp + 40] = x3
 *   [sp + 48] = x4
 *   [sp + 56] = x5
 *   [sp + 64] = x6
 *   [sp + 72] = x7
 *   [sp + 80] = x8 (saved_syscall_nr)
 *   [sp + 88] = (pad)
 */
#define FRAME_SIZE   96

int shadow_stub_build(struct shadow_hook *hk, struct page *shadow_page,
		      unsigned int page_off)
{
	u32 *shadow;
	unsigned long hook_va    = hk->va;
	unsigned long hook_page  = hook_va & PAGE_MASK;
	u32  orig_insn           = (u32)hk->orig_insn;
	bool has_ret             = !!(hk->caps & SHADOW_CAP_RET_HOOK);
	unsigned long stub_off;   /* byte offset of stub body from page start */
	unsigned long stub_va;
	unsigned int  wi;         /* word index for trampoline */
	unsigned int  si;         /* word index for stub body */
	u64  cookie;
	long ret_va_long;

	if (insn_is_pc_relative(orig_insn))
		return -EILSEQ;

	/* Stub body begins right after trampoline slot. */
	stub_off = page_off + TRAMP_WORDS * 4;
	stub_va  = hook_page + stub_off;

	/* Cookie = phys_addr_of_shadow_page | page_off: 48-bit max */
	cookie = (u64)page_to_phys(shadow_page) | (u64)(page_off & 0xFFFU);

	/*
	 * kmap: shadow page content already copied from original.
	 * We overwrite only the trampoline slot and append the stub body
	 * beyond it; the rest of the page remains a faithful copy.
	 */
	shadow = kmap(shadow_page);

	/* ---- Trampoline at page_off ---- */
	wi = page_off / 4;
	if ((long)(stub_va - hook_va) >= -(128L << 20) &&
	    (long)(stub_va - hook_va) <   (128L << 20)) {
		shadow[wi++] = bl_abs(hook_va, stub_va);
		shadow[wi++] = A64_NOP;
		shadow[wi++] = A64_NOP;
		shadow[wi++] = A64_NOP;
	} else {
		/* LDR X16, #8; BLR X16; .xword stub_va */
		shadow[wi++] = LDR_X16_8;
		shadow[wi++] = BLR_X16;
		shadow[wi++] = (u32)(stub_va & 0xFFFFFFFFU);
		shadow[wi++] = (u32)(stub_va >> 32);
	}

	/* ---- Stub body ---- */
	si = stub_off / 4;

	/* stp x29, x30, [sp, #-FRAME_SIZE]! */
	shadow[si++] = stp_sp_pre(29, 30, FRAME_SIZE);

	/* stp x0,x1 [sp,#16]; stp x2,x3 [sp,#32]; ... */
	shadow[si++] = stp_sp(0, 1, 16);
	shadow[si++] = stp_sp(2, 3, 32);
	shadow[si++] = stp_sp(4, 5, 48);
	shadow[si++] = stp_sp(6, 7, 64);
	shadow[si++] = str_sp(8, 80);

	/* Load cookie into x0: MOVZ + MOVK as needed */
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

	/* Restore x0-x8 */
	shadow[si++] = ldp_sp(0, 1, 16);
	shadow[si++] = ldp_sp(2, 3, 32);
	shadow[si++] = ldp_sp(4, 5, 48);
	shadow[si++] = ldp_sp(6, 7, 64);
	shadow[si++] = ldr_sp(8, 80);

	/* ldp x29, x30, [sp], #FRAME_SIZE */
	shadow[si++] = ldp_sp_post(29, 30, FRAME_SIZE);

	/*
	 * SHADOW_CAP_RET_HOOK:
	 *
	 * The caller LR currently sits at [sp+8] inside this frame (spilled
	 * by the stp above and NOT yet popped — the pop comes last).  Emit,
	 * before the frame pop:
	 *
	 *   ldr  x17, [sp, #8]        // caller LR
	 *   movz x16, #slot_va[0:15]  // per-hook saved-LR slot (in shadow page)
	 *   movk x16, #slot_va[16:31], lsl #16
	 *   movk x16, #slot_va[32:47], lsl #32
	 *   str  x17, [x16]            // persist caller LR
	 *   movz x30, #ret_tramp_va[0:15]  // redirect function returns
	 *   movk x30, ... (lsl #16/#32/#48)
	 *
	 * then pop the frame and fall into the relocated insn + B back.
	 *
	 * Recursive/re-entrant calls to the same hooked function will
	 * overwrite the single saved-LR slot; the design document marks
	 * re-entrancy as a known limitation (per-thread LR stack listed as
	 * future work).  Reject RET_HOOK installs when recursion is possible
	 * at this layer is impossible, so we accept the constraint.
	 */
	if (has_ret) {
		/*
		 * Phase 1: emit x16/x17/x30 sequence without knowing
		 * ret_tramp_off yet; use NOP placeholders and patch after.
		 * Simpler: emit the fixed 7-word sequence (ldr+3×movk+str+
		 * movz+3×movk = worst-case 9 words) then read si for offset.
		 * But slot_va uses hk->ret_lr_slot_off which shadow_ret_build
		 * will set.  Order of operations:
		 *   a) emit x30 override sequence (slot_va unknown → 0s);
		 *   b) note si_after as ret_tramp_off;
		 *   c) call shadow_ret_build (sets hk->ret_lr_slot_off);
		 *   d) patch slot_va words in shadow[] using hk->ret_lr_slot_off.
		 */
		unsigned int  si_x16_start;
		unsigned long ret_tramp_va;
		unsigned long slot_va;
		long ret_body_ret;
		unsigned int  patch_si;

		/* ldr x17, [sp, #8] */
		shadow[si++] = ldr_sp(17, 8);

		/* movz/movk x16 = slot_va placeholder (0) → patch after */
		si_x16_start = si;
		shadow[si++] = movz(16, 0, 0);
		shadow[si++] = movk(16, 0, 16);
		shadow[si++] = movk(16, 0, 32);
		shadow[si++] = movk(16, 0, 48);

		/* str x17, [x16, #0] */
		shadow[si++] = 0xF9000000U | (0 << 10) | (16 << 5) | 17;

		/*
		 * ret_tramp_off is right after all x30 override words.
		 * We always emit 4 words for x30 (movz + 3 movk).
		 * si is currently at: (ldr + 4 for x16 + str) = 6 words
		 * past stub body; x30 sequence adds 4 more → si+4 → tramp.
		 */
		shadow[si++] = movz(30, 0, 0);   /* patch below */
		shadow[si++] = movk(30, 0, 16);
		shadow[si++] = movk(30, 0, 32);
		shadow[si++] = movk(30, 0, 48);

		ret_tramp_va = hook_page + (unsigned long)(si * 4);

		/* Now build ret_trampoline (this sets hk->ret_lr_slot_off) */
		ret_body_ret = shadow_ret_build(hk, (void *)shadow,
						(unsigned long)(si * 4), cookie);
		if (ret_body_ret < 0) {
			kunmap(shadow_page);
			return (int)ret_body_ret;
		}

		slot_va = hook_page + hk->ret_lr_slot_off;

		/* Patch x16 = slot_va */
		patch_si = si_x16_start;
		shadow[patch_si++] = movz(16, (unsigned int)(slot_va & 0xFFFFU), 0);
		shadow[patch_si++] = movk(16, (unsigned int)((slot_va >> 16) & 0xFFFFU), 16);
		shadow[patch_si++] = movk(16, (unsigned int)((slot_va >> 32) & 0xFFFFU), 32);
		shadow[patch_si  ] = movk(16, (unsigned int)((slot_va >> 48) & 0xFFFFU), 48);

		/* Patch x30 = ret_tramp_va */
		patch_si = si_x16_start + 5; /* after str x17 */
		shadow[patch_si++] = movz(30, (unsigned int)(ret_tramp_va & 0xFFFFU), 0);
		shadow[patch_si++] = movk(30, (unsigned int)((ret_tramp_va >> 16) & 0xFFFFU), 16);
		shadow[patch_si++] = movk(30, (unsigned int)((ret_tramp_va >> 32) & 0xFFFFU), 32);
		shadow[patch_si  ] = movk(30, (unsigned int)((ret_tramp_va >> 48) & 0xFFFFU), 48);
	}

	/* Relocated original instruction */
	shadow[si++] = orig_insn;

	/* B back to hook_va + 4 */
	{
		unsigned long cur_va = hook_page + (unsigned long)(si * 4);
		shadow[si++] = b_abs(cur_va, hook_va + 4);
	}

	kunmap(shadow_page);
	return 0;
}

void shadow_stub_destroy(struct shadow_hook *hk)
{
	/* Stub lives in shadow_page; freed by shadow_mm_release. */
}
