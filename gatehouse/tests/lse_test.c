// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 HackintARM contributors

/*
 * Host test for the ARMv8.1 LSE decoder and ALU.  Encoding vectors come from
 * LLVM's armv8.1a-atomic.s test suite (which in turn matches the ARM ARM).
 */
#include <stdio.h>
#include <string.h>
#include "lse_core.h"

static int failures;
#define CHECK(c) do { \
	if (!(c)) { \
		printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); \
		failures++; \
	} \
} while (0)

static u32 word(u8 b0, u8 b1, u8 b2, u8 b3)
{
	return (u32)b0 | ((u32)b1 << 8) | ((u32)b2 << 16) |
	    ((u32)b3 << 24);
}

static void test_cas(void)
{
	struct gh_lse_insn d;

	/* casb w0, w1, [x2] */
	CHECK(gh_lse_decode(word(0x41, 0x7c, 0xa0, 0x08), &d));
	CHECK(d.kind == GH_LSE_CAS && d.size == 1 && d.rs == 0 &&
	    d.rt == 1 && d.rn == 2 && d.acq == 0 && d.rel == 0);
	/* casab w0, w1, [x2] */
	CHECK(gh_lse_decode(word(0x41, 0x7c, 0xe0, 0x08), &d));
	CHECK(d.kind == GH_LSE_CAS && d.acq == 1 && d.rel == 0);
	/* caslb w0, w1, [x2] */
	CHECK(gh_lse_decode(word(0x41, 0xfc, 0xa0, 0x08), &d));
	CHECK(d.kind == GH_LSE_CAS && d.acq == 0 && d.rel == 1);
	/* casalb w0, w1, [x2] */
	CHECK(gh_lse_decode(word(0x41, 0xfc, 0xe0, 0x08), &d));
	CHECK(d.kind == GH_LSE_CAS && d.acq == 1 && d.rel == 1);
	/* cash w0, w1, [x2] */
	CHECK(gh_lse_decode(word(0x41, 0x7c, 0xa0, 0x48), &d));
	CHECK(d.size == 2);
	/* cas w0, w1, [x2] */
	CHECK(gh_lse_decode(word(0x41, 0x7c, 0xa0, 0x88), &d));
	CHECK(d.size == 4);
	/* cas x0, x1, [x2] */
	CHECK(gh_lse_decode(word(0x41, 0x7c, 0xa0, 0xc8), &d));
	CHECK(d.size == 8);
}

static void test_casp(void)
{
	struct gh_lse_insn d;

	/* casp x0, x1, x2, x3, [x4] */
	CHECK(gh_lse_decode(word(0x82, 0x7c, 0x20, 0x48), &d));
	CHECK(d.kind == GH_LSE_CASP && d.pair == 1 && d.size == 8 &&
	    d.rs == 0 && d.rt == 2 && d.rn == 4);
	/* casp w0, w1, w2, w3, [x4] */
	CHECK(gh_lse_decode(word(0x82, 0x7c, 0x20, 0x08), &d));
	CHECK(d.kind == GH_LSE_CASP && d.size == 4);
	/* caspa x0, x1, x2, x3, [x4]: Acq bit22 */
	CHECK(gh_lse_decode(word(0x82, 0x7c, 0x60, 0x48), &d));
	CHECK(d.acq == 1 && d.rel == 0);
	/* caspl x0, x1, x2, x3, [x4]: Rel bit15 */
	CHECK(gh_lse_decode(word(0x82, 0xfc, 0x20, 0x48), &d));
	CHECK(d.acq == 0 && d.rel == 1);
	/* caspal x0, x1, x2, x3, [x4] */
	CHECK(gh_lse_decode(word(0x82, 0xfc, 0x60, 0x48), &d));
	CHECK(d.acq == 1 && d.rel == 1);
}

