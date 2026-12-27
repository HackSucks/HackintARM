/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <assert.h>
#include <stdio.h>
#include "ldst.h"

int main(void)
{
	struct gh_ldst d;

	/* ldr w12, [x10], #4 (AppleVirtualPlatform's string register loop) */
	assert(gh_ldst_decode(0xb840454c, &d) == 0);
	assert(d.load && !d.pair && d.size == 4 && d.rt == 12 && d.rn == 10);
	assert(d.writeback && d.post && d.imm == 4 && !d.sf && !d.sign);
	/* ldr x1, [x2, #-8]! */
	assert(gh_ldst_decode(0xf85f8c41, &d) == 0);
	assert(d.size == 8 && d.sf && !d.post && d.imm == -8);
	/* strb w3, [x4], #1 */
	assert(gh_ldst_decode(0x38001483, &d) == 0);
	assert(!d.load && d.size == 1 && d.imm == 1);
	/* ldrsw x5, [x6], #4 */
	assert(gh_ldst_decode(0xb88044c5, &d) == 0);
	assert(d.sign && d.sf && d.size == 4);
	/* ldp x0, x1, [x2], #16 */
	assert(gh_ldst_decode(0xa8c10440, &d) == 0);
	assert(d.pair && d.load && d.size == 8 && d.rt2 == 1 && d.imm == 16);
	/* stp w0, w1, [x2, #-8] */
	assert(gh_ldst_decode(0x293f0440, &d) == 0);
	assert(d.pair && !d.load && d.size == 4 && !d.writeback && d.imm == -8);
	/* Not handled: ldr w0, [x1] (has a syndrome), ldr q0, [x1], #16 */
	assert(gh_ldst_decode(0xb9400020, &d) != 0);
	assert(gh_ldst_decode(0x3cc10420, &d) != 0);
	puts("ldst tests: OK");
	return 0;
}
