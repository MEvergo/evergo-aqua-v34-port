/* SPDX-License-Identifier: GPL-2.0 */
#include "shadowhook-test.h"
.text
.balign 16
.global sh_add
.type sh_add,%function
sh_add:
	add x0, x0, #1
	ret
.size sh_add,.-sh_add
.global sh_identity
.type sh_identity,%function
sh_identity:
	ret
.size sh_identity,.-sh_identity
.global sh_tail
.type sh_tail,%function
sh_tail:
	b sh_add
.size sh_tail,.-sh_tail
.global sh_tail_chain
.type sh_tail_chain,%function
sh_tail_chain:
	cbz x0, 1f
	sub x0, x0, #1
	b sh_tail_chain
1:
	mov x0, #0
	ret
.size sh_tail_chain,.-sh_tail_chain
.global sh_adr
.type sh_adr,%function
sh_adr:
	adr x0, sh_literal
	ret
.size sh_adr,.-sh_adr
.global sh_adrp
.type sh_adrp,%function
sh_adrp:
	adrp x0, sh_literal
	add x0, x0, :lo12:sh_literal
	ret
.size sh_adrp,.-sh_adrp
.global sh_ldr_literal
.type sh_ldr_literal,%function
sh_ldr_literal:
	ldr x0, sh_literal
	ret
.size sh_ldr_literal,.-sh_ldr_literal
.global sh_cond
.type sh_cond,%function
sh_cond:
	cbz x0, 1f
	mov x0, #42
	ret
1:
	mov x0, #41
	ret
.size sh_cond,.-sh_cond
.balign 8
.global sh_literal
sh_literal:
	.quad 0x1122334455667788
