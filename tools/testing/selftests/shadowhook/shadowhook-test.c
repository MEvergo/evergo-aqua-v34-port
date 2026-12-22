// SPDX-License-Identifier: GPL-2.0
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/hw_breakpoint.h>
#include <linux/perf_event.h>
#include <linux/sched.h>
#include <linux/shadowhook.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/ptrace.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include "shadowhook-test.h"

#define CHECK(c) do { if (!(c)) { \
	fprintf(stderr, "FAIL %s:%d: %s (errno=%d %s)\n", __func__, __LINE__, \
		#c, errno, strerror(errno)); return 1; } } while (0)
#define CHILD_CHECK(c) do { if (!(c)) _exit(91); } while (0)

typedef unsigned long (*target_fn)(unsigned long);
typedef void (*handler_fn)(struct shadowhook_context *, void *);
extern unsigned long sh_add(unsigned long), sh_identity(unsigned long);
extern unsigned long sh_tail(unsigned long), sh_tail_chain(unsigned long);
extern unsigned long sh_adr(unsigned long), sh_adrp(unsigned long);
extern unsigned long sh_ldr_literal(unsigned long), sh_cond(unsigned long);
extern unsigned char sh_literal[];
extern unsigned long sh_svc_clone(void);
extern unsigned long sh_sp_target(unsigned long *);
extern unsigned long sh_capture_call(struct captures *);
extern unsigned long sh_capture_target(unsigned long);
extern void sh_clobber_handler(struct shadowhook_context *, void *);
struct hfa { double value[4]; };
extern struct hfa sh_hfa(void);
extern __uint128_t sh_pair(void);
extern unsigned long sh_exclusive(unsigned long *), sh_exclusive_acquire(unsigned long *);
struct clone_state { unsigned long sp, tls; };
extern long sh_clone3_state(struct clone_args *, size_t, struct clone_state *);

static long ctl(unsigned int command, unsigned long arg)
{
	return syscall(__NR_shadowhook_ctl, command, arg);
}

enum mode { NORMAL, REDIRECT, SKIP, REGS, STACK, FORK_HANDLER,
	NONROOT, SELF_REMOVE, WAIT_ENTRY, SIGNAL_ENTRY, FORBIDDEN, HFA, PAIR,
	EXIT_REDIRECT, EXIT_REENTER };
struct state {
	_Atomic unsigned long entries, exits;
	unsigned long arg_delta, ret_delta;
	unsigned long id, stack_top;
	int mode, child_pid, fork_child, control_error;
	_Atomic int once;
	pthread_mutex_t mutex;
	pthread_cond_t cond;
	int entered, release, sync_started;
	long sync_result;
	unsigned long result;
};
static struct state *g;
static __thread unsigned int tls_hits;
static __thread int signal_nested;
static unsigned long signal_result;
static target_fn signal_target;
static volatile unsigned int original_calls;

static struct state *fresh(void)
{
	static struct state storage;
	memset(&storage, 0, sizeof(storage));
	pthread_mutex_init(&storage.mutex, NULL);
	pthread_cond_init(&storage.cond, NULL);
	g = &storage;
	tls_hits = 0;
	return g;
}

__attribute__((noinline)) static unsigned long replacement(unsigned long x)
{
	return x + 100;
}
__attribute__((noinline)) static unsigned long counted(unsigned long x)
{
	original_calls++;
	return x + 1;
}

static void hold(struct state *s)
{
	pthread_mutex_lock(&s->mutex);
	s->entered = 1;
	pthread_cond_broadcast(&s->cond);
	while (!s->release)
		pthread_cond_wait(&s->cond, &s->mutex);
	pthread_mutex_unlock(&s->mutex);
}
static void wait_entered(struct state *s)
{
	pthread_mutex_lock(&s->mutex);
	while (!s->entered)
		pthread_cond_wait(&s->cond, &s->mutex);
	pthread_mutex_unlock(&s->mutex);
}
static void release_hold(struct state *s)
{
	pthread_mutex_lock(&s->mutex);
	s->release = 1;
	pthread_cond_broadcast(&s->cond);
	pthread_mutex_unlock(&s->mutex);
}

static void write_regs(struct shadowhook_context *c)
{
	c->x[9] = 0x9909;
	c->nzcv = 0x60000000;
	c->v[0][0] = 0x1122334455667788ULL;
	c->v[0][1] = 0x8877665544332211ULL;
	c->fpcr = 1U << 22;
	c->fpsr = 1;
}

static void handler(struct shadowhook_context *c, void *data)
{
	struct state *s = data;
	if (c->type == SHADOWHOOK_EXIT) {
		atomic_fetch_add(&s->exits, 1);
		c->x[0] += s->ret_delta;
		if (s->mode == REGS)
			write_regs(c);
		if (s->mode == EXIT_REDIRECT)
			c->pc = (uintptr_t)replacement;
		if (s->mode == EXIT_REENTER && !atomic_exchange(&s->once, 1))
			c->pc = (uintptr_t)sh_add;
		if (s->mode == HFA) {
			static const uint64_t bits[] = {
				0x4014000000000000ULL, 0x4018000000000000ULL,
				0x401c000000000000ULL, 0x4020000000000000ULL,
			};
			for (int i = 0; i < 4; i++) {
				c->v[i][0] = bits[i];
				c->v[i][1] = 0;
			}
		}
		if (s->mode == PAIR) {
			c->x[0] = 3;
			c->x[1] = 4;
		}
		if (s->mode == FORBIDDEN) {
			c->x[8] = 0xdead;
			c->sp = c->pc = 0;
			c->nzcv = 0;
			c->v[4][0] = c->v[4][1] = 0;
			c->fpcr = 1U << 22;
			c->fpsr = 1;
		}
		return;
	}
	if (c->type != SHADOWHOOK_ENTRY)
		_exit(92);
	atomic_fetch_add(&s->entries, 1);
	tls_hits++;
	if (s->mode == WAIT_ENTRY)
		hold(s);
	if (s->mode == SIGNAL_ENTRY && !atomic_exchange(&s->once, 1))
		raise(SIGUSR1);
	if (s->mode == FORK_HANDLER && !atomic_exchange(&s->once, 1)) {
		pid_t pid = fork();
		if (pid == -1)
			_exit(93);
		s->child_pid = pid;
		s->fork_child = pid == 0;
	}
	if (s->mode == NONROOT) {
		struct shadowhook_query q = { .id = s->id };
		if (geteuid() != 1000 || ctl(SHADOWHOOK_QUERY, (unsigned long)&q) != -1 || errno != EPERM)
			_exit(94);
	}
	if (s->mode == SELF_REMOVE) {
		if (ctl(SHADOWHOOK_REMOVE, s->id))
			_exit(95);
		if (ctl(SHADOWHOOK_SYNC, s->id) != -1)
			_exit(96);
		s->control_error = errno;
	}
	c->x[0] += s->arg_delta;
	if (s->mode == REDIRECT)
		c->pc = (uintptr_t)replacement;
	if (s->mode == SKIP)
		c->pc = c->x[30];
	if (s->mode == REGS)
		write_regs(c);
	if (s->mode == STACK) {
		c->x[10] = c->sp;
		c->sp = s->stack_top;
	}
	if (s->mode == FORBIDDEN) {
		c->x[8] = 0xdead;
		c->sp = c->pc = 0;
		c->nzcv = 0;
		memset(c->v, 0, sizeof(c->v));
		c->fpcr = c->fpsr = 0;
	}
}

static long install_pid(pid_t pid, uintptr_t address, unsigned int caps,
			handler_fn entry, handler_fn ret, struct state *s)
{
	struct shadowhook_install request = {
		.pid = pid, .caps = caps, .address = address,
		.entry_handler = (uintptr_t)entry, .return_handler = (uintptr_t)ret,
		.data = (uintptr_t)s,
	};
	long id = ctl(SHADOWHOOK_INSTALL, (unsigned long)&request);
	if (id > 0)
		s->id = id;
	return id;
}
static long install(uintptr_t address, unsigned int caps, struct state *s)
{
	return install_pid(0, address, caps,
		(caps & (SHADOWHOOK_ARGS | SHADOWHOOK_REGS | SHADOWHOOK_REDIRECT)) ? handler : NULL,
		(caps & (SHADOWHOOK_RETURN | SHADOWHOOK_RETVAL)) ? handler : NULL, s);
}
static int remove_sync(unsigned long id)
{
	CHECK(ctl(SHADOWHOOK_REMOVE, id) == 0);
	CHECK(ctl(SHADOWHOOK_SYNC, id) == 0);
	return 0;
}
static int sync_error(unsigned long id, int expected)
{
	CHECK(ctl(SHADOWHOOK_SYNC, id) == -1 && errno == expected);
	return 0;
}
static int child_ok(pid_t pid)
{
	int status;
	CHECK(waitpid(pid, &status, 0) == pid);
	CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
	return 0;
}
static int io_all(int fd, void *buffer, size_t n, int writing)
{
	char *p = buffer;
	while (n) {
		ssize_t done = writing ? write(fd, p, n) : read(fd, p, n);
		if (done < 0 && errno == EINTR)
			continue;
		if (done <= 0)
			return -1;
		p += done;
		n -= done;
	}
	return 0;
}

static int readonly_install_case(void)
{
	struct state *s = fresh();
	size_t page = sysconf(_SC_PAGESIZE);
	struct shadowhook_install *request = mmap(NULL, page,
		PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	CHECK(request != MAP_FAILED);
	*request = (struct shadowhook_install) {
		.caps = SHADOWHOOK_ARGS, .address = (uintptr_t)sh_add,
		.entry_handler = (uintptr_t)handler, .data = (uintptr_t)s,
	};
	s->arg_delta = 5;
	CHECK(mprotect(request, page, PROT_READ) == 0);
	long id = ctl(SHADOWHOOK_INSTALL, (uintptr_t)request);
	CHECK(id > 0 && sh_add(3) == 9);
	CHECK(remove_sync(id) == 0 && munmap(request, page) == 0);
	return 0;
}

static int args_case(void)
{
	struct state *s = fresh();
	long id;
	s->arg_delta = 5;
	id = install((uintptr_t)sh_add, SHADOWHOOK_ARGS, s);
	CHECK(id > 0);
	CHECK(sh_add(3) == 9);
	CHECK(atomic_load(&s->entries) == 1 && atomic_load(&s->exits) == 0);
	CHECK(remove_sync(id) == 0);
	CHECK(sh_add(3) == 4);
	return 0;
}
static int retval_case(void)
{
	struct state *s = fresh();
	long id;
	s->ret_delta = 7;
	id = install((uintptr_t)sh_add, SHADOWHOOK_RETVAL, s);
	CHECK(id > 0);
	CHECK(sh_add(3) == 11);
	CHECK(atomic_load(&s->entries) == 0 && atomic_load(&s->exits) == 1);
	return remove_sync(id);
}
static int observe_return_case(void)
{
	struct state *s = fresh();
	s->ret_delta = 7;
	long id = install((uintptr_t)sh_add, SHADOWHOOK_RETURN, s);
	CHECK(id > 0 && sh_add(3) == 4);
	CHECK(atomic_load(&s->entries) == 0 && atomic_load(&s->exits) == 1);
	return remove_sync(id);
}

static int combined_case(void)
{
	struct state *s = fresh();
	s->arg_delta = 5;
	s->ret_delta = 7;
	long id = install((uintptr_t)sh_add, SHADOWHOOK_ARGS | SHADOWHOOK_RETVAL, s);
	CHECK(id > 0);
	CHECK(sh_add(3) == 16);
	CHECK(atomic_load(&s->entries) == 1 && atomic_load(&s->exits) == 1);
	return remove_sync(id);
}
static int redirect_case(void)
{
	struct state *s = fresh();
	s->mode = REDIRECT;
	s->arg_delta = 5;
	original_calls = 0;
	long id = install((uintptr_t)counted, SHADOWHOOK_ARGS | SHADOWHOOK_REDIRECT, s);
	CHECK(id > 0);
	unsigned long (*volatile fn)(unsigned long) = counted;
	CHECK(fn(3) == 108 && original_calls == 0);
	return remove_sync(id);
}
static int redirect_return_case(void)
{
	struct state *s = fresh();
	s->mode = REDIRECT;
	s->arg_delta = 5;
	s->ret_delta = 7;
	original_calls = 0;
	long id = install((uintptr_t)counted,
		SHADOWHOOK_ARGS | SHADOWHOOK_REDIRECT | SHADOWHOOK_RETVAL, s);
	CHECK(id > 0);
	unsigned long (*volatile fn)(unsigned long) = counted;
	CHECK(fn(3) == 115 && original_calls == 0);
	CHECK(atomic_load(&s->entries) == 1 && atomic_load(&s->exits) == 1);
	return remove_sync(id);
}

static int skip_case(void)
{
	struct state *s = fresh();
	s->mode = SKIP;
	s->arg_delta = 20;
	s->ret_delta = 7;
	original_calls = 0;
	long id = install((uintptr_t)counted, SHADOWHOOK_ARGS | SHADOWHOOK_REDIRECT | SHADOWHOOK_RETVAL, s);
	CHECK(id > 0);
	unsigned long (*volatile fn)(unsigned long) = counted;
	CHECK(fn(3) == 30 && original_calls == 0);
	CHECK(atomic_load(&s->exits) == 1);
	return remove_sync(id);
}
static int preserve(int exit_hook)
{
	struct state *s = fresh();
	struct captures samples, baseline;
	CHECK(sh_capture_call(&samples) == 42);
	memcpy(&baseline, &samples, sizeof(samples));
	long id = install_pid(0, (uintptr_t)sh_capture_target,
		exit_hook ? SHADOWHOOK_RETURN : SHADOWHOOK_ARGS,
		exit_hook ? NULL : sh_clobber_handler,
		exit_hook ? sh_clobber_handler : NULL, s);
	CHECK(id > 0);
	CHECK(sh_capture_call(&samples) == 42);
	if (exit_hook)
		samples.before.x[30] = baseline.before.x[30];
	CHECK(memcmp(&samples, &baseline, sizeof(samples)) == 0);
	CHECK(atomic_load(&s->entries) == 1);
	return remove_sync(id);
}
static int preserve_entry_case(void) { return preserve(0); }
static int preserve_exit_case(void) { return preserve(1); }
static int forbidden_case(void)
{
	struct state *s = fresh();
	struct captures samples, baseline;
	CHECK(sh_capture_call(&samples) == 42);
	memcpy(&baseline, &samples, sizeof(samples));
	s->mode = FORBIDDEN;
	long id = install((uintptr_t)sh_capture_target, SHADOWHOOK_ARGS, s);
	CHECK(id > 0);
	CHECK(sh_capture_call(&samples) == 42);
	CHECK(memcmp(&samples, &baseline, sizeof(samples)) == 0);
	return remove_sync(id);
}
static int retval_forbidden_case(void)
{
	struct state *s = fresh();
	struct captures samples;
	s->mode = FORBIDDEN;
	s->ret_delta = 7;
	long id = install((uintptr_t)sh_capture_target, SHADOWHOOK_RETVAL, s);
	CHECK(id > 0 && sh_capture_call(&samples) == 49);
	CHECK(samples.after.x[8] == 0x108 && samples.after.x[9] == 0);
	CHECK(samples.after.fpcr == 0 && samples.after.fpsr == 0);
	CHECK(samples.after.v[4][0] == 0x3c3c3c3c3c3c3c3cULL);
	CHECK(samples.after.v[4][1] == 0x3c3c3c3c3c3c3c3cULL);
	return remove_sync(id);
}

static int regs_case(void)
{
	struct state *s = fresh();
	struct captures samples;
	s->mode = REGS;
	long id = install((uintptr_t)sh_capture_target, SHADOWHOOK_REGS, s);
	CHECK(id > 0);
	CHECK(sh_capture_call(&samples) == 42);
	CHECK(samples.before.x[9] == 0x9909 && samples.before.nzcv == 0x60000000);
	CHECK(samples.before.v[0][0] == 0x1122334455667788ULL);
	CHECK(samples.before.v[0][1] == 0x8877665544332211ULL);
	CHECK(samples.before.fpcr == (1U << 22) && samples.before.fpsr == 1);
	return remove_sync(id);
}
static int exit_regs_case(void)
{
	struct state *s = fresh();
	struct captures samples;
	s->mode = REGS;
	s->ret_delta = 35;
	long id = install_pid(0, (uintptr_t)sh_capture_target,
		SHADOWHOOK_REGS | SHADOWHOOK_RETURN, NULL, handler, s);
	CHECK(id > 0 && sh_capture_call(&samples) == 77);
	CHECK(samples.after.x[0] == 77 && samples.after.x[9] == 0x9909);
	CHECK(samples.after.nzcv == 0x60000000 && samples.after.fpcr == (1U << 22));
	CHECK(samples.after.fpsr == 1 && samples.after.v[0][0] == 0x1122334455667788ULL);
	CHECK(samples.after.v[0][1] == 0x8877665544332211ULL);
	CHECK(atomic_load(&s->entries) == 0 && atomic_load(&s->exits) == 1);
	return remove_sync(id);
}
static int exit_redirect_case(void)
{
	struct state *s = fresh();
	s->mode = EXIT_REDIRECT;
	long id = install_pid(0, (uintptr_t)sh_add,
		SHADOWHOOK_REDIRECT | SHADOWHOOK_RETURN, NULL, handler, s);
	CHECK(id > 0 && sh_add(3) == 104);
	CHECK(atomic_load(&s->entries) == 0 && atomic_load(&s->exits) == 1);
	return remove_sync(id);
}
static int exit_reentry_case(void)
{
	struct state *s = fresh();
	s->mode = EXIT_REENTER;
	s->arg_delta = 1;
	s->ret_delta = 10;
	long id = install((uintptr_t)sh_add,
		SHADOWHOOK_ARGS | SHADOWHOOK_RETVAL | SHADOWHOOK_REDIRECT, s);
	CHECK(id > 0 && sh_add(3) == 27);
	CHECK(atomic_load(&s->entries) == 2 && atomic_load(&s->exits) == 2);
	return remove_sync(id);
}

static int hfa_case(void)
{
	struct state *s = fresh();
	s->mode = HFA;
	long id = install((uintptr_t)sh_hfa, SHADOWHOOK_RETVAL, s);
	CHECK(id > 0);
	struct hfa result = sh_hfa();
	for (int i = 0; i < 4; i++)
		CHECK(result.value[i] == 5.0 + i);
	return remove_sync(id);
}
static int pair_case(void)
{
	struct state *s = fresh();
	s->mode = PAIR;
	long id = install((uintptr_t)sh_pair, SHADOWHOOK_RETVAL, s);
	CHECK(id > 0 && sh_pair() == (((__uint128_t)4 << 64) | 3));
	return remove_sync(id);
}

static int stack_case(void)
{
	struct state *s = fresh();
	unsigned char stack[4096] __attribute__((aligned(16)));
	unsigned long seen = 0;
	s->mode = STACK;
	s->stack_top = (uintptr_t)(stack + sizeof(stack));
	long id = install((uintptr_t)sh_sp_target, SHADOWHOOK_REGS, s);
	CHECK(id > 0);
	CHECK(sh_sp_target(&seen) == 0 && seen == s->stack_top);
	return remove_sync(id);
}

static unsigned long (*volatile recursive_call)(unsigned long);
__attribute__((noinline)) static unsigned long recursive(unsigned long n)
{
	if (!n)
		return 0;
	return recursive_call(n - 1) + 1;
}
static int recursion_case(void)
{
	struct state *s = fresh();
	recursive_call = recursive;
	s->ret_delta = 1;
	long id = install((uintptr_t)recursive, SHADOWHOOK_ARGS | SHADOWHOOK_RETVAL, s);
	CHECK(id > 0);
	CHECK(recursive_call(4) == 9);
	CHECK(atomic_load(&s->entries) == 5 && atomic_load(&s->exits) == 5);
	return remove_sync(id);
}
static int tail_case(void)
{
	struct state *s = fresh();
	s->arg_delta = 5;
	s->ret_delta = 7;
	long id = install((uintptr_t)sh_tail, SHADOWHOOK_ARGS | SHADOWHOOK_RETVAL, s);
	CHECK(id > 0 && sh_tail(3) == 16);
	return remove_sync(id);
}
static int tail_chain_case(void)
{
	struct state *s = fresh();
	s->ret_delta = 1;
	long id = install((uintptr_t)sh_tail_chain, SHADOWHOOK_ARGS | SHADOWHOOK_RETVAL, s);
	CHECK(id > 0 && sh_tail_chain(4) == 5);
	CHECK(atomic_load(&s->entries) == 5 && atomic_load(&s->exits) == 5);
	return remove_sync(id);
}
static int ret_first_case(void)
{
	struct state *s = fresh();
	s->arg_delta = 5;
	s->ret_delta = 7;
	long id = install((uintptr_t)sh_identity, SHADOWHOOK_ARGS | SHADOWHOOK_RETVAL, s);
	CHECK(id > 0 && sh_identity(3) == 15);
	return remove_sync(id);
}
static int pcrel_case(void)
{
	target_fn fns[] = { sh_adr, sh_adrp, sh_ldr_literal, sh_cond };
	unsigned long wants[] = { (uintptr_t)sh_literal, (uintptr_t)sh_literal,
		0x1122334455667788ULL, 41 };
	struct state *s = fresh();
	for (unsigned int i = 0; i < sizeof(fns) / sizeof(fns[0]); i++) {
		long id = install((uintptr_t)fns[i], SHADOWHOOK_ARGS | SHADOWHOOK_RETVAL, s);
		CHECK(id > 0 && fns[i](0) == wants[i]);
		if (i == 3)
			CHECK(fns[i](1) == 42);
		CHECK(remove_sync(id) == 0);
	}
	return 0;
}
static int exclusive_case(void)
{
	struct state *s = fresh();
	unsigned long value = 0;
	unsigned long (*fns[])(unsigned long *) = { sh_exclusive, sh_exclusive_acquire };
	for (unsigned int i = 0; i < sizeof(fns) / sizeof(fns[0]); i++) {
		CHECK(install((uintptr_t)fns[i], SHADOWHOOK_ARGS, s) == -1 && errno == EOPNOTSUPP);
		CHECK(fns[i](&value) == i + 1 && value == i + 1);
	}
	CHECK(atomic_load(&s->entries) == 0);
	long id = install((uintptr_t)sh_add, SHADOWHOOK_ARGS, s);
	CHECK(id > 0 && sh_add(3) == 4 && atomic_load(&s->entries) == 1);
	return remove_sync(id);
}

static int page_end_case(void)
{
	struct state *s = fresh();
	size_t page = sysconf(_SC_PAGESIZE);
	unsigned char *p = mmap(NULL, page * 2, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	CHECK(p != MAP_FAILED);
	uint32_t b = 0x14000001, ret = 0xd65f03c0;
	memcpy(p + page - 4, &b, 4);
	memcpy(p + page, &ret, 4);
	__builtin___clear_cache((char *)p, (char *)p + page * 2);
	CHECK(mprotect(p, page * 2, PROT_READ | PROT_EXEC) == 0);
	s->arg_delta = 5;
	s->ret_delta = 7;
	target_fn fn = (target_fn)(p + page - 4);
	long id = install((uintptr_t)fn, SHADOWHOOK_ARGS | SHADOWHOOK_RETVAL, s);
	CHECK(id > 0 && fn(3) == 15);
	CHECK(remove_sync(id) == 0);
	CHECK(munmap(p, page * 2) == 0);
	return 0;
}

struct worker {
	unsigned long input, result;
	unsigned int hits;
	int hold_body;
	pthread_barrier_t *start;
};
__attribute__((noinline)) static unsigned long held_body(unsigned long x)
{
	hold(g);
	return x + 1;
}
static void *worker_run(void *arg)
{
	struct worker *w = arg;
	if (w->start)
		pthread_barrier_wait(w->start);
	for (unsigned int i = 0; i < w->hits; i++)
		w->result = w->hold_body ? held_body(w->input) : sh_add(w->input);
	w->hits = tls_hits;
	return NULL;
}
static int threads_case(void)
{
	struct state *s = fresh();
	pthread_t threads[3];
	pthread_barrier_t start;
	struct worker workers[3] = {
		{ .input = 3, .hits = 8, .start = &start },
		{ .input = 4, .hits = 8, .start = &start },
		{ .input = 5, .hits = 8, .start = &start },
	};
	s->arg_delta = 2;
	s->ret_delta = 3;
	CHECK(pthread_barrier_init(&start, NULL, 4) == 0);
	for (int i = 0; i < 2; i++)
		CHECK(pthread_create(&threads[i], NULL, worker_run, &workers[i]) == 0);
	long id = install((uintptr_t)sh_add, SHADOWHOOK_ARGS | SHADOWHOOK_RETVAL, s);
	CHECK(id > 0);
	CHECK(pthread_create(&threads[2], NULL, worker_run, &workers[2]) == 0);
	pthread_barrier_wait(&start);
	for (int i = 0; i < 3; i++) {
		CHECK(pthread_join(threads[i], NULL) == 0);
		CHECK(workers[i].result == workers[i].input + 6 && workers[i].hits == 8);
	}
	CHECK(atomic_load(&s->entries) == 24 && atomic_load(&s->exits) == 24);
	return remove_sync(id);
}

static void signal_handler(int sig)
{
	(void)sig;
	signal_nested = 1;
	signal_result = signal_target(10);
	signal_nested = 0;
}
__attribute__((noinline)) static unsigned long signalled_body(unsigned long x)
{
	if (!signal_nested)
		raise(SIGUSR1);
	return x + 1;
}
static int signals(int alt, int from_callback)
{
	struct state *s = fresh();
	unsigned char altbuf[65536] __attribute__((aligned(16)));
	struct sigaction action = { .sa_handler = signal_handler, .sa_flags = SA_RESTART };
	stack_t stack = { .ss_sp = altbuf, .ss_size = sizeof(altbuf) };
	if (alt) {
		CHECK(sigaltstack(&stack, NULL) == 0);
		action.sa_flags |= SA_ONSTACK;
	}
	sigemptyset(&action.sa_mask);
	CHECK(sigaction(SIGUSR1, &action, NULL) == 0);
	s->arg_delta = 2;
	s->ret_delta = 3;
	s->mode = from_callback ? SIGNAL_ENTRY : NORMAL;
	signal_target = from_callback ? sh_add : signalled_body;
	long id = install((uintptr_t)signal_target, SHADOWHOOK_ARGS | SHADOWHOOK_RETVAL, s);
	CHECK(id > 0 && signal_target(2) == 8);
	CHECK(signal_result == 16);
	CHECK(atomic_load(&s->entries) == 2 && atomic_load(&s->exits) == 2);
	return remove_sync(id);
}
static int signal_case(void) { return signals(0, 0); }
static int altstack_case(void) { return signals(1, 0); }
static int callback_signal_case(void) { return signals(0, 1); }

static int fork_case(void)
{
	struct state *s = fresh();
	s->arg_delta = 5;
	long id = install((uintptr_t)sh_add, SHADOWHOOK_ARGS, s);
	CHECK(id > 0 && sh_add(3) == 9);
	pid_t pid = fork();
	CHECK(pid >= 0);
	if (!pid) {
		CHILD_CHECK(sh_add(3) == 4);
		_exit(0);
	}
	CHECK(child_ok(pid) == 0);
	CHECK(sh_add(3) == 9 && atomic_load(&s->entries) == 2);
	return remove_sync(id);
}
__attribute__((noinline)) static unsigned long fork_body(unsigned long ignored)
{
	(void)ignored;
	return fork();
}
static int fork_body_case(void)
{
	struct state *s = fresh();
	pid_t parent = getpid();
	s->ret_delta = 7;
	long id = install((uintptr_t)fork_body, SHADOWHOOK_RETVAL, s);
	CHECK(id > 0);
	unsigned long (*volatile fn)(unsigned long) = fork_body;
	long result = fn(0);
	if (getpid() != parent) {
		CHILD_CHECK(result == 0 && atomic_load(&s->exits) == 0);
		_exit(0);
	}
	CHECK(result > 7 && child_ok(result - 7) == 0);
	CHECK(atomic_load(&s->exits) == 1);
	return remove_sync(id);
}
static int fork_handler_case(void)
{
	struct state *s = fresh();
	pid_t parent = getpid();
	s->mode = FORK_HANDLER;
	s->arg_delta = 5;
	s->ret_delta = 7;
	long id = install((uintptr_t)sh_add, SHADOWHOOK_ARGS | SHADOWHOOK_RETVAL, s);
	CHECK(id > 0);
	unsigned long result = sh_add(3);
	if (getpid() != parent) {
		CHILD_CHECK(s->fork_child && result == 9 && atomic_load(&s->exits) == 0);
		_exit(0);
	}
	CHECK(result == 16 && s->child_pid > 0 && child_ok(s->child_pid) == 0);
	return remove_sync(id);
}
static long raw_clone(void)
{
	register long a0 __asm__("x0") = SIGCHLD;
	register long a1 __asm__("x1") = 0;
	register long a2 __asm__("x2") = 0;
	register long a3 __asm__("x3") = 0;
	register long a4 __asm__("x4") = 0;
	register long nr __asm__("x8") = __NR_clone;
	__asm__ volatile("bl sh_svc_clone" : "+r"(a0), "+r"(a1), "+r"(a2),
		"+r"(a3), "+r"(a4), "+r"(nr) : : "x5", "x6", "x7", "x9", "x10",
		"x11", "x12", "x13", "x14", "x15", "x16", "x17", "x30", "memory", "cc");
	return a0;
}

/* raw_clone bypasses libc's post-fork bookkeeping, so bionic may still return
 * the parent's cached getpid() in the child. Read the kernel value directly. */
static pid_t raw_getpid(void)
{
	return (pid_t)syscall(__NR_getpid);
}

static int svc_fork(int returns)
{
	struct state *s = fresh();
	pid_t parent = raw_getpid();
	long id = install((uintptr_t)sh_svc_clone, SHADOWHOOK_ARGS | (returns ? SHADOWHOOK_RETVAL : 0), s);
	CHECK(id > 0);
	long child = raw_clone();
	if (raw_getpid() != parent) {
		CHILD_CHECK(child == 0 && atomic_load(&s->exits) == 0);
		_exit(0);
	}
	CHECK(child > 0 && child_ok(child) == 0);
	CHECK(atomic_load(&s->entries) == 1);
	CHECK(atomic_load(&s->exits) == (unsigned int)returns);
	return remove_sync(id);
}
static int svc_fork_args_case(void) { return svc_fork(0); }
static int svc_fork_return_case(void) { return svc_fork(1); }

static int permission_case(void)
{
	pid_t pid = fork();
	CHECK(pid >= 0);
	if (!pid) {
		CHILD_CHECK(setresuid(1000, 1000, 1000) == 0);
		CHILD_CHECK(ctl(SHADOWHOOK_INSTALL, 0) == -1 && errno == EPERM);
		CHILD_CHECK(ctl(SHADOWHOOK_QUERY, 0) == -1 && errno == EPERM);
		_exit(0);
	}
	return child_ok(pid);
}
static int nonroot_target_case(void)
{
	struct state *s = fresh();
	int in[2], out[2];
	s->mode = NONROOT;
	s->arg_delta = 2;
	s->ret_delta = 3;
	CHECK(pipe(in) == 0 && pipe(out) == 0);
	pid_t pid = fork();
	CHECK(pid >= 0);
	if (!pid) {
		char ch = 'R';
		close(in[1]); close(out[0]);
		CHILD_CHECK(setresuid(1000, 1000, 1000) == 0);
		CHILD_CHECK(io_all(out[1], &ch, 1, 1) == 0);
		CHILD_CHECK(io_all(in[0], &ch, 1, 0) == 0);
		CHILD_CHECK(sh_add(3) == 9);
		_exit(0);
	}
	close(in[0]); close(out[1]);
	char ch;
	CHECK(io_all(out[0], &ch, 1, 0) == 0);
	long id = install_pid(pid, (uintptr_t)sh_add, SHADOWHOOK_ARGS | SHADOWHOOK_RETVAL, handler, handler, s);
	CHECK(id > 0);
	ch = 'G';
	CHECK(io_all(in[1], &ch, 1, 1) == 0);
	CHECK(child_ok(pid) == 0);
	CHECK(sync_error(id, ESRCH) == 0);
	close(in[1]); close(out[0]);
	return 0;
}

static int readviews_case(void)
{
	struct state *s = fresh();
	unsigned char expected[32], bytes[32];
	int in[2], out[2];
	memcpy(expected, (void *)sh_add, sizeof(expected));
	s->arg_delta = 5;
	CHECK(pipe(in) == 0 && pipe(out) == 0);
	pid_t pid = fork();
	CHECK(pid >= 0);
	if (!pid) {
		char command;
		close(in[1]); close(out[0]);
		while (io_all(in[0], &command, 1, 0) == 0) {
			if (command == 'Q') _exit(0);
			if (command == 'C') {
				unsigned long value = sh_add(3);
				CHILD_CHECK(io_all(out[1], &value, sizeof(value), 1) == 0);
			} else if (command == 'R') {
				memcpy(bytes, (void *)sh_add, sizeof(bytes));
				CHILD_CHECK(io_all(out[1], bytes, sizeof(bytes), 1) == 0);
			} else if (command == 'W') {
				CHILD_CHECK(io_all(out[1], (void *)sh_add, sizeof(bytes), 1) == 0);
			}
		}
		_exit(97);
	}
	close(in[0]); close(out[1]);
	long id = install_pid(pid, (uintptr_t)sh_add, SHADOWHOOK_ARGS, handler, NULL, s);
	CHECK(id > 0);
	for (const char *p = "RW"; *p; p++) {
		char command = *p;
		CHECK(io_all(in[1], &command, 1, 1) == 0);
		CHECK(io_all(out[0], bytes, sizeof(bytes), 0) == 0);
		CHECK(memcmp(expected, bytes, sizeof(bytes)) == 0);
	}
	struct iovec local = { bytes, sizeof(bytes) }, remote = { (void *)sh_add, sizeof(bytes) };
	CHECK(process_vm_readv(pid, &local, 1, &remote, 1, 0) == (ssize_t)sizeof(bytes));
	CHECK(memcmp(expected, bytes, sizeof(bytes)) == 0);
	CHECK(ptrace(PTRACE_ATTACH, pid, NULL, NULL) == 0);
	int status;
	CHECK(waitpid(pid, &status, 0) == pid && WIFSTOPPED(status));
	for (size_t i = 0; i < sizeof(bytes); i += sizeof(long)) {
		errno = 0;
		long word = ptrace(PTRACE_PEEKTEXT, pid, (unsigned char *)sh_add + i, NULL);
		CHECK(errno == 0);
		memcpy(bytes + i, &word, sizeof(word));
	}
	CHECK(memcmp(expected, bytes, sizeof(bytes)) == 0);
	CHECK(ptrace(PTRACE_DETACH, pid, NULL, NULL) == 0);
	char command = 'C'; unsigned long value;
	CHECK(io_all(in[1], &command, 1, 1) == 0);
	CHECK(io_all(out[0], &value, sizeof(value), 0) == 0 && value == 9);
	CHECK(remove_sync(id) == 0);
	command = 'Q';
	CHECK(io_all(in[1], &command, 1, 1) == 0 && child_ok(pid) == 0);
	close(in[1]); close(out[0]);
	return 0;
}

static int invalid_case(void)
{
	struct state *s = fresh();
	struct shadowhook_install request = { .caps = 0x80000000, .address = (uintptr_t)sh_add,
		.entry_handler = (uintptr_t)handler, .data = (uintptr_t)s };
	CHECK(ctl(999, 0) == -1 && errno == EINVAL);
	CHECK(ctl(SHADOWHOOK_INSTALL, 0) == -1 && errno == EFAULT);
	CHECK(ctl(SHADOWHOOK_INSTALL, (uintptr_t)&request) == -1);
	request.caps = SHADOWHOOK_ARGS; request.address += 2;
	CHECK(ctl(SHADOWHOOK_INSTALL, (uintptr_t)&request) == -1);
	request.address = 0;
	CHECK(ctl(SHADOWHOOK_INSTALL, (uintptr_t)&request) == -1);
	CHECK(sh_add(3) == 4 && atomic_load(&s->entries) == 0);
	long id = install((uintptr_t)sh_add, SHADOWHOOK_ARGS, s);
	CHECK(id > 0);
	CHECK(install((uintptr_t)sh_tail, SHADOWHOOK_ARGS, s) == -1 && errno == EBUSY);
	CHECK(sh_add(3) == 4 && atomic_load(&s->entries) == 1);
	return remove_sync(id);
}
static int slots_case(void)
{
	struct state *s = fresh();
	int fds[32], count = 0;
	struct perf_event_attr attr;
	memset(&attr, 0, sizeof(attr));
	attr.type = PERF_TYPE_BREAKPOINT; attr.size = sizeof(attr);
	attr.bp_type = HW_BREAKPOINT_X; attr.bp_addr = (uintptr_t)sh_add;
	attr.bp_len = HW_BREAKPOINT_LEN_4; attr.sample_period = 1;
	attr.pinned = 1; attr.disabled = 1; attr.exclude_kernel = 1;
	for (; count < 32; count++) {
		fds[count] = syscall(__NR_perf_event_open, &attr, 0, -1, -1, 0);
		if (fds[count] == -1)
			break;
	}
	CHECK(count > 0 && count < 32 && errno == ENOSPC);
	CHECK(install((uintptr_t)sh_add, SHADOWHOOK_ARGS, s) == -1 && errno == ENOSPC);
	CHECK(sh_add(3) == 4 && atomic_load(&s->entries) == 0);
	for (int i = 0; i < count; i++) close(fds[i]);
	long id = install((uintptr_t)sh_add, SHADOWHOOK_ARGS, s);
	CHECK(id > 0 && sh_add(3) == 4 && atomic_load(&s->entries) == 1);
	return remove_sync(id);
}
static int mappings(int which)
{
	struct state *s = fresh();
	size_t page = sysconf(_SC_PAGESIZE);
	uint32_t code[2] = { 0x91000400, 0xd65f03c0 };
	unsigned char *p = mmap(NULL, page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	CHECK(p != MAP_FAILED);
	memcpy(p, code, sizeof(code));
	__builtin___clear_cache((char *)p, (char *)p + page);
	CHECK(mprotect(p, page, PROT_READ | PROT_EXEC) == 0);
	s->arg_delta = 5;
	long id = install((uintptr_t)p, SHADOWHOOK_ARGS, s);
	CHECK(id > 0 && ((target_fn)p)(3) == 9);
	if (which == 0) {
		CHECK(mprotect(p, page, PROT_READ) == 0);
		CHECK(sync_error(id, EFAULT) == 0);
		CHECK(mprotect(p, page, PROT_READ | PROT_EXEC) == 0);
	} else if (which == 1) {
		CHECK(munmap(p, page) == 0);
		CHECK(sync_error(id, EFAULT) == 0);
		CHECK(mmap(p, page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == p);
		memcpy(p, code, sizeof(code));
		__builtin___clear_cache((char *)p, (char *)p + page);
		CHECK(mprotect(p, page, PROT_READ | PROT_EXEC) == 0);
	} else {
		void *destination = mmap(NULL, page, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		CHECK(destination != MAP_FAILED);
		void *moved = mremap(p, page, page, MREMAP_MAYMOVE | MREMAP_FIXED, destination);
		CHECK(moved == destination);
		p = moved;
		CHECK(sync_error(id, EFAULT) == 0);
	}
	CHECK(((target_fn)p)(3) == 4);
	CHECK(munmap(p, page) == 0);
	return 0;
}
static int mprotect_case(void) { return mappings(0); }
static int munmap_case(void) { return mappings(1); }
static int mremap_case(void) { return mappings(2); }

static void *sync_run(void *data)
{
	struct state *s = data;
	struct sched_param scheduling = { .sched_priority = 1 };

	CHILD_CHECK(pthread_setschedparam(pthread_self(), SCHED_FIFO, &scheduling) == 0);
	pthread_mutex_lock(&s->mutex);
	s->sync_started = 1;
	pthread_cond_broadcast(&s->cond);
	pthread_mutex_unlock(&s->mutex);
	s->sync_result = ctl(SHADOWHOOK_SYNC, s->id);
	return NULL;
}
static int inflight(int callback)
{
	struct state *s = fresh();
	struct worker worker = { .input = 3, .hits = 1, .hold_body = !callback };
	pthread_t target, syncer;
	s->mode = callback ? WAIT_ENTRY : NORMAL;
	s->arg_delta = callback ? 5 : 0;
	s->ret_delta = 7;
	long id = install(callback ? (uintptr_t)sh_add : (uintptr_t)held_body,
		callback ? SHADOWHOOK_ARGS : SHADOWHOOK_RETVAL, s);
	CHECK(id > 0 && pthread_create(&target, NULL, worker_run, &worker) == 0);
	wait_entered(s);
	CHECK(ctl(SHADOWHOOK_REMOVE, id) == 0);
	struct shadowhook_query query = { .id = id };
	CHECK(ctl(SHADOWHOOK_QUERY, (uintptr_t)&query) == 0 && query.state == SHADOWHOOK_DRAINING);
	cpu_set_t one_cpu;
	int cpu = sched_getcpu();
	CHECK(cpu >= 0);
	CPU_ZERO(&one_cpu);
	CPU_SET(cpu, &one_cpu);
	CHECK(pthread_setaffinity_np(pthread_self(), sizeof(one_cpu), &one_cpu) == 0);
	/* The same-CPU FIFO waiter must block or finish before this parent runs. */
	CHECK(pthread_create(&syncer, NULL, sync_run, s) == 0);
	pthread_mutex_lock(&s->mutex);
	while (!s->sync_started) pthread_cond_wait(&s->cond, &s->mutex);
	pthread_mutex_unlock(&s->mutex);
	struct timespec deadline;
	CHECK(clock_gettime(CLOCK_REALTIME, &deadline) == 0);
	deadline.tv_nsec += 20000000;
	if (deadline.tv_nsec >= 1000000000) { deadline.tv_nsec -= 1000000000; deadline.tv_sec++; }
	CHECK(pthread_timedjoin_np(syncer, NULL, &deadline) == ETIMEDOUT);
	release_hold(s);
	CHECK(pthread_join(target, NULL) == 0 && pthread_join(syncer, NULL) == 0);
	CHECK(s->sync_result == 0 && worker.result == (callback ? 9UL : 4UL));
	CHECK(atomic_load(&s->exits) == 0);
	return 0;
}
static int inflight_return_case(void) { return inflight(0); }
static int inflight_callback_case(void) { return inflight(1); }
static int self_sync_case(void)
{
	struct state *s = fresh();
	s->mode = SELF_REMOVE;
	s->arg_delta = 5;
	long id = install((uintptr_t)sh_add, SHADOWHOOK_ARGS, s);
	CHECK(id > 0 && sh_add(3) == 9 && s->control_error == EDEADLK);
	CHECK(ctl(SHADOWHOOK_SYNC, id) == 0);
	return 0;
}

__attribute__((noinline)) static unsigned long self_sync_body(unsigned long x)
{
	CHILD_CHECK(ctl(SHADOWHOOK_REMOVE, g->id) == 0);
	CHILD_CHECK(ctl(SHADOWHOOK_SYNC, g->id) == -1);
	g->control_error = errno;
	return x + 1;
}
static int body_sync_case(void)
{
	struct state *s = fresh();
	long id = install((uintptr_t)self_sync_body, SHADOWHOOK_RETURN, s);
	CHECK(id > 0);
	unsigned long (*volatile fn)(unsigned long) = self_sync_body;
	CHECK(fn(3) == 4 && s->control_error == EDEADLK);
	CHECK(ctl(SHADOWHOOK_SYNC, id) == 0);
	return 0;
}

__attribute__((noinline)) static unsigned long exec_target(unsigned long ignored)
{
	(void)ignored;
	execl("/proc/self/exe", "shadowhook-test", "--exec-child", NULL);
	_exit(98);
}
static int exec_test(int inflight)
{
	struct state *s = fresh();
	int pipefd[2];
	CHECK(pipe(pipefd) == 0);
	pid_t pid = fork();
	CHECK(pid >= 0);
	if (!pid) {
		char ch;
		close(pipefd[1]);
		CHILD_CHECK(io_all(pipefd[0], &ch, 1, 0) == 0);
		unsigned long (*volatile fn)(unsigned long) = exec_target;
		fn(0);
		_exit(99);
	}
	close(pipefd[0]);
	long id = install_pid(pid, inflight ? (uintptr_t)exec_target : (uintptr_t)sh_add,
		SHADOWHOOK_ARGS | SHADOWHOOK_RETURN, handler, handler, s);
	CHECK(id > 0);
	char ch = 'G';
	CHECK(io_all(pipefd[1], &ch, 1, 1) == 0 && child_ok(pid) == 0);
	CHECK(sync_error(id, ESTALE) == 0);
	close(pipefd[1]);
	return 0;
}
static int exec_case(void) { return exec_test(1); }
static int exec_idle_case(void) { return exec_test(0); }

__attribute__((noinline)) static unsigned long exit_target(unsigned long ignored)
{
	(void)ignored;
	_exit(0);
}
static int target_exit_case(void)
{
	struct state *s = fresh();
	int pipefd[2];
	CHECK(pipe(pipefd) == 0);
	pid_t pid = fork();
	CHECK(pid >= 0);
	if (!pid) {
		char ch;
		close(pipefd[1]);
		CHILD_CHECK(io_all(pipefd[0], &ch, 1, 0) == 0);
		unsigned long (*volatile fn)(unsigned long) = exit_target;
		fn(0);
		_exit(99);
	}
	close(pipefd[0]);
	long id = install_pid(pid, (uintptr_t)exit_target, SHADOWHOOK_RETURN, NULL, handler, s);
	CHECK(id > 0);
	char ch = 'G';
	CHECK(io_all(pipefd[1], &ch, 1, 1) == 0 && child_ok(pid) == 0);
	CHECK(sync_error(id, ESRCH) == 0);
	close(pipefd[1]);
	return 0;
}
static int owner_exit_case(void)
{
	struct state *s = fresh();
	int in[2], out[2];
	s->arg_delta = 5;
	CHECK(pipe(in) == 0 && pipe(out) == 0);
	pid_t owner = fork();
	CHECK(owner >= 0);
	if (!owner) {
		char ch;
		close(in[1]); close(out[0]);
		long id = install_pid(getppid(), (uintptr_t)sh_add, SHADOWHOOK_ARGS, handler, NULL, s);
		CHILD_CHECK(id > 0 && io_all(out[1], &id, sizeof(id), 1) == 0);
		CHILD_CHECK(io_all(in[0], &ch, 1, 0) == 0);
		_exit(0);
	}
	close(in[0]); close(out[1]);
	long id;
	CHECK(io_all(out[0], &id, sizeof(id), 0) == 0 && id > 0);
	CHECK(sh_add(3) == 9);
	char ch = 'Q';
	CHECK(io_all(in[1], &ch, 1, 1) == 0 && child_ok(owner) == 0);
	CHECK(ctl(SHADOWHOOK_SYNC, id) == 0 && sh_add(3) == 4);
	close(in[1]); close(out[0]);
	return 0;
}

static int clone3_thread_state_case(void)
{
	const size_t size = 65536;
	struct clone_state state = { };
	void *stack = mmap(NULL, size, PROT_READ | PROT_WRITE,
			   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	struct clone_args args = {
		.flags = CLONE_VM | CLONE_SETTLS,
		.exit_signal = SIGCHLD,
		.stack = (uintptr_t)stack,
		.stack_size = size,
		.tls = (uintptr_t)&state,
	};
	CHECK(stack != MAP_FAILED);
	long pid = sh_clone3_state(&args, sizeof(args), &state);
	CHECK(pid > 0 && child_ok(pid) == 0);
	CHECK(state.sp == (uintptr_t)stack + size);
	CHECK(state.tls == args.tls);

	args.stack = 0;
	CHECK(sh_clone3_state(&args, sizeof(args), &state) == -EINVAL);
	args.stack = (uintptr_t)stack;
	args.stack_size = 0;
	CHECK(sh_clone3_state(&args, sizeof(args), &state) == -EINVAL);
	args.stack = UINT64_MAX - 4095;
	args.stack_size = size;
	CHECK(sh_clone3_state(&args, sizeof(args), &state) == -EINVAL);
	CHECK(munmap(stack, size) == 0);
	return 0;
}

static uint64_t now_ns(void)
{
	struct timespec ts;
	if (clock_gettime(CLOCK_MONOTONIC_RAW, &ts)) _exit(100);
	return (uint64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
}
static int benchmark(void)
{
	const unsigned int n = 512;
	struct state *s = fresh();
	volatile unsigned long sum = 0;
	for (unsigned int mode = 0; mode < 3; mode++) {
		long id = 0;
		if (mode) {
			id = install((uintptr_t)sh_add, SHADOWHOOK_ARGS | (mode == 2 ? SHADOWHOOK_RETVAL : 0), s);
			CHECK(id > 0);
		}
		for (unsigned int i = 0; i < 16; i++) sum += sh_add(i);
		atomic_store(&s->entries, 0); atomic_store(&s->exits, 0);
		uint64_t start = now_ns();
		for (unsigned int i = 0; i < n; i++) sum += sh_add(i);
		uint64_t elapsed = now_ns() - start;
		if (mode) {
			CHECK(atomic_load(&s->entries) == n);
			CHECK(atomic_load(&s->exits) == (mode == 2 ? n : 0));
			CHECK(remove_sync(id) == 0);
		}
		printf("BENCH mode=%s iterations=%u ns_per_call=%.1f\n",
			mode == 0 ? "baseline" : mode == 1 ? "entry" : "entry-return",
			n, (double)elapsed / n);
	}
	CHECK(sum == 3UL * (16UL * 17 / 2 + (unsigned long)n * (n + 1) / 2));
	return 0;
}

struct test_case { const char *name; int (*run)(void); };
static const struct test_case cases[] = {
	{ "clone3-thread-state", clone3_thread_state_case },
	{ "invalid", invalid_case }, { "readonly-install", readonly_install_case },
	{ "args", args_case }, { "retval", retval_case },
	{ "observe-return", observe_return_case },
	{ "combined", combined_case }, { "redirect", redirect_case }, { "skip", skip_case },
	{ "redirect-return", redirect_return_case }, { "retval-forbidden", retval_forbidden_case },
	{ "preserve-entry", preserve_entry_case }, { "preserve-exit", preserve_exit_case },
	{ "forbidden-fields", forbidden_case }, { "registers", regs_case }, { "stack", stack_case },
	{ "exit-registers", exit_regs_case }, { "exit-redirect", exit_redirect_case },
	{ "exit-reentry", exit_reentry_case },
	{ "hfa-return", hfa_case }, { "pair-return", pair_case },
	{ "recursion", recursion_case }, { "tail", tail_case }, { "tail-chain", tail_chain_case },
	{ "ret-first", ret_first_case }, { "pc-relative", pcrel_case }, { "page-end", page_end_case },
	{ "exclusive-entry", exclusive_case },
	{ "threads", threads_case }, { "signal", signal_case }, { "altstack", altstack_case },
	{ "callback-signal", callback_signal_case }, { "fork", fork_case },
	{ "fork-body", fork_body_case }, { "fork-handler", fork_handler_case },
	{ "svc-fork-args", svc_fork_args_case }, { "svc-fork-return", svc_fork_return_case },
	{ "permission", permission_case }, { "nonroot-target", nonroot_target_case },
	{ "read-views", readviews_case }, { "slots", slots_case },
	{ "mprotect", mprotect_case }, { "munmap", munmap_case }, { "mremap", mremap_case },
	{ "inflight-return", inflight_return_case }, { "inflight-callback", inflight_callback_case },
	{ "self-sync", self_sync_case }, { "body-self-sync", body_sync_case },
	{ "exec", exec_case }, { "exec-idle", exec_idle_case },
	{ "target-exit", target_exit_case }, { "owner-exit", owner_exit_case },
};

static int run_case(const struct test_case *test)
{
	pid_t pid = fork();
	CHECK(pid >= 0);
	if (!pid) {
		alarm(10);
		_exit(test->run());
	}
	int result = child_ok(pid);
	printf("%s %s\n", result ? "FAIL" : "PASS", test->name);
	fflush(stdout);
	return result;
}
int main(int argc, char **argv)
{
	setvbuf(stdout, NULL, _IONBF, 0);
	if (argc == 2 && !strcmp(argv[1], "--exec-child"))
		return sh_add(3) != 4;
	if (geteuid() != 0) {
		fputs("FAIL: feature tests require root\n", stderr);
		return 1;
	}
	if (argc == 2 && !strcmp(argv[1], "--benchmark")) {
		alarm(15);
		return benchmark();
	}
	if (argc == 3 && !strcmp(argv[1], "--case")) {
		for (unsigned int i = 0; i < sizeof(cases) / sizeof(cases[0]); i++)
			if (!strcmp(argv[2], cases[i].name)) return run_case(&cases[i]);
		fprintf(stderr, "unknown case: %s\n", argv[2]);
		return 2;
	}
	if (argc != 1) return 2;
	for (unsigned int i = 0; i < sizeof(cases) / sizeof(cases[0]); i++)
		if (run_case(&cases[i])) return 1;
	puts("SHADOWHOOK_USER_TESTS_PASS");
	return 0;
}
