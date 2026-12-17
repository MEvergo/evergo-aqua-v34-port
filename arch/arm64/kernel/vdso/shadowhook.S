/* SPDX-License-Identifier: GPL-2.0 */
#include <linux/linkage.h>
#include <asm/debug-monitors.h>

	.text
	.balign 4
ENTRY(__kernel_shadowhook_resume)
	brk	#SH_BRK_RESUME
ENDPROC(__kernel_shadowhook_resume)

ENTRY(__kernel_shadowhook_return)
	brk	#SH_BRK_RETURN
ENDPROC(__kernel_shadowhook_return)
