/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __KERNEL_SHADOWHOOK_RET_H
#define __KERNEL_SHADOWHOOK_RET_H

#include "shadowhook.h"

/*
 * Writes ret_trampoline into the shadow page at byte offset ret_off
 * (relative to page start).  cookie identifies the hook for the
 * recording syscall.  Returns emitted byte count (≥0) or negative errno.
 *
 * ret_trampoline layout (runs when hooked function executes RET):
 *
 *   stp  x29, x30, [sp, #-32]!
 *   str  x0, [sp, #16]
 *   str  x1, [sp, #24]
 *   mov  x0, #cookie
 *   mov  x8, #__NR_shadowhook_ctl
 *   svc  #0                       // record return values
 *   ldr  x0, [sp, #16]
 *   ldr  x1, [sp, #24]
 *   ldp  x29, x30, [sp], #32
 *   ret
 *
 * x30 at entry holds the real caller return address (saved by stp);
 * after recording, the saved x30 is restored by the final ldp and RET
 * transfers control back to the caller — no LR rewriting needed since
 * the trampoline replaced the function's entry, and every return path
 * ends up here only because the entry stub replaced x30 with this VA.
 * Wait — RET uses x30; we must restore caller LR before RET, which the
 * ldp x29,x30,[sp],#32 achieves.
 */
long shadow_ret_build(struct shadow_hook *hk, void *shadow_kva,
		      unsigned long ret_off, u64 cookie);

#endif
