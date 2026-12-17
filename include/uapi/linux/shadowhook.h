/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
#ifndef _UAPI_LINUX_SHADOWHOOK_H
#define _UAPI_LINUX_SHADOWHOOK_H

#include <linux/types.h>

#define __NR_shadowhook_ctl 1080

#define SHADOWHOOK_INSTALL 1
#define SHADOWHOOK_REMOVE  2
#define SHADOWHOOK_QUERY   3
#define SHADOWHOOK_SYNC    4

#define SHADOWHOOK_ARGS     (1U << 0)
#define SHADOWHOOK_RETVAL   (1U << 1)
#define SHADOWHOOK_REGS     (1U << 2)
#define SHADOWHOOK_REDIRECT (1U << 3)
#define SHADOWHOOK_RETURN   (1U << 4)
#define SHADOWHOOK_CAPS     ((1U << 5) - 1)

#define SHADOWHOOK_ENTRY 1
#define SHADOWHOOK_EXIT  2

#define SHADOWHOOK_ACTIVE   1
#define SHADOWHOOK_DRAINING 2
#define SHADOWHOOK_COMPLETE 3

/* void handler(struct shadowhook_context *, void *data); */
struct shadowhook_context {
	__u64 x[31];
	__u64 sp;
	__u64 pc;
	__u64 nzcv;
	__u64 v[32][2];
	__u32 fpsr;
	__u32 fpcr;
	__u32 type;
	__u32 caps;
};

struct shadowhook_install {
	__s32 pid;
	__u32 caps;
	__u64 address;
	__u64 entry_handler;
	__u64 return_handler;
	__u64 data;
};

struct shadowhook_query {
	__u64 id;
	__u64 address;
	__u32 caps;
	__u32 state;
	__u32 threads;
	__u32 callbacks;
	__u32 returns;
	__s32 error;
};

#endif
