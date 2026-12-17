// SPDX-License-Identifier: GPL-2.0
#include <linux/cred.h>
#include <linux/errno.h>
#include <linux/syscalls.h>
#include <linux/uaccess.h>
#include <asm/compat.h>

#include "internal.h"

SYSCALL_DEFINE2(shadowhook_ctl, unsigned int, cmd, unsigned long, arg)
{
	void __user *user = (void __user *)arg;
	struct shadowhook_install request;
	struct shadowhook_query query;
	int ret;

	if (!uid_eq(current_euid(), GLOBAL_ROOT_UID))
		return -EPERM;
	if (is_compat_task())
		return -ENOSYS;

	pr_err("shadowhook: ctl cmd=%u arg=%lx euid=%u compat=%d\n",
	       cmd, arg, from_kuid(&init_user_ns, current_euid()),
	       is_compat_task());
	switch (cmd) {
	case SHADOWHOOK_INSTALL:
		ret = copy_from_user(&request, user, sizeof(request));
		if (ret) {
			pr_err("shadowhook: copy install failed %d\n", ret);
			return -EFAULT;
		}
		pr_err("shadowhook: copy ok caps=%x target=%llx h=%llx/%llx data=%llx\n",
		       request.caps, request.address, request.entry_handler,
		       request.return_handler, request.data);
		return sh_install(&request);
	case SHADOWHOOK_REMOVE:
		return sh_remove(arg);
	case SHADOWHOOK_QUERY:
		if (copy_from_user(&query, user, sizeof(query)))
			return -EFAULT;
		ret = sh_query(&query);
		if (ret)
			return ret;
		return copy_to_user(user, &query, sizeof(query)) ? -EFAULT : 0;
	case SHADOWHOOK_SYNC:
		return sh_sync(arg);
	default:
		return -EINVAL;
	}
}
