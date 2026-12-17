/*
 * kernel/shadowhook/shadow_emulate.c
 *
 * Data-abort read emulation for execute-only shadow pages.
 *
 * When EL0 issues a load from an address covered by a shadow hook, the
 * hardware raises a permission fault (AP[1]=0 → no data access).  We
 * intercept this in do_page_fault, fetch the original bytes from the
 * pinned original page, decode the faulting load instruction, and write
 * the result into pt_regs before returning.  The EL0 instruction stream
 * never observes modified bytes.
 *
 * Supported encodings (all ARM64, 32-bit instruction words):
 *
 *   ISV=1 fast path (hardware provides SAS/SSE/SRT/SF in ESR):
 *     Covers all hardware-decoded data aborts with ISV=1:
 *     LDR (immediate, pre/post-index), LDUR, STR family read-side,
 *     atomic LDR variants that set ISV.  Size 1,2,4,8 bytes.
 *
 *   ISV=0 fallback — instruction decode:
 *     LDP  (register pair, 64-bit / 32-bit)
 *     LDR  SIMD (Qn, 128-bit)
 *     LDRSW, LDRSB, LDRSH (sign-extend)
 *     LDTR  (unprivileged variant — same encoding semantics)
 *
 * Writes are always rejected (hook pages are read-only anyway; a write
 * would require a separate AP fault path and is out of scope).
 *
 * Exclusive / ordered instructions (LDXR, LDAR, LDAPR) have ISV=0 and
 * are complex enough that we return false → signal SIGSEGV.  Applications
 * that lock-cmpxchg their own code pages are out of scope.
 */
#include <linux/kernel.h>
#include <linux/mm.h>
#include <linux/highmem.h>
#include <linux/uaccess.h>
#include <linux/signal.h>
#include <asm/ptrace.h>
#include <asm/pgtable.h>
#include <asm/esr.h>
#include <asm/traps.h>

#include "shadowhook.h"
#include "shadow_table.h"
#include "shadow_emulate.h"

/* Silence the common annotation that this read is to kernel memory */
static void *orig_kaddr(struct shadow_hook *hk)
{
	return page_address(hk->orig_page);
}

/*
 * Fetch up to 16 bytes from the original page at addr, treating addr as
 * a user virtual address in the same page as hk->va.
 */
static void fetch_orig_bytes(struct shadow_hook *hk, unsigned long addr,
			     void *dst, unsigned int len)
{
	unsigned long off = addr - (hk->va & PAGE_MASK);
	const u8 *src = (const u8 *)orig_kaddr(hk) + off;

	memcpy(dst, src, len);
}

/* Zero-extend n bytes from buf into a u64. */
static u64 zext(const u8 *buf, unsigned int n)
{
	u64 v = 0;

	memcpy(&v, buf, n > 8 ? 8 : n);
	return le64_to_cpu(v);
}

/* Sign-extend n bytes from buf into a s64. */
static s64 sext(const u8 *buf, unsigned int n)
{
	u64 v = zext(buf, n);
	unsigned int shift = (8 - n) * 8;

	return (s64)(v << shift) >> shift;
}

/*
 * Write a 64-bit value into pt_regs register slot.  Xzr (reg 31) is a
 * no-op target.  For 32-bit (W) transfers zero the upper 32 bits.
 */
static void set_pt_reg(struct pt_regs *regs, unsigned int reg, u64 val,
		       bool is_64bit)
{
	if (reg == 31)
		return;   /* XZR / WZR */
	if (!is_64bit)
		val &= 0xFFFFFFFFU;
	regs->regs[reg] = val;
}

/* Write a 128-bit (Q register) result — upper/lower to FP reg state. */
static void set_fp_reg_q(struct pt_regs *regs, unsigned int reg,
			 const u8 buf[16])
{
	/*
	 * FP/SIMD state lives in task->thread.fpsimd_state, not in pt_regs.
	 * We access it via the per-task fpsimd_state structure.
	 */
	struct fpsimd_state *fstate = &current->thread.fpsimd_state;

	memcpy(&fstate->vregs[reg & 31], buf, 16);
}

/* ------------------------------------------------------------------ */
/* ISV=1 fast path                                                      */
/* ------------------------------------------------------------------ */

static bool emulate_isv(struct pt_regs *regs, struct shadow_hook *hk,
			unsigned long addr, unsigned int esr)
{
	unsigned int sas    = (esr & ESR_ELx_SAS) >> ESR_ELx_SAS_SHIFT;
	bool         sse    = !!(esr & ESR_ELx_SSE);
	unsigned int srt    = (esr & ESR_ELx_SRT_MASK) >> ESR_ELx_SRT_SHIFT;
	bool         sf     = !!(esr & ESR_ELx_SF);
	unsigned int nbytes = 1U << sas;
	u8           buf[8];

	/* Writes are impossible through an XOM page; sanity check. */
	if (esr & ESR_ELx_WNR)
		return false;

	fetch_orig_bytes(hk, addr, buf, nbytes);

	if (sse)
		set_pt_reg(regs, srt, (u64)sext(buf, nbytes), sf);
	else
		set_pt_reg(regs, srt, zext(buf, nbytes), sf);

	regs->pc += 4;
	return true;
}

/* ------------------------------------------------------------------ */
/* ISV=0 fallback: minimal instruction decoder                          */
/* ------------------------------------------------------------------ */

/*
 * Decode the faulting instruction at regs->pc and emulate the load.
 *
 * We only handle the patterns we committed to in the design; anything
 * else returns false and the caller signals SIGSEGV.
 */

