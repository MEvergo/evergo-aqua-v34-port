/* SPDX-License-Identifier: GPL-2.0 */
#ifndef SHADOWHOOK_TEST_H
#define SHADOWHOOK_TEST_H
#define CAPTURE_SIZE 784
#ifndef __ASSEMBLER__
#include <stdint.h>
struct __attribute__((aligned(16))) capture {
	uint64_t x[31];
	uint64_t sp, nzcv;
	uint32_t fpcr, fpsr;
	uint64_t v[32][2];
};
struct captures { struct capture before, after; };
_Static_assert(sizeof(struct capture) == CAPTURE_SIZE, "assembly fixture layout");
#endif
#endif
