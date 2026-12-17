/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __KERNEL_SHADOWHOOK_STUB_H
#define __KERNEL_SHADOWHOOK_STUB_H

#include "shadowhook.h"

#define SHADOW_STUB_PGOFF_TRAMP		0	/* entry trampoline + relocated insn + ret trampoline */

struct shadow_stub_layout {
	unsigned long tramp_va;		/* stub page offset of entry trampoline */
	unsigned long ret_va;		/* ret_trampoline stub offset */
	unsigned long size;
};

int shadow_stub_build(struct shadow_hook *hk, struct page *shadow_page,
		       unsigned int page_off);
void shadow_stub_destroy(struct shadow_hook *hk);

#endif