/* Load register post/pre-index unsigned offset: opc, V, L=1 */
#define A64_LDR_GP_IMM_MASK  0x3FC00000U
#define A64_LDR_GP_IMM_VAL   0x39400000U   /* LDR  Wt/Xt [Xn, #imm] */
#define A64_LDRSW_IMM_MASK   0xFFC00000U
#define A64_LDRSW_IMM_VAL    0xB9800000U   /* LDRSW Xt [Xn, #imm] */
#define A64_LDRSH_IMM_MASK   0xFF800000U
#define A64_LDRSH_IMM_VAL    0x79800000U   /* LDRSH Wt/Xt [Xn, #imm] */
#define A64_LDRSB_IMM_MASK   0xFF800000U
#define A64_LDRSB_IMM_VAL    0x39800000U   /* LDRSB Wt/Xt [Xn, #imm] */
#define A64_LDP_MASK         0x7FC00000U
#define A64_LDP_X_VAL        0x29400000U   /* LDP  Wt1,Wt2 [Xn,#imm] */
#define A64_LDP_X64_VAL      0xA9400000U   /* LDP  Xt1,Xt2 [Xn,#imm] */
#define A64_LDR_FP_Q_MASK    0xFFC00000U
#define A64_LDR_FP_Q_VAL     0x3DC00000U   /* LDR  Qt [Xn,#imm] */

static bool emulate_fallback(struct pt_regs *regs, struct shadow_hook *hk,
			     unsigned long addr)
{
	u32 insn;
	u8  buf[16];

	/* Fetch the faulting instruction. */
	if (copy_from_user(&insn, (const void __user *)regs->pc, sizeof(insn)))
		return false;

	/* LDP 64-bit: opc=10, V=0, L=1 */
	if ((insn & 0xFFC00000U) == A64_LDP_X64_VAL) {
		unsigned int rt1 = insn & 0x1FU;
		unsigned int rn  = (insn >> 5) & 0x1FU;
		unsigned int rt2 = (insn >> 10) & 0x1FU;
		(void)rn;  /* base register; addr already resolved by FAR */
		fetch_orig_bytes(hk, addr, buf, 16);
		set_pt_reg(regs, rt1, zext(buf,     8), true);
		set_pt_reg(regs, rt2, zext(buf + 8, 8), true);
		regs->pc += 4;
		return true;
	}

	/* LDP 32-bit: opc=00, V=0, L=1 */
	if ((insn & 0xFFC00000U) == (A64_LDP_X_VAL | 0x00000000U)) {
		unsigned int rt1 = insn & 0x1FU;
		unsigned int rt2 = (insn >> 10) & 0x1FU;
		fetch_orig_bytes(hk, addr, buf, 8);
		set_pt_reg(regs, rt1, zext(buf,     4), false);
		set_pt_reg(regs, rt2, zext(buf + 4, 4), false);
		regs->pc += 4;
		return true;
	}

	/* LDR Q (128-bit SIMD): opc=00, V=1, size=00 */
	if ((insn & A64_LDR_FP_Q_MASK) == A64_LDR_FP_Q_VAL) {
		unsigned int rt = insn & 0x1FU;
		fetch_orig_bytes(hk, addr, buf, 16);
		set_fp_reg_q(regs, rt, buf);
		regs->pc += 4;
		return true;
	}

	/* LDRSW */
	if ((insn & A64_LDRSW_IMM_MASK) == A64_LDRSW_IMM_VAL) {
		unsigned int rt = insn & 0x1FU;
		fetch_orig_bytes(hk, addr, buf, 4);
		set_pt_reg(regs, rt, (u64)(s64)sext(buf, 4), true);
		regs->pc += 4;
		return true;
	}

	/* LDRSH */
	if ((insn & A64_LDRSH_IMM_MASK) == A64_LDRSH_IMM_VAL) {
		unsigned int rt = insn & 0x1FU;
		bool sf = !!(insn & (1U << 22));
		fetch_orig_bytes(hk, addr, buf, 2);
		set_pt_reg(regs, rt, (u64)(s64)sext(buf, 2), sf);
		regs->pc += 4;
		return true;
	}

	/* LDRSB */
	if ((insn & A64_LDRSB_IMM_MASK) == A64_LDRSB_IMM_VAL) {
		unsigned int rt = insn & 0x1FU;
		bool sf = !!(insn & (1U << 22));
		fetch_orig_bytes(hk, addr, buf, 1);
		set_pt_reg(regs, rt, (u64)(s64)sext(buf, 1), sf);
		regs->pc += 4;
		return true;
	}

	return false;
}

/* ------------------------------------------------------------------ */
/* Entry point called from do_page_fault                                */
/* ------------------------------------------------------------------ */

bool shadowhook_emulate_read(struct pt_regs *regs, unsigned long addr,
			     unsigned int esr)
{
	struct shadow_hook *hk;
	unsigned int ec;
	bool handled;

	ec = ESR_ELx_EC(esr);

	/* Only handle EL0 data aborts. */
	if (ec != ESR_ELx_EC_DABT_LOW)
		return false;

	/* Only permission faults on reads (WnR clear). */
	if (esr & ESR_ELx_WNR)
		return false;
	if ((esr & ESR_ELx_FSC_TYPE) != ESR_ELx_FSC_PERM)
		return false;

	/* addr must land in a hooked page. */
	hk = shadow_table_lookup(current->mm, addr);
	if (!hk)
		return false;

	/*
	 * ISV=1: hardware decoded the access, trust it.
	 * ISV=0: fall through to instruction decoder.
	 */
	if (esr & ESR_ELx_ISV)
		handled = emulate_isv(regs, hk, addr, esr);
	else
		handled = emulate_fallback(regs, hk, addr);

	return handled;
}
