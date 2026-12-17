/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __KERNEL_SHADOWHOOK_MM_H
#define __KERNEL_SHADOWHOOK_MM_H

#include "shadowhook.h"

struct shadow_hook;

struct shadow_mm_ops {
	int (*prepare)(struct shadow_hook *hk);
	void (*release)(struct shadow_hook *hk);
};

extern struct shadow_mm_ops shadow_mm_impl;

int  shadow_mm_prepare(struct shadow_hook *hk);
void shadow_mm_release(struct shadow_hook *hk);

#endif