static void test_ldop_swp(void)
{
	struct gh_lse_insn d;

	/* ldadda x0, x1, [x2] */
	CHECK(gh_lse_decode(word(0x41, 0x00, 0xa0, 0xf8), &d));
	CHECK(d.kind == GH_LSE_LDOP && d.op == GH_LSE_ADD && d.size == 8 &&
	    d.acq == 1 && d.rel == 0 && d.rs == 0 && d.rt == 1 && d.rn == 2);
	/* ldclrl x0, x1, [x2] */
	CHECK(gh_lse_decode(word(0x41, 0x10, 0x60, 0xf8), &d));
	CHECK(d.kind == GH_LSE_LDOP && d.op == GH_LSE_CLR &&
	    d.acq == 0 && d.rel == 1);
	/* ldeoral x0, x1, [x2] */
	CHECK(gh_lse_decode(word(0x41, 0x20, 0xe0, 0xf8), &d));
	CHECK(d.kind == GH_LSE_LDOP && d.op == GH_LSE_EOR &&
	    d.acq == 1 && d.rel == 1);
	/* ldset x0, x1, [x2] */
	CHECK(gh_lse_decode(word(0x41, 0x30, 0x20, 0xf8), &d));
	CHECK(d.kind == GH_LSE_LDOP && d.op == GH_LSE_SET);
	/* ldsmaxa w0, w1, [x2] */
	CHECK(gh_lse_decode(word(0x41, 0x40, 0xa0, 0xb8), &d));
	CHECK(d.kind == GH_LSE_LDOP && d.op == GH_LSE_SMAX && d.size == 4 &&
	    d.acq == 1 && d.rel == 0);
	/* ldsminlb w0, w1, [x2] */
	CHECK(gh_lse_decode(word(0x41, 0x50, 0x60, 0x38), &d));
	CHECK(d.kind == GH_LSE_LDOP && d.op == GH_LSE_SMIN && d.size == 1 &&
	    d.acq == 0 && d.rel == 1);
	/* ldumaxalh w0, w1, [x2] */
	CHECK(gh_lse_decode(word(0x41, 0x60, 0xe0, 0x78), &d));
	CHECK(d.kind == GH_LSE_LDOP && d.op == GH_LSE_UMAX && d.size == 2 &&
	    d.acq == 1 && d.rel == 1);
	/* ldumin w0, w1, [x2] */
	CHECK(gh_lse_decode(word(0x41, 0x70, 0x20, 0xb8), &d));
	CHECK(d.kind == GH_LSE_LDOP && d.op == GH_LSE_UMIN && d.size == 4);
	/* ldsminb w2, w3, [x5] */
	CHECK(gh_lse_decode(word(0xa3, 0x50, 0x22, 0x38), &d));
	CHECK(d.op == GH_LSE_SMIN && d.size == 1 && d.rs == 2 &&
	    d.rt == 3 && d.rn == 5);

	/* stsminl x29, [sp]: LDOP alias with Rt=31 and Rn=31 */
	CHECK(gh_lse_decode(word(0xff, 0x53, 0x7d, 0xf8), &d));
	CHECK(d.kind == GH_LSE_LDOP && d.op == GH_LSE_SMIN && d.size == 8 &&
	    d.rs == 29 && d.rt == 31 && d.rn == 31 && d.rel == 1);

	/* swp x0, x1, [x2] */
	CHECK(gh_lse_decode(word(0x41, 0x80, 0x20, 0xf8), &d));
	CHECK(d.kind == GH_LSE_SWP && d.size == 8 && d.rs == 0 &&
	    d.rt == 1 && d.rn == 2 && d.acq == 0 && d.rel == 0);
	/* swpb w0, w1, [x2] */
	CHECK(gh_lse_decode(word(0x41, 0x80, 0x20, 0x38), &d));
	CHECK(d.kind == GH_LSE_SWP && d.size == 1);
	/* swplh w0, w1, [x2] */
	CHECK(gh_lse_decode(word(0x41, 0x80, 0x60, 0x78), &d));
	CHECK(d.kind == GH_LSE_SWP && d.size == 2 && d.rel == 1);
	/* swpal x0, x1, [sp] */
	CHECK(gh_lse_decode(word(0xe1, 0x83, 0xe0, 0xf8), &d));
	CHECK(d.kind == GH_LSE_SWP && d.size == 8 && d.rn == 31 &&
	    d.acq == 1 && d.rel == 1);
}

static void test_non_lse(void)
{
	struct gh_lse_insn d;

	/* ldapr x0, [x0]: LRCPC, not LSE */
	CHECK(!gh_lse_decode(0xf8bfc000u, &d));
	/* ldr x0, [x1] */
	CHECK(!gh_lse_decode(0xf9400020u, &d));
	/* paciza x0 */
	CHECK(!gh_lse_decode(0xdac123e0u, &d));
	/* nop */
	CHECK(!gh_lse_decode(0xd503201fu, &d));
	/* casb with invalid bit21 cleared */
	CHECK(!gh_lse_decode(0x08a07c41u & ~0x00200000u, &d));
}

static void test_apply(void)
{
	struct gh_lse_insn d;

	memset(&d, 0, sizeof(d));
	d.kind = GH_LSE_LDOP;

	d.op = GH_LSE_ADD;
	d.size = 8;
	CHECK(gh_lse_apply(&d, 0xffffffffffffffffull, 1) == 0);
	d.size = 1;
	CHECK(gh_lse_apply(&d, 0xff, 1) == 0);

	d.op = GH_LSE_CLR;
	d.size = 8;
	CHECK(gh_lse_apply(&d, 0xff, 0x0f) == 0xf0);
	d.op = GH_LSE_EOR;
	CHECK(gh_lse_apply(&d, 0xff, 0x0f) == 0xf0);
	d.op = GH_LSE_SET;
	CHECK(gh_lse_apply(&d, 0xf0, 0x0f) == 0xff);

	/* Signed max/min must sign-extend 8-bit values. */
	d.op = GH_LSE_SMAX;
	d.size = 1;
	CHECK(gh_lse_apply(&d, 0xff, 0x01) == 0x01);	/* -1 vs +1 */
	CHECK(gh_lse_apply(&d, 0x80, 0x7f) == 0x7f);
	d.op = GH_LSE_SMIN;
	CHECK(gh_lse_apply(&d, 0xff, 0x01) == 0xff);
	CHECK(gh_lse_apply(&d, 0x80, 0x7f) == 0x80);

	/* Unsigned max/min treat 0xff as 255. */
	d.op = GH_LSE_UMAX;
	d.size = 1;
	CHECK(gh_lse_apply(&d, 0xff, 0x01) == 0xff);
	d.op = GH_LSE_UMIN;
	CHECK(gh_lse_apply(&d, 0xff, 0x01) == 0x01);

	d.kind = GH_LSE_SWP;
	d.size = 4;
	CHECK(gh_lse_apply(&d, 0x11223344, 0xaabbccddeeff0011ull) ==
	    0xeeff0011ull);
}

int main(void)
{
	test_cas();
	test_casp();
	test_ldop_swp();
	test_non_lse();
	test_apply();
	if (failures) {
		printf("lse_test: %d failure(s)\n", failures);
		return 1;
	}
	printf("lse_test: OK\n");
	return 0;
}
