/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __KERNEL_SHADOWHOOK_EMULATE_H
#define __KERNEL_SHADOWHOOK_EMULATE_H

#include <asm/ptrace.h>

/* Called from arm64 data abort path for EL0 permission faults. */
bool shadowhook_emulate_read(struct pt_regs *regs, unsigned long addr,
			     unsigned int esr);

#endif
