/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef __SUKISU_KPM_H
#define __SUKISU_KPM_H

#include <linux/uaccess.h>

int do_kpm(void __user *arg);

#if defined(KSU_NATIVE_KPM)
int kpm_notify_event(const char *event, const char *args);
#else
static inline int kpm_notify_event(const char *event, const char *args)
{
    (void)event;
    (void)args;
    return -EOPNOTSUPP;
}
#endif

#endif
