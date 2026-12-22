/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __KSU_H_EXTENSION_KPM_GLUE
#define __KSU_H_EXTENSION_KPM_GLUE

#include <linux/types.h>

#include "extension.h"

/* KPM extension glue (extension/kpm.c). Sticky state + io passthrough
 * to the actual KPM control surface. Built unconditionally so
 * extension/extension.c can reference the symbols regardless of
 * CONFIG_KPM. */
/* KernelPatch bridge entry point (extension/kpm/kpm.c), used when the
 * native loader is absent, as in loadable-module builds. */
int ksu_kpm_bridge_do_kpm(void __user *arg);

int ksu_extension_kpm_get(u32 id, u64 *value);
int ksu_extension_kpm_io(u32 id, void __user *raw);
void ksu_extension_kpm_apply_forced(u32 id, u64 value);

extern const struct ksu_extension_handler_ops ksu_extension_kpm_ops;

#endif /* __KSU_H_EXTENSION_KPM_GLUE */