.global sh_clone3_state
.type sh_clone3_state,%function
sh_clone3_state:
	stp x19, x30, [sp, #-16]!
	mov x19, x2
	mov x8, #435
	svc #0
	cbnz x0, 1f
	mov x9, sp
	str x9, [x19]
	mrs x9, tpidr_el0
	str x9, [x19, #8]
	mov x0, #0
	mov x8, #93
	svc #0
	brk #0
1:
	ldp x19, x30, [sp], #16
	ret
.size sh_clone3_state,.-sh_clone3_state
.global sh_svc_clone
.type sh_svc_clone,%function
sh_svc_clone:
	svc #0
	ret
.size sh_svc_clone,.-sh_svc_clone
.global sh_exclusive
.type sh_exclusive,%function
sh_exclusive:
	ldxr x1, [x0]
	add x1, x1, #1
	stxr w2, x1, [x0]
	cbnz w2, sh_exclusive
	mov x0, x1
	ret
.size sh_exclusive,.-sh_exclusive
.global sh_exclusive_acquire
.type sh_exclusive_acquire,%function
sh_exclusive_acquire:
	ldaxr x1, [x0]
	add x1, x1, #1
	stlxr w2, x1, [x0]
	cbnz w2, sh_exclusive_acquire
	mov x0, x1
	ret
.size sh_exclusive_acquire,.-sh_exclusive_acquire
.global sh_hfa
.type sh_hfa,%function
sh_hfa:
	fmov d0, #1.0
	fmov d1, #2.0
	fmov d2, #3.0
	fmov d3, #4.0
	ret
.size sh_hfa,.-sh_hfa
.global sh_pair
.type sh_pair,%function
sh_pair:
	mov x0, #1
	mov x1, #2
	ret
.size sh_pair,.-sh_pair
.global sh_sp_target
.type sh_sp_target,%function
sh_sp_target:
	mov x9, sp
	str x9, [x0]
	mov sp, x10
	mov x0, #0
	ret
.size sh_sp_target,.-sh_sp_target

.macro snapshot
	stp x0, x1, [x0, #0]
	stp x2, x3, [x0, #16]
	stp x4, x5, [x0, #32]
	stp x6, x7, [x0, #48]
	stp x8, x9, [x0, #64]
	stp x10, x11, [x0, #80]
	stp x12, x13, [x0, #96]
	stp x14, x15, [x0, #112]
	stp x16, x17, [x0, #128]
	stp x18, x19, [x0, #144]
	stp x20, x21, [x0, #160]
	stp x22, x23, [x0, #176]
	stp x24, x25, [x0, #192]
	stp x26, x27, [x0, #208]
	stp x28, x29, [x0, #224]
	str x30, [x0, #240]
	mov x9, sp
	str x9, [x0, #248]
	mrs x9, nzcv
	str x9, [x0, #256]
	mrs x9, fpcr
	mrs x10, fpsr
	str w9, [x0, #264]
	str w10, [x0, #268]
	stp q0, q1, [x0, #272]
	stp q2, q3, [x0, #304]
	stp q4, q5, [x0, #336]
	stp q6, q7, [x0, #368]
	stp q8, q9, [x0, #400]
	stp q10, q11, [x0, #432]
	stp q12, q13, [x0, #464]
	stp q14, q15, [x0, #496]
	stp q16, q17, [x0, #528]
	stp q18, q19, [x0, #560]
	stp q20, q21, [x0, #592]
	stp q22, q23, [x0, #624]
	stp q24, q25, [x0, #656]
	stp q26, q27, [x0, #688]
	stp q28, q29, [x0, #720]
	stp q30, q31, [x0, #752]
.endm

.global sh_capture_target
.type sh_capture_target,%function
sh_capture_target:
	snapshot
	mov x0, #42
	ret
.size sh_capture_target,.-sh_capture_target

.global sh_capture_call
.type sh_capture_call,%function
sh_capture_call:
	sub sp, sp, #256
	stp x19, x20, [sp, #0]
	stp x21, x22, [sp, #16]
	stp x23, x24, [sp, #32]
	stp x25, x26, [sp, #48]
	stp x27, x28, [sp, #64]
	stp x29, x30, [sp, #80]
	stp d8, d9, [sp, #96]
	stp d10, d11, [sp, #112]
	stp d12, d13, [sp, #128]
	stp d14, d15, [sp, #144]
	str x18, [sp, #160]
	mrs x9, fpcr
	str x9, [sp, #168]
	mrs x9, fpsr
	str x9, [sp, #176]
	str x0, [sp, #184]
	mov x9, #0
	msr fpcr, x9
	msr fpsr, x9
	mov x9, #0xa0000000
	msr nzcv, x9
	.irp n,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29
	mov x\n, #(0x100 + \n)
	.endr
	.irp n,0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31
	movi v\n\().16b, #0x3c
	.endr
	bl sh_capture_target
	str x0, [sp, #192]
	ldr x0, [sp, #184]
	add x0, x0, #CAPTURE_SIZE
	snapshot
	ldr x9, [sp, #192]
	str x9, [x0]
	ldr x9, [sp, #168]
	msr fpcr, x9
	ldr x9, [sp, #176]
	msr fpsr, x9
	ldp d8, d9, [sp, #96]
	ldp d10, d11, [sp, #112]
	ldp d12, d13, [sp, #128]
	ldp d14, d15, [sp, #144]
	ldr x18, [sp, #160]
	ldr x0, [sp, #192]
	ldp x19, x20, [sp, #0]
	ldp x21, x22, [sp, #16]
	ldp x23, x24, [sp, #32]
	ldp x25, x26, [sp, #48]
	ldp x27, x28, [sp, #64]
	ldp x29, x30, [sp, #80]
	add sp, sp, #256
	ret
.size sh_capture_call,.-sh_capture_call

.global sh_clobber_handler
.type sh_clobber_handler,%function
sh_clobber_handler:
	str x30, [sp, #-16]!
	ldr x9, [x1]
	add x9, x9, #1
	str x9, [x1]
	mov x9, #0x1000000
	msr fpcr, x9
	mov x9, #1
	msr fpsr, x9
	subs xzr, xzr, xzr
	.irp n,0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29
	mov x\n, #(0x700 + \n)
	.endr
	.irp n,0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31
	movi v\n\().16b, #0xa5
	.endr
	ldr x30, [sp], #16
	ret
.size sh_clobber_handler,.-sh_clobber_handler
.section .note.GNU-stack,"",%progbits
