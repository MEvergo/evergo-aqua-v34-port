// SPDX-License-Identifier: GPL-2.0
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/klog.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

static int run(const char *arg)
{
	pid_t child;
	int status;

	child = fork();
	if (child == -1) {
		perror("fork consumer");
		return 1;
	}
	if (!child) {
		if (arg)
			execl("/shadowhook-test", "shadowhook-test", arg, NULL);
		else
			execl("/shadowhook-test", "shadowhook-test", NULL);
		perror("exec consumer");
		_exit(127);
	}
	while (waitpid(child, &status, 0) == -1) {
		if (errno != EINTR) {
			perror("wait consumer");
			return 1;
		}
	}
	printf("SHADOWHOOK_CONSUMER_STATUS=%d mode=%s\n", status,
	       arg ? arg : "cases");
	fflush(stdout);
	return !WIFEXITED(status) || WEXITSTATUS(status) != 0;
}

int main(void)
{
	int failed = 0;

	setvbuf(stdout, NULL, _IONBF, 0);
	setvbuf(stderr, NULL, _IONBF, 0);
	if (mount("proc", "/proc", "proc", 0, NULL) ||
	    mount("sysfs", "/sys", "sysfs", 0, NULL)) {
		perror("mount guest filesystems");
		failed = 1;
	}
	if (!failed)
		failed = run(NULL);
	if (!failed)
		failed = run("--benchmark");
	if (failed) {
		static char log[65536];
		int size = klogctl(3, log, sizeof(log) - 1);

		if (size > 0) {
			log[size] = '\0';
			fputs(log, stderr);
		}
	}
	puts(failed ? "SHADOWHOOK_GUEST_FAIL" : "SHADOWHOOK_GUEST_PASS");
	sync();
	if (reboot(RB_POWER_OFF))
		perror("guest poweroff");
	for (;;)
		pause();
}
