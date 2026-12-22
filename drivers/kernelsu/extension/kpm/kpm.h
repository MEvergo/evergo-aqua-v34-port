/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __KSU_H_EXTENSION_KPM
#define __KSU_H_EXTENSION_KPM

/*
 * KPM (Kernel Patch Module) extension.
 *
 * Sticky state (u64 bit 0): whether CONFIG_KPM and the runtime KP bridge are available.
 * io op: forwards struct ksu_kpm_cmd to do_kpm().
 *
 * The actual KPM control surface (load / unload / list / info / control /
 * num / version) lives in extension/kpm/kpm.c. This header exposes only
 * the entry point that the extension glue (extension/kpm.c) needs.
 */

#include <linux/types.h>
#include "uapi/extension.h"

/* The bridge entry point. The historically named do_kpm() is provided by
 * the native ARM64 loader in kpm/kpm.c, so this one carries the bridge
 * prefix to keep both symbols distinct when they are linked together. */
int ksu_kpm_bridge_do_kpm(void __user *arg);

#endif /* __KSU_H_EXTENSION_KPM */
