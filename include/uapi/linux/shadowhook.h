/*
 * Shadow hook user API.
 *
 * Kernel-side execute-only shadow page hook infrastructure for
 * user-mode ARM64 processes.  Hook target bytes are invisible to the
 * target process's own instruction fetch and data reads; instruction
 * fetch observes the stub, data reads observe the original bytes
 * through fault emulation.
 *
 * Root-only.  64-bit targets only.
 */
#ifndef _UAPI_LINUX_SHADOWHOOK_H
#define _UAPI_LINUX_SHADOWHOOK_H

#include <linux/types.h>
/*
 * Syscall number; kept here for user-space convenience.
 * Actual allocation is in include/uapi/asm-generic/unistd.h.
 */
#define __NR_shadowhook_ctl  1080

#define SHADOW_CMD_INSTALL   1
#define SHADOW_CMD_REMOVE    2
#define SHADOW_CMD_QUERY     3

/* Per-hook capabilities.  Only declared capabilities are set up. */
#define SHADOW_CAP_ARGS		(1U << 0)	/* record x0-x7 on entry */
#define SHADOW_CAP_RET_HOOK	(1U << 1)	/* redirect flow on return */

/*
 * Maximum argument registers recorded with SHADOW_CAP_ARGS.  AArch64
 * procedure-call standard passes arguments in x0-x7.
 */
#define SHADOW_ARG_REGS		8

/* Record ring buffer depth per hook, power of two. */
#define SHADOW_RING_ORDER	6
#define SHADOW_RING_DEPTH	(1U << SHADOW_RING_ORDER)

struct shadow_hook_args {
	__u64 x[SHADOW_ARG_REGS];
};

struct shadow_hook_ret {
	__u64 x0;
	__u64 x1;
};

/*
 * One ring record.  Interpretation depends on the hook capability set
 * declared at install time; undeclared slots are zero.
 */
struct shadow_record {
	__u64 seq;
	union {
		struct shadow_hook_args args;
		struct shadow_hook_ret ret;
	} u;
};

struct shadow_hook_install {
	__u64 target_va;		/* address of first replaced insn */
	__u32 caps;			/* SHADOW_CAP_* */
};

struct shadow_hook_query {
	__u64 target_va;
	__u32 record_count;		/* in: capacity, out: filled */
	__u32 reserved;
	__u64 records_ptr;		/* struct shadow_record array */
};

#endif /* _UAPI_LINUX_SHADOWHOOK_H */
